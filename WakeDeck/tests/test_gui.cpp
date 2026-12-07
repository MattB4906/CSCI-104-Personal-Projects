// GUI tests on Qt's "offscreen" platform: the window and the dialog are built
// and driven for real, but nothing is drawn on any screen. Runs are driven by
// fake probes, wakers and launchers; the profiles live in a temporary folder,
// and so do the settings (see main), so the user's own are never touched.
#include <QtTest>

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSettings>
#include <QSpinBox>
#include <QTemporaryDir>
#include <QTimer>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <functional>
#include <sys/types.h>
#include <memory>
#include <optional>
#include <vector>

#include "agent_bundle.h"
#include "app/Diagnose.h"
#include "app/MainWindow.h"
#include "app/ProfileEditorDialog.h"
#include "app/SystemServices.h"
#include "app/UrlCommand.h"
#include "app/WaitProgress.h"
#include "engine/BatchChecker.h"
#include "engine/ClientLauncher.h"
#include "engine/Moonlight.h"
#include "engine/Profile.h"
#include "engine/ProfileStore.h"
#include "engine/Session.h"
#include "engine/Tailscale.h"
#include "engine/TimingHistory.h"

#include <QFileOpenEvent>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

using namespace wakedeck;
using wakedeck::app::MainWindow;
using wakedeck::app::ProfileEditorDialog;

namespace {

class FakeProbe final : public Probe {
public:
    FakeProbe(ProbeResult result, int delayMs, QObject* parent) : Probe(parent), result_(std::move(result)), delayMs_(delayMs) {}
    void start() override {
        QTimer::singleShot(delayMs_, this, [this] { emit finished(result_); });
    }

private:
    ProbeResult result_;
    int delayMs_;
};

class FakeWaker final : public Waker {
public:
    FakeWaker(bool ok, QObject* parent) : Waker(parent), ok_(ok) {}
    void start() override {
        QTimer::singleShot(0, this, [this] {
            emit finished(ok_, ok_ ? QStringLiteral("10 packets to 192.0.2.255 (ports 9 x5, 7 x5)")
                                   : QStringLiteral("0 of 10 packets to 192.0.2.255; cannot open a UDP socket"));
        });
    }

private:
    bool ok_;
};

class FakeLauncher final : public Launcher {
public:
    // Reports its process ids even when it fails, so the tests show that a
    // failed launch is never watched.
    FakeLauncher(bool ok, qint64 pid, qint64 runningPid, QObject* parent, std::function<void()> onStart = {})
        : Launcher(parent), ok_(ok), pid_(pid), runningPid_(runningPid), onStart_(std::move(onStart)) {}
    QString describe() const override { return QStringLiteral("fake client"); }
    qint64 launchedPid() const override { return pid_; }
    qint64 runningPid() const override { return runningPid_ > 0 ? runningPid_ : pid_; }
    void start() override {
        if (onStart_) onStart_();
        QTimer::singleShot(0, this, [this] {
            emit finished(ok_, ok_ ? QStringLiteral("Launched fake client") : QStringLiteral("the client /nonexistent was not found"));
        });
    }

private:
    bool ok_;
    qint64 pid_;
    qint64 runningPid_;
    std::function<void()> onStart_;
};

struct Script {
    std::vector<ProbeStatus> statuses{ProbeStatus::Ready};
    bool launchOk = true;
    bool wakeOk = true;
    int probeDelayMs = 0;
    qint64 launchPid = 0;   // what the fake launcher reports as the process it started
    qint64 runningPid = 0;  // the running copy it found, when it started none (0: same as launchPid)
    int probesCreated = 0;
    int wakersCreated = 0;
    QString tailscaleState;  // empty: no Tailscale reader; otherwise its state, with the computer online
    int readersAsked = 0;    // how often the Tailscale factory was called
    int lateReadMs = 0;      // how long the second and later reads take
    std::function<void()> onLaunch;  // runs when the fake launcher starts, e.g. a client taking the focus
    int awakeTaken = 0;  // sleep holds created by runs (1.4)
    int awakeHeld = 0;   // sleep holds alive now
};

// A counting stand-in for the system's sleep hold.
class FakeKeepAwake final : public KeepAwake {
public:
    explicit FakeKeepAwake(std::shared_ptr<Script> script) : script_(std::move(script)) {
        ++script_->awakeTaken;
        ++script_->awakeHeld;
    }
    ~FakeKeepAwake() override { --script_->awakeHeld; }

private:
    std::shared_ptr<Script> script_;
};

class FakeTailscaleReader final : public TailscaleReader {
public:
    FakeTailscaleReader(TailscaleStatus status, QObject* parent, int delayMs = 0)
        : TailscaleReader(parent), status_(std::move(status)), delayMs_(delayMs) {}
    void start() override {
        QTimer::singleShot(delayMs_, this, [this] { emit finished(status_); });
    }

private:
    TailscaleStatus status_;
    int delayMs_;
};

class FakeDockMenu final : public app::DockMenu {
public:
    explicit FakeDockMenu(QObject* parent = nullptr) : app::DockMenu(parent) {}
    void setState(const QStringList& profileNames, bool running, const QString& runningProfile, bool cancellable) override {
        calls.push_back({profileNames, running, runningProfile, cancellable});
    }
    struct Call {
        QStringList profileNames;
        bool running = false;
        QString runningProfile;
        bool cancellable = false;
    };
    std::vector<Call> calls;
};

MainWindow::FactoriesFor fakeFactories(const std::shared_ptr<Script>& script) {
    return [script](const Profile& profile) {
        SessionFactories factories;
        factories.probe = [script](const ProbeTarget&, QObject* parent) -> Probe* {
            const std::size_t index = std::min(static_cast<std::size_t>(script->probesCreated), script->statuses.size() - 1);
            ++script->probesCreated;
            ProbeResult result;
            result.status = script->statuses[index];
            result.detail = statusName(result.status);
            return new FakeProbe(result, script->probeDelayMs, parent);
        };
        factories.waker = [script](const WakeConfig&, QObject* parent) -> Waker* {
            ++script->wakersCreated;
            return new FakeWaker(script->wakeOk, parent);
        };
        if (profile.client.preset == ClientConfig::Preset::None) {
            factories.launcher = [](QObject* parent) -> Launcher* { return new NoLauncher(parent); };
        } else {
            factories.launcher = [script](QObject* parent) -> Launcher* { return new FakeLauncher(script->launchOk, script->launchPid, script->runningPid, parent, script->onLaunch); };
        }
        factories.tailscale = [script](QObject* parent) -> TailscaleReader* {
            ++script->readersAsked;
            if (script->tailscaleState.isEmpty()) return nullptr;
            TailscaleStatus status;
            status.available = true;
            status.backendState = script->tailscaleState;
            TailscalePeer peer;
            peer.dnsName = QStringLiteral("living-room-pc.example-tailnet.ts.net.");
            peer.addresses = {QStringLiteral("100.64.0.10")};
            peer.online = true;
            status.peers.push_back(peer);
            return new FakeTailscaleReader(status, parent, script->readersAsked > 1 ? script->lateReadMs : 0);
        };
        factories.keepAwake = [script](const QString&) -> std::unique_ptr<KeepAwake> {
            return std::make_unique<FakeKeepAwake>(script);
        };
        return factories;
    };
}

Profile sampleProfile(const QString& name, bool withWake, bool withClient) {
    Profile profile;
    profile.name = name;
    profile.check.host = QStringLiteral("192.0.2.10");
    profile.pollIntervalMs = 5;
    profile.overallTimeoutMs = 2000;
    if (withWake) {
        WakeTarget target;
        target.destination = "192.0.2.255";
        profile.wake = WakeConfig{*MacAddress::parse("00:00:5E:00:53:2A"), target};
    }
    if (withClient) {
        profile.client.preset = ClientConfig::Preset::Custom;
        profile.client.path = QStringLiteral("/usr/bin/true");
    }
    return profile;
}

// A harmless stand-in for a client process: /bin/sleep, not a child of the test.
qint64 startSleeper(int seconds) {
    qint64 pid = 0;
    return QProcess::startDetached(QStringLiteral("/bin/sleep"), {QString::number(seconds)}, QString(), &pid) ? pid : 0;
}

bool processGone(qint64 pid) {
    return ::kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH;
}

bool waitForRun(MainWindow& window, std::optional<Outcome>& outcome, int timeoutMs = 5000) {
    QObject::connect(&window, &MainWindow::runFinished, [&outcome](Outcome o) { outcome = o; });
    return QTest::qWaitFor([&outcome] { return outcome.has_value(); }, timeoutMs);
}

// What the fake notifier and the fake Dock progress were asked to do.
struct SystemLog {
    std::vector<std::pair<QString, QString>> notifications;  // title, body
    std::vector<double> dock;                                // fractions; kDockCleared for clear()
    bool refuse = false;                                     // the fake system says notifications are off
    bool active = false;                                     // WakeDeck is the active application
};
constexpr double kDockCleared = -1.0;

class FakeNotifier final : public wakedeck::app::Notifier {
public:
    explicit FakeNotifier(std::shared_ptr<SystemLog> log) : log_(std::move(log)) {}
    bool available() const override { return true; }
    void notify(const QString& title, const QString& body) override {
        log_->notifications.emplace_back(title, body);
        if (log_->refuse) {
            // Later, as the real one would; twice, to show the window says it once.
            QTimer::singleShot(0, this, [this] { emit refused(); });
            QTimer::singleShot(0, this, [this] { emit refused(); });
        }
    }

private:
    std::shared_ptr<SystemLog> log_;
};

class FakeDockProgress final : public wakedeck::app::DockProgress {
public:
    explicit FakeDockProgress(std::shared_ptr<SystemLog> log) : log_(std::move(log)) {}
    void setProgress(double fraction) override { log_->dock.push_back(fraction); }
    void clear() override { log_->dock.push_back(kDockCleared); }

private:
    std::shared_ptr<SystemLog> log_;
};

std::shared_ptr<SystemLog> useFakeSystem(MainWindow& window) {
    auto log = std::make_shared<SystemLog>();
    window.setNotifier(std::make_unique<FakeNotifier>(log));
    window.setDockProgress(std::make_unique<FakeDockProgress>(log));
    window.setAppActivePredicate([log] { return log->active; });
    window.setNotifyWhenReady(true);
    return log;
}

int countOf(const std::vector<double>& values, double value) {
    return static_cast<int>(std::count(values.begin(), values.end(), value));
}

// ---- Connect on Launch (1.4) ----

// The first action of the window whose text is `text`, as the menus show it.
QAction* actionWithText(QWidget& window, const QString& text) {
    const auto actions = window.findChildren<QAction*>();
    for (QAction* action : actions) {
        if (action->text() == text) return action;
    }
    return nullptr;
}

// While it lives, rejects every modal dialog that opens (the editor, a question,
// a file dialog, a message box), so a test can trigger the menu items that open one.
class ModalCloser {
public:
    ModalCloser() {
        timer_.setInterval(10);
        QObject::connect(&timer_, &QTimer::timeout, [this] {
            if (QWidget* modal = QApplication::activeModalWidget()) {
                ++closed;
                if (auto* dialog = qobject_cast<QDialog*>(modal)) {
                    dialog->reject();
                } else {
                    modal->close();
                }
            }
        });
        timer_.start();
    }
    int closed = 0;

private:
    QTimer timer_;
};

// The Connect on Launch mark lives in the shared test settings: every test that
// sets it removes it again, so no other test sees a marked computer.
auto clearLaunchMarkAfterwards() {
    QSettings().remove(QLatin1String(MainWindow::kConnectOnLaunchKey));
    return qScopeGuard([] { QSettings().remove(QLatin1String(MainWindow::kConnectOnLaunchKey)); });
}

// ---- Stream app picker (1.4) ----

// What a fake Moonlight has saved: two PCs, with or without their apps.
MoonlightReadResult fakeMoonlight(bool withApps) {
    MoonlightHost living;
    living.name = QStringLiteral("LIVING-ROOM-PC");
    living.localAddress = QStringLiteral("192.168.1.10");
    MoonlightHost office;
    office.name = QStringLiteral("OFFICE-PC");
    office.localAddress = QStringLiteral("192.168.1.11");
    if (withApps) {
        living.apps = {QStringLiteral("Desktop"), QStringLiteral("Steam Big Picture")};
        office.apps = {QStringLiteral("Desktop"), QStringLiteral("Remote Work")};
    }
    MoonlightReadResult result;
    result.ok = true;
    result.hosts = {living, office};
    return result;
}

// Clicks "Choose from Moonlight…" and, in the list that opens, picks `row`
// (or cancels for a negative row). Returns the texts the list showed; empty
// when no list opened.
QStringList pickMoonlightApp(QPushButton* button, int row) {
    QStringList shown;
    QTimer timer;
    timer.setInterval(10);
    QObject::connect(&timer, &QTimer::timeout, [&shown, row] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog || dialog->objectName() != QLatin1String("moonlightAppPicker")) return;
        auto* list = dialog->findChild<QListWidget*>(QStringLiteral("moonlightAppList"));
        for (int i = 0; list && i < list->count(); ++i) shown << list->item(i)->text();
        if (row >= 0 && list) {
            list->setCurrentRow(row);
            dialog->accept();
        } else {
            dialog->reject();
        }
    });
    timer.start();
    button->click();  // returns when the list has closed
    return shown;
}

// Counts the Wake & Connect runs a window finishes.
std::shared_ptr<int> countRuns(MainWindow& window) {
    auto runs = std::make_shared<int>(0);
    QObject::connect(&window, &MainWindow::runFinished, &window, [runs](Outcome) { ++*runs; });
    return runs;
}

}  // namespace

class GuiTest : public QObject {
    Q_OBJECT

private slots:
    // ---- Main window: profiles ----

    void emptyStoreShowsNoComputer() {
        QTemporaryDir dir;
        MainWindow window(ProfileStore(dir.filePath(QStringLiteral("profiles.json"))), fakeFactories(std::make_shared<Script>()));
        QVERIFY(window.profiles().empty());
        QVERIFY(window.currentProfile() == nullptr);
        QVERIFY(!window.isRunning());
    }

    void listsAndSelectsProfiles() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("Gaming PC"), true, false), sampleProfile(QStringLiteral("Office PC"), false, false)}, nullptr));
        MainWindow window(store, fakeFactories(std::make_shared<Script>()));
        QCOMPARE(window.profiles().size(), std::size_t(2));
        QVERIFY(window.currentProfile() != nullptr);
        QCOMPARE(window.currentProfile()->name, QStringLiteral("Gaming PC"));
        window.selectProfile(QStringLiteral("office pc"));
        QCOMPARE(window.currentProfile()->name, QStringLiteral("Office PC"));
    }

    void addAndRemovePersist() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        {
            MainWindow window(store, fakeFactories(std::make_shared<Script>()));
            QString error;
            QVERIFY2(window.addProfile(sampleProfile(QStringLiteral("New PC"), true, true), &error), qPrintable(error));
            QCOMPARE(window.currentProfile()->name, QStringLiteral("New PC"));
        }
        MainWindow reopened(store, fakeFactories(std::make_shared<Script>()));
        QCOMPARE(reopened.profiles().size(), std::size_t(1));
        QVERIFY(reopened.removeCurrentProfile());
        QVERIFY(reopened.profiles().empty());
        QVERIFY(store.load().profiles.empty());
    }

    void loadsTheExampleFromTheBundledResource() {
        QTemporaryDir dir;
        MainWindow window(ProfileStore(dir.filePath(QStringLiteral("profiles.json"))), fakeFactories(std::make_shared<Script>()));
        QString error;
        QVERIFY2(window.loadExample(&error), qPrintable(error));
        QVERIFY(window.currentProfile() != nullptr);
        QCOMPARE(window.currentProfile()->name, QStringLiteral("Living Room PC (example)"));
        QVERIFY(window.currentProfile()->wake.has_value());
    }

    // ---- Main window: runs ----

    void wakeAndConnectReadyAtOnce() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), true, true)}, nullptr));
        auto script = std::make_shared<Script>();
        MainWindow window(store, fakeFactories(script));
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));  // laid out, so the click lands on the button
        std::optional<Outcome> outcome;
        QObject::connect(&window, &MainWindow::runFinished, [&outcome](Outcome o) { outcome = o; });
        auto* button = window.findChild<QPushButton*>(QStringLiteral("wakeConnectButton"));
        QVERIFY(button != nullptr);
        QVERIFY(button->isEnabled());
        QTest::mouseClick(button, Qt::LeftButton);
        QVERIFY(QTest::qWaitFor([&outcome] { return outcome.has_value(); }, 5000));
        QCOMPARE(*outcome, Outcome::ReadyWithoutWake);
        QCOMPARE(script->wakersCreated, 0);
        QVERIFY2(window.serviceStatusText().contains(QStringLiteral("ready at")), qPrintable(window.serviceStatusText()));
        QCOMPARE(window.wakeStatusText(), QStringLiteral("not sent"));
        QVERIFY(window.timelineTexts().filter(QStringLiteral("Launched fake client")).size() == 1);
        QVERIFY(!window.explanationVisible());
        QVERIFY(!window.isRunning());
    }

    void wakeAndConnectWakesThenReady() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), true, false)}, nullptr));
        auto script = std::make_shared<Script>();
        script->statuses = {ProbeStatus::TimedOut, ProbeStatus::TimedOut, ProbeStatus::Ready};
        MainWindow window(store, fakeFactories(script));
        std::optional<Outcome> outcome;
        window.startWakeAndConnect();
        QVERIFY(window.isRunning());
        QVERIFY(waitForRun(window, outcome));
        QCOMPARE(*outcome, Outcome::ReadyAfterWake);
        QCOMPARE(script->wakersCreated, 1);
        QVERIFY2(window.wakeStatusText().startsWith(QStringLiteral("sent at")), qPrintable(window.wakeStatusText()));
        QVERIFY(window.wakeStatusText().contains(QStringLiteral("10 packets")));
        QVERIFY2(window.serviceStatusText().contains(QStringLiteral("ready at")), qPrintable(window.serviceStatusText()));
        QVERIFY(window.timelineTexts().filter(QStringLiteral("Wake request sent")).size() == 1);
        QVERIFY(window.timelineTexts().filter(QStringLiteral("No client configured")).size() == 1);
    }

    void timeoutShowsWhatHappened() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        Profile profile = sampleProfile(QStringLiteral("PC"), true, false);
        profile.overallTimeoutMs = 60;
        QVERIFY(store.save({profile}, nullptr));
        auto script = std::make_shared<Script>();
        script->statuses = {ProbeStatus::TimedOut};
        MainWindow window(store, fakeFactories(script));
        std::optional<Outcome> outcome;
        window.startWakeAndConnect();
        QVERIFY(waitForRun(window, outcome));
        QCOMPARE(*outcome, Outcome::TimedOut);
        QVERIFY(window.explanationVisible());
        QVERIFY2(window.explanationText().contains(QStringLiteral("What happened")), qPrintable(window.explanationText()));
        QVERIFY(window.explanationText().contains(QStringLiteral("Wake request sent at")));
        QVERIFY(!window.locateOffered());
        QCOMPARE(window.serviceStatusText(), QStringLiteral("not ready: timed out"));
        QVERIFY(window.wakeStatusText().startsWith(QStringLiteral("sent at")));
    }

    void launchFailureOffersToLocateTheClient() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), false, true)}, nullptr));
        auto script = std::make_shared<Script>();
        script->launchOk = false;
        MainWindow window(store, fakeFactories(script));
        std::optional<Outcome> outcome;
        window.startWakeAndConnect();
        QVERIFY(waitForRun(window, outcome));
        QCOMPARE(*outcome, Outcome::LaunchFailed);
        QVERIFY(window.explanationVisible());
        QVERIFY(window.locateOffered());
        QVERIFY2(window.explanationText().contains(QStringLiteral("service is ready")), qPrintable(window.explanationText()));
        QVERIFY(window.serviceStatusText().contains(QStringLiteral("ready at")));  // the ready fact survives the failure
    }

    void cancelEndsTheRun() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        Profile profile = sampleProfile(QStringLiteral("PC"), true, false);
        profile.overallTimeoutMs = 10000;
        QVERIFY(store.save({profile}, nullptr));
        auto script = std::make_shared<Script>();
        script->statuses = {ProbeStatus::TimedOut};
        MainWindow window(store, fakeFactories(script));
        std::optional<Outcome> outcome;
        window.startWakeAndConnect();
        QTimer::singleShot(30, &window, [&window] { window.cancelRun(); });
        QVERIFY(waitForRun(window, outcome));
        QCOMPARE(*outcome, Outcome::Cancelled);
        QCOMPARE(window.serviceStatusText(), QStringLiteral("cancelled"));
        QVERIFY(!window.isRunning());
    }

    void checkNowUsesOneProbe() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), true, true)}, nullptr));
        auto script = std::make_shared<Script>();
        script->statuses = {ProbeStatus::Refused};
        MainWindow window(store, fakeFactories(script));
        std::optional<bool> ready;
        QObject::connect(&window, &MainWindow::checkFinished, [&ready](bool r) { ready = r; });
        window.startCheckOnly();
        QVERIFY(QTest::qWaitFor([&ready] { return ready.has_value(); }, 5000));
        QVERIFY(!*ready);
        QCOMPARE(script->probesCreated, 1);
        QCOMPARE(script->wakersCreated, 0);
        QVERIFY2(window.serviceStatusText().contains(QStringLiteral("refused")), qPrintable(window.serviceStatusText()));
        QCOMPARE(window.wakeStatusText(), QStringLiteral("not sent"));
    }

    void wakeOnlyReportsSentNotAwake() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), true, false)}, nullptr));
        auto script = std::make_shared<Script>();
        MainWindow window(store, fakeFactories(script));
        window.startWakeOnly();
        QVERIFY(QTest::qWaitFor([&window] { return window.wakeStatusText().startsWith(QStringLiteral("sent at")); }, 5000));
        QCOMPARE(script->probesCreated, 0);
        QVERIFY(window.timelineTexts().join(QLatin1Char('\n')).contains(QStringLiteral("not that the computer is awake")));
        QCOMPARE(window.serviceStatusText(), QStringLiteral("not checked"));
    }

    void switchingComputerClearsAFinishedRun() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("A"), false, true), sampleProfile(QStringLiteral("B"), false, true)}, nullptr));
        auto script = std::make_shared<Script>();
        script->launchOk = false;
        MainWindow window(store, fakeFactories(script));
        std::optional<Outcome> outcome;
        window.startWakeAndConnect();  // on A
        QVERIFY(waitForRun(window, outcome));
        QCOMPARE(*outcome, Outcome::LaunchFailed);
        QVERIFY(window.locateOffered());

        window.selectProfile(QStringLiteral("B"));
        QCOMPARE(window.currentProfile()->name, QStringLiteral("B"));
        QVERIFY(!window.explanationVisible());  // A's failure must not be acted on from B
        QVERIFY(!window.locateOffered());
        QVERIFY(window.timelineTexts().isEmpty());
        QCOMPARE(window.serviceStatusText(), QStringLiteral("not checked"));
        QCOMPARE(window.wakeStatusText(), QStringLiteral("not sent"));
    }

    void aSingleStepBlocksOtherActions() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), true, true)}, nullptr));
        auto script = std::make_shared<Script>();
        script->statuses = {ProbeStatus::Refused};
        script->probeDelayMs = 150;
        MainWindow window(store, fakeFactories(script));
        std::optional<bool> ready;
        QObject::connect(&window, &MainWindow::checkFinished, [&ready](bool r) { ready = r; });

        window.startCheckOnly();
        QVERIFY(window.isRunning());
        QVERIFY(!window.findChild<QPushButton*>(QStringLiteral("wakeConnectButton"))->isEnabled());
        window.startWakeAndConnect();  // must be ignored while the check is in flight
        window.startWakeOnly();
        window.startOpenClient();
        QCOMPARE(script->probesCreated, 1);
        QCOMPARE(script->wakersCreated, 0);

        QVERIFY(QTest::qWaitFor([&ready] { return ready.has_value(); }, 5000));
        QVERIFY(!window.isRunning());
        QVERIFY(window.findChild<QPushButton*>(QStringLiteral("wakeConnectButton"))->isEnabled());
        QVERIFY2(window.serviceStatusText().contains(QStringLiteral("refused")), qPrintable(window.serviceStatusText()));
    }

    void wakeFailureUpdatesBothFacts() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), true, false)}, nullptr));
        auto script = std::make_shared<Script>();
        script->statuses = {ProbeStatus::TimedOut};
        script->wakeOk = false;
        MainWindow window(store, fakeFactories(script));
        std::optional<Outcome> outcome;
        window.startWakeAndConnect();
        QVERIFY(waitForRun(window, outcome));
        QCOMPARE(*outcome, Outcome::WakeFailed);
        QCOMPARE(window.wakeStatusText(), QStringLiteral("failed"));
        QVERIFY2(!window.serviceStatusText().contains(QStringLiteral("still checking")), qPrintable(window.serviceStatusText()));
        QVERIFY2(window.serviceStatusText().contains(QStringLiteral("wake request failed")), qPrintable(window.serviceStatusText()));
        QVERIFY(window.explanationVisible());
    }

    void startupWarningIsKeptForTheUser() {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("profiles.json"));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("this is not json");
        file.close();
        MainWindow window(ProfileStore(path), fakeFactories(std::make_shared<Script>()));
        QVERIFY(window.profiles().empty());
        QVERIFY2(window.pendingWarningText().contains(QStringLiteral("moved")), qPrintable(window.pendingWarningText()));
    }

    void failedSaveKeepsListAndMemoryInStep() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("A"), false, false), sampleProfile(QStringLiteral("B"), false, false)}, nullptr));
        MainWindow window(store, fakeFactories(std::make_shared<Script>()));
        QCOMPARE(window.profiles().size(), std::size_t(2));

        // Make the folder read-only so the next save must fail.
        const QFile::Permissions original = QFile(dir.path()).permissions();
        QVERIFY(QFile::setPermissions(dir.path(), QFile::ReadOwner | QFile::ExeOwner));
        QString error;
        const bool removed = window.removeCurrentProfile(&error);
        QFile::setPermissions(dir.path(), original);  // restore before any assertion can bail out
        QVERIFY(!removed);
        QVERIFY(!error.isEmpty());
        QCOMPARE(window.profiles().size(), std::size_t(2));
        QCOMPARE(window.listCount(), 2);
        QVERIFY(window.currentProfile() != nullptr);
    }

    // ---- Quit when the client closes ----

    void quitOptionIsInTheRunMenuAndRemembered() {
        QVERIFY2(QSettings().fileName().startsWith(QDir::tempPath()) ||
                     QSettings().fileName().startsWith(QFileInfo(QDir::tempPath()).canonicalFilePath()),
                 qPrintable(QSettings().fileName()));  // never the user's own preferences
        QSettings().remove(QLatin1String(MainWindow::kQuitWhenClientClosesKey));
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        {
            MainWindow window(store, fakeFactories(std::make_shared<Script>()));
            auto* action = window.findChild<QAction*>(QStringLiteral("quitWhenClientClosesAction"));
            QVERIFY(action != nullptr);
            QVERIFY(action->isCheckable());
            QCOMPARE(action->text(), QStringLiteral("&Quit When Client Closes"));
            QVERIFY(action->isChecked());  // on by default
            QVERIFY(window.quitWhenClientCloses());
            action->trigger();             // as a click in the menu would
            QVERIFY(!window.quitWhenClientCloses());
        }
        {
            MainWindow window(store, fakeFactories(std::make_shared<Script>()));
            QVERIFY(!window.quitWhenClientCloses());
            window.setQuitWhenClientCloses(true);
        }
        MainWindow window(store, fakeFactories(std::make_shared<Script>()));
        QVERIFY(window.quitWhenClientCloses());
    }

    void quitsWhenTheLaunchedClientCloses() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), true, true)}, nullptr));
        auto script = std::make_shared<Script>();
        script->launchPid = startSleeper(1);
        QVERIFY(script->launchPid > 0);
        MainWindow window(store, fakeFactories(script));
        window.setQuitWhenClientCloses(true);
        int quits = 0;
        window.setQuitHook([&quits] { ++quits; });
        std::optional<Outcome> outcome;
        window.startWakeAndConnect();
        QVERIFY(waitForRun(window, outcome));
        QCOMPARE(*outcome, Outcome::ReadyWithoutWake);
        QVERIFY(window.isWatchingClient());
        QCOMPARE(window.watchedClientPid(), script->launchPid);
        QVERIFY2(window.timelineTexts().filter(QStringLiteral("Watching fake client (process %1) — WakeDeck will quit when it closes")
                                                   .arg(script->launchPid)).size() == 1,
                 qPrintable(window.timelineTexts().join(QLatin1Char('\n'))));
        QCOMPARE(quits, 0);
        QTRY_COMPARE_WITH_TIMEOUT(quits, 1, 5000);
        QVERIFY(processGone(script->launchPid));
        QVERIFY(!window.isWatchingClient());
        QVERIFY2(window.timelineTexts().filter(QStringLiteral("fake client closed (process %1); quitting WakeDeck")
                                                   .arg(script->launchPid)).size() == 1,
                 qPrintable(window.timelineTexts().join(QLatin1Char('\n'))));
        QTest::qWait(100);
        QCOMPARE(quits, 1);
    }

    void openClientIsWatchedToo() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), false, true)}, nullptr));
        auto script = std::make_shared<Script>();
        script->launchPid = startSleeper(1);
        QVERIFY(script->launchPid > 0);
        MainWindow window(store, fakeFactories(script));
        window.setQuitWhenClientCloses(true);
        int quits = 0;
        window.setQuitHook([&quits] { ++quits; });
        QSignalSpy step(&window, &MainWindow::stepFinished);
        window.startOpenClient();
        QTRY_COMPARE_WITH_TIMEOUT(step.count(), 1, 5000);
        QCOMPARE(window.watchedClientPid(), script->launchPid);
        QVERIFY(window.timelineTexts().filter(QStringLiteral("Watching fake client")).size() == 1);
        QTRY_COMPARE_WITH_TIMEOUT(quits, 1, 5000);
    }

    void staysOpenWhenTheOptionIsOff() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), true, true)}, nullptr));
        auto script = std::make_shared<Script>();
        script->launchPid = startSleeper(1);
        QVERIFY(script->launchPid > 0);
        MainWindow window(store, fakeFactories(script));
        window.setQuitWhenClientCloses(false);
        int quits = 0;
        window.setQuitHook([&quits] { ++quits; });
        std::optional<Outcome> outcome;
        window.startWakeAndConnect();
        QVERIFY(waitForRun(window, outcome));
        QCOMPARE(*outcome, Outcome::ReadyWithoutWake);
        QVERIFY(!window.isWatchingClient());
        QVERIFY(window.timelineTexts().filter(QStringLiteral("Watching")).isEmpty());
        QVERIFY(QTest::qWaitFor([&script] { return processGone(script->launchPid); }, 5000));
        QTest::qWait(300);
        QCOMPARE(quits, 0);
        window.setQuitWhenClientCloses(true);
    }

    void turningTheOptionOffStopsTheWatch() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), true, true)}, nullptr));
        auto script = std::make_shared<Script>();
        script->launchPid = startSleeper(1);
        QVERIFY(script->launchPid > 0);
        MainWindow window(store, fakeFactories(script));
        window.setQuitWhenClientCloses(true);
        int quits = 0;
        window.setQuitHook([&quits] { ++quits; });
        std::optional<Outcome> outcome;
        window.startWakeAndConnect();
        QVERIFY(waitForRun(window, outcome));
        QVERIFY(window.isWatchingClient());
        window.setQuitWhenClientCloses(false);
        QVERIFY(!window.isWatchingClient());
        QVERIFY(window.timelineTexts().filter(QStringLiteral("No longer watching fake client")).size() == 1);
        QVERIFY(QTest::qWaitFor([&script] { return processGone(script->launchPid); }, 5000));
        QTest::qWait(300);
        QCOMPARE(quits, 0);
        window.setQuitWhenClientCloses(true);
    }

    void aNewRunCancelsThePreviousWatch() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), true, true)}, nullptr));
        auto script = std::make_shared<Script>();
        const qint64 first = startSleeper(1);
        QVERIFY(first > 0);
        script->launchPid = first;
        MainWindow window(store, fakeFactories(script));
        window.setQuitWhenClientCloses(true);
        int quits = 0;
        window.setQuitHook([&quits] { ++quits; });
        std::optional<Outcome> outcome;
        window.startWakeAndConnect();
        QVERIFY(waitForRun(window, outcome));
        QCOMPARE(window.watchedClientPid(), first);

        // The second run's client reports no process of its own (already running).
        script->launchPid = 0;
        outcome.reset();
        window.startWakeAndConnect();
        QVERIFY(!window.isWatchingClient());  // stopped as soon as the run starts
        QVERIFY(QTest::qWaitFor([&outcome] { return outcome.has_value(); }, 5000));
        QVERIFY(!window.isWatchingClient());
        QVERIFY2(window.timelineTexts().filter(QStringLiteral("Not watching fake client")).size() == 1,
                 qPrintable(window.timelineTexts().join(QLatin1Char('\n'))));

        // A third run with a new client: only that one is watched.
        const qint64 third = startSleeper(3);
        QVERIFY(third > 0);
        script->launchPid = third;
        outcome.reset();
        window.startWakeAndConnect();
        QVERIFY(QTest::qWaitFor([&outcome] { return outcome.has_value(); }, 5000));
        QCOMPARE(window.watchedClientPid(), third);
        QVERIFY(QTest::qWaitFor([first] { return processGone(first); }, 5000));
        QTest::qWait(300);
        QCOMPARE(quits, 0);  // the first client's exit is no longer WakeDeck's business
        QTRY_COMPARE_WITH_TIMEOUT(quits, 1, 6000);
    }

    void aClientWakeDeckOpenedIsWatchedAgain() {
        // Open mode: the first run starts the client, which stays open after the
        // stream; the next run and Open client only bring it to the front. It is
        // still the copy WakeDeck started, so it is watched again each time.
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), true, true)}, nullptr));
        auto script = std::make_shared<Script>();
        const qint64 own = startSleeper(2);
        QVERIFY(own > 0);
        script->launchPid = own;
        MainWindow window(store, fakeFactories(script));
        window.setQuitWhenClientCloses(true);
        int quits = 0;
        window.setQuitHook([&quits] { ++quits; });
        std::optional<Outcome> outcome;
        window.startWakeAndConnect();
        QVERIFY(waitForRun(window, outcome));
        QCOMPARE(window.watchedClientPid(), own);

        script->launchPid = 0;
        script->runningPid = own;
        outcome.reset();
        window.startWakeAndConnect();
        QVERIFY(QTest::qWaitFor([&outcome] { return outcome.has_value(); }, 5000));
        QCOMPARE(*outcome, Outcome::ReadyWithoutWake);
        QCOMPARE(window.watchedClientPid(), own);
        QVERIFY2(window.timelineTexts().filter(QStringLiteral("opened by WakeDeck earlier) — WakeDeck will quit when it closes")).size() == 1,
                 qPrintable(window.timelineTexts().join(QLatin1Char('\n'))));

        QSignalSpy step(&window, &MainWindow::stepFinished);
        window.startOpenClient();
        QVERIFY(!window.isWatchingClient());
        QTRY_COMPARE_WITH_TIMEOUT(step.count(), 1, 5000);
        QCOMPARE(window.watchedClientPid(), own);

        QCOMPARE(quits, 0);
        QTRY_COMPARE_WITH_TIMEOUT(quits, 1, 5000);
        QCOMPARE(window.ownedClientPid(), qint64(0));
    }

    void aClientWakeDeckDidNotStartIsNeverWatched() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), true, true)}, nullptr));
        auto script = std::make_shared<Script>();
        const qint64 users = startSleeper(4);  // a copy the user opened
        const qint64 own = startSleeper(2);
        QVERIFY(users > 0 && own > 0);
        MainWindow window(store, fakeFactories(script));
        window.setQuitWhenClientCloses(true);
        int quits = 0;
        window.setQuitHook([&quits] { ++quits; });
        auto run = [&window] {
            std::optional<Outcome> outcome;
            QObject::connect(&window, &MainWindow::runFinished, &window, [&outcome](Outcome o) { outcome = o; },
                             Qt::SingleShotConnection);
            window.startWakeAndConnect();
            return QTest::qWaitFor([&outcome] { return outcome.has_value(); }, 5000) && *outcome == Outcome::ReadyWithoutWake;
        };

        // Already running before WakeDeck ever started a client.
        script->runningPid = users;
        QVERIFY(run());
        QVERIFY(!window.isWatchingClient());
        QCOMPARE(window.ownedClientPid(), qint64(0));
        QVERIFY(window.timelineTexts().filter(QStringLiteral("Not watching fake client: WakeDeck did not start")).size() == 1);

        // WakeDeck starts one; a later run finds the user's copy instead.
        script->launchPid = own;
        script->runningPid = 0;
        QVERIFY(run());
        QCOMPARE(window.watchedClientPid(), own);
        script->launchPid = 0;
        script->runningPid = users;
        QVERIFY(run());
        QVERIFY(!window.isWatchingClient());
        QCOMPARE(window.ownedClientPid(), own);  // still followed, but no longer quits WakeDeck

        // Once WakeDeck's copy has ended, its old process id means nothing.
        QVERIFY(QTest::qWaitFor([own] { return processGone(own); }, 5000));
        QTRY_COMPARE_WITH_TIMEOUT(window.ownedClientPid(), qint64(0), 2000);
        QCOMPARE(quits, 0);
        script->runningPid = own;
        QVERIFY(run());
        QVERIFY(!window.isWatchingClient());

        QVERIFY(QTest::qWaitFor([users] { return processGone(users); }, 7000));
        QTest::qWait(300);
        QCOMPARE(quits, 0);
    }

    void openedClientIsWatchedAgainEndToEnd() {
        // The real launcher and the real open path, with the windowless fake
        // agent as the client: the first run opens it and watches it; the second
        // only brings it to the front and watches it again, because WakeDeck
        // started it; when it ends, the quit hook runs.
        QTemporaryDir dir;
        const TempAppBundle bundle = makeAgentBundle(dir);
        const QString app = bundle.path();
        QVERIFY(!app.isEmpty());
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        Profile profile = sampleProfile(QStringLiteral("PC"), false, true);
        profile.client.path = app;  // a custom bundle without arguments is opened
        QVERIFY(store.save({profile}, nullptr));
        auto script = std::make_shared<Script>();
        const MainWindow::FactoriesFor fakes = fakeFactories(script);
        MainWindow window(store, [fakes](const Profile& p) {
            SessionFactories factories = fakes(p);
            factories.launcher = makeLauncherFactory(p.client, p.check.host);
            return factories;
        });
        window.setQuitWhenClientCloses(true);
        int quits = 0;
        window.setQuitHook([&quits] { ++quits; });

        std::optional<Outcome> outcome;
        window.startWakeAndConnect();
        QVERIFY(waitForRun(window, outcome, 15000));
        QCOMPARE(*outcome, Outcome::ReadyWithoutWake);
        const qint64 agent = window.watchedClientPid();
        QVERIFY2(agent > 0, qPrintable(window.timelineTexts().join(QLatin1Char('\n'))));
        const auto endAgent = qScopeGuard([agent] { ::kill(static_cast<pid_t>(agent), SIGTERM); });

        outcome.reset();
        window.startWakeAndConnect();
        QVERIFY(QTest::qWaitFor([&outcome] { return outcome.has_value(); }, 15000));
        QCOMPARE(*outcome, Outcome::ReadyWithoutWake);
        QCOMPARE(window.watchedClientPid(), agent);
        QVERIFY2(window.timelineTexts().filter(QStringLiteral("opened by WakeDeck earlier")).size() == 1,
                 qPrintable(window.timelineTexts().join(QLatin1Char('\n'))));
        QCOMPARE(quits, 0);

        ::kill(static_cast<pid_t>(agent), SIGTERM);
        QTRY_COMPARE_WITH_TIMEOUT(quits, 1, 5000);
    }

    void ownershipIsKeptWhileTheOptionIsOff() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), true, true)}, nullptr));
        auto script = std::make_shared<Script>();
        const qint64 own = startSleeper(2);
        QVERIFY(own > 0);
        script->launchPid = own;
        MainWindow window(store, fakeFactories(script));
        window.setQuitWhenClientCloses(false);
        int quits = 0;
        window.setQuitHook([&quits] { ++quits; });
        std::optional<Outcome> outcome;
        window.startWakeAndConnect();
        QVERIFY(waitForRun(window, outcome));
        QVERIFY(!window.isWatchingClient());
        QCOMPARE(window.ownedClientPid(), own);
        QVERIFY(window.timelineTexts().filter(QStringLiteral("atching")).isEmpty());

        window.setQuitWhenClientCloses(true);
        script->launchPid = 0;
        script->runningPid = own;
        outcome.reset();
        window.startWakeAndConnect();
        QVERIFY(QTest::qWaitFor([&outcome] { return outcome.has_value(); }, 5000));
        QCOMPARE(window.watchedClientPid(), own);
        QTRY_COMPARE_WITH_TIMEOUT(quits, 1, 5000);
    }

    void singleStepsStopTheWatch() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), true, true)}, nullptr));
        auto script = std::make_shared<Script>();
        MainWindow window(store, fakeFactories(script));
        window.setQuitWhenClientCloses(true);
        int quits = 0;
        window.setQuitHook([&quits] { ++quits; });
        QSignalSpy steps(&window, &MainWindow::stepFinished);
        const std::vector<std::function<void()>> stepActions = {
            [&window] { window.startCheckOnly(); },
            [&window] { window.startWakeOnly(); },
            [&window] { window.startOpenClient(); },  // finds no process of its own below
        };
        std::vector<qint64> clients;
        for (std::size_t i = 0; i < stepActions.size(); ++i) {
            const qint64 pid = startSleeper(2);
            QVERIFY(pid > 0);
            clients.push_back(pid);
            script->launchPid = pid;
            std::optional<Outcome> outcome;
            QObject::connect(&window, &MainWindow::runFinished, &window, [&outcome](Outcome o) { outcome = o; },
                             Qt::SingleShotConnection);
            window.startWakeAndConnect();
            QVERIFY(QTest::qWaitFor([&outcome] { return outcome.has_value(); }, 5000));
            QCOMPARE(window.watchedClientPid(), pid);

            script->launchPid = 0;
            stepActions[i]();
            QVERIFY2(!window.isWatchingClient(), qPrintable(QStringLiteral("step %1").arg(i)));
            QTRY_COMPARE_WITH_TIMEOUT(steps.count(), static_cast<int>(i + 1), 5000);
            QVERIFY2(!window.isWatchingClient(), qPrintable(QStringLiteral("step %1").arg(i)));
        }
        for (const qint64 pid : clients) QVERIFY(QTest::qWaitFor([pid] { return processGone(pid); }, 5000));
        QTest::qWait(300);
        QCOMPARE(quits, 0);
    }

    void failedRunsStartNoWatch() {
        const qint64 pid = startSleeper(1);  // what every launcher below reports, even failing
        QVERIFY(pid > 0);
        int quits = 0;
        struct Case {
            Outcome expected;
            std::vector<ProbeStatus> statuses;
            bool launchOk;
            int overallTimeoutMs;
            bool cancel;
        };
        const std::vector<Case> cases = {
            {Outcome::TimedOut, {ProbeStatus::TimedOut}, true, 60, false},
            {Outcome::LaunchFailed, {ProbeStatus::Ready}, false, 2000, false},
            {Outcome::Cancelled, {ProbeStatus::TimedOut}, true, 10000, true},
        };
        for (const Case& c : cases) {
            QTemporaryDir dir;
            const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
            Profile profile = sampleProfile(QStringLiteral("PC"), true, true);
            profile.overallTimeoutMs = c.overallTimeoutMs;
            QVERIFY(store.save({profile}, nullptr));
            auto script = std::make_shared<Script>();
            script->statuses = c.statuses;
            script->launchOk = c.launchOk;
            script->launchPid = pid;
            MainWindow window(store, fakeFactories(script));
            window.setQuitWhenClientCloses(true);
            window.setQuitHook([&quits] { ++quits; });
            std::optional<Outcome> outcome;
            window.startWakeAndConnect();
            if (c.cancel) QTimer::singleShot(30, &window, [&window] { window.cancelRun(); });
            QVERIFY(waitForRun(window, outcome));
            QCOMPARE(*outcome, c.expected);
            QVERIFY(!window.isWatchingClient());
            QCOMPARE(window.ownedClientPid(), qint64(0));
            QVERIFY2(window.timelineTexts().filter(QStringLiteral("atching")).isEmpty(),
                     qPrintable(window.timelineTexts().join(QLatin1Char('\n'))));
        }
        QVERIFY(QTest::qWaitFor([pid] { return processGone(pid); }, 5000));
        QTest::qWait(300);
        QCOMPARE(quits, 0);
    }

    // ---- Resending and every local network (1.2) ----

    void wakeFactCountsResends() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), true, false)}, nullptr));
        auto script = std::make_shared<Script>();
        script->probeDelayMs = 10;
        script->statuses = std::vector<ProbeStatus>(15, ProbeStatus::TimedOut);
        script->statuses.push_back(ProbeStatus::Ready);
        MainWindow window(store, fakeFactories(script));
        window.setSessionConfigHook([](SessionConfig& config) { config.resendIntervalMs = 30; });
        std::optional<Outcome> outcome;
        window.startWakeAndConnect();
        QVERIFY(waitForRun(window, outcome));
        QCOMPARE(*outcome, Outcome::ReadyAfterWake);
        QVERIFY2(script->wakersCreated >= 3, qPrintable(QString::number(script->wakersCreated)));
        const QString fact = window.wakeStatusText();
        // A resend still in flight when the service answered may not be counted, so no exact number.
        QVERIFY2(fact.startsWith(QStringLiteral("sent ")) && fact.contains(QStringLiteral(" times, last at ")), qPrintable(fact));
        QVERIFY2(fact.endsWith(QStringLiteral("(10 packets to 192.0.2.255 (ports 9 x5, 7 x5))")), qPrintable(fact));
        QCOMPARE(window.timelineTexts().filter(QStringLiteral("Wake request sent again (2nd time)")).size(), 1);
        QCOMPARE(window.timelineTexts().filter(QStringLiteral("Wake request sent: ")).size(), 1);
    }

    void detailsPaneShowsResendAndDestination() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        Profile everyNetwork = sampleProfile(QStringLiteral("Local PC"), true, false);
        everyNetwork.wake->destinationMode = WakeDestination::LocalNetworks;
        everyNetwork.wake->target.destination.clear();
        everyNetwork.wake->resendSeconds = 0;
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), true, false), everyNetwork}, nullptr));
        MainWindow window(store, fakeFactories(std::make_shared<Script>()));
        window.selectProfile(QStringLiteral("PC"));
        QCOMPARE(window.wakeDetailsText(), QStringLiteral("10 packets to 192.0.2.255 (ports 9 x5, 7 x5); again every 15 s while waiting"));
        window.selectProfile(QStringLiteral("Local PC"));
        QCOMPARE(window.wakeDetailsText(), QStringLiteral("10 packets to every local network of this Mac (ports 9 x5, 7 x5); sent once"));
    }

    void editorChoosesEveryLocalNetworkAndResend() {
        Profile profile = sampleProfile(QStringLiteral("Local PC"), true, false);
        profile.wake->destinationMode = WakeDestination::LocalNetworks;
        profile.wake->target.destination.clear();
        profile.wake->resendSeconds = 30;
        profile.pollIntervalMs = 4000;  // the editor works in whole seconds
        ProfileEditorDialog dialog(profile, false);
        auto* mode = dialog.findChild<QComboBox*>(QStringLiteral("destinationModeCombo"));
        auto* address = dialog.findChild<QLineEdit*>(QStringLiteral("destinationEdit"));
        auto* resend = dialog.findChild<QSpinBox*>(QStringLiteral("resendSpin"));
        QVERIFY(mode && address && resend);
        QCOMPARE(mode->itemText(0), QStringLiteral("Every local network this Mac is on"));
        QCOMPARE(mode->itemText(1), QStringLiteral("A specific address"));
        QCOMPARE(mode->currentData().toString(), QStringLiteral("localNetworks"));
        QVERIFY(!address->isEnabled());
        QCOMPARE(resend->value(), 30);
        QString error;
        auto collected = dialog.collect(&error);
        QVERIFY2(collected.has_value(), qPrintable(error));
        QCOMPARE(toJson(*collected), toJson(profile));

        // A specific address: the field is enabled and required again.
        mode->setCurrentIndex(1);
        QVERIFY(address->isEnabled());
        QVERIFY(!dialog.collect(&error).has_value());
        QVERIFY2(error.contains(QStringLiteral("send")), qPrintable(error));
        address->setText(QStringLiteral("192.168.1.255"));
        collected = dialog.collect(&error);
        QVERIFY2(collected.has_value(), qPrintable(error));
        QCOMPARE(collected->wake->destinationMode, WakeDestination::Address);
        QCOMPARE(collected->wake->target.destination, std::string("192.168.1.255"));

        // Back to every network: whatever is in the address field is not stored.
        mode->setCurrentIndex(0);
        collected = dialog.collect(&error);
        QVERIFY2(collected.has_value(), qPrintable(error));
        QVERIFY(collected->wake->target.destination.empty());

        // "Send again every": 0 reads "Only once"; 1 to 4 seconds are refused.
        resend->setValue(3);
        QVERIFY(!dialog.collect(&error).has_value());
        QVERIFY2(error.contains(QStringLiteral("Send again every")), qPrintable(error));
        resend->setValue(0);
        QCOMPARE(resend->text(), QStringLiteral("Only once"));
        collected = dialog.collect(&error);
        QVERIFY2(collected.has_value(), qPrintable(error));
        QCOMPARE(collected->wake->resendSeconds, 0);
    }

    void newComputerDefaultsToASpecificAddress() {
        ProfileEditorDialog dialog(Profile{}, true);
        QCOMPARE(dialog.findChild<QComboBox*>(QStringLiteral("destinationModeCombo"))->currentData().toString(), QStringLiteral("address"));
        QCOMPARE(dialog.findChild<QSpinBox*>(QStringLiteral("resendSpin"))->value(), 15);
        dialog.findChild<QCheckBox*>(QStringLiteral("wakeEnabled"))->setChecked(true);
        QVERIFY(dialog.findChild<QLineEdit*>(QStringLiteral("destinationEdit"))->isEnabled());
    }

    // ---- Notification and progress ----

    void notifyOptionIsInTheRunMenuAndRemembered() {
        QSettings().remove(QLatin1String(MainWindow::kNotifyWhenReadyKey));
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        {
            MainWindow window(store, fakeFactories(std::make_shared<Script>()));
            auto* action = window.findChild<QAction*>(QStringLiteral("notifyWhenReadyAction"));
            QVERIFY(action != nullptr);
            QVERIFY(action->isCheckable());
            QCOMPARE(action->text(), QStringLiteral("&Notify When Ready"));
            QVERIFY(action->isChecked());  // on by default
            action->trigger();
            QVERIFY(!window.notifyWhenReady());
        }
        QCOMPARE(QSettings().value(QLatin1String(MainWindow::kNotifyWhenReadyKey)).toBool(), false);
        {
            MainWindow window(store, fakeFactories(std::make_shared<Script>()));
            QVERIFY(!window.notifyWhenReady());
            window.setNotifyWhenReady(true);
        }
        MainWindow window(store, fakeFactories(std::make_shared<Script>()));
        QVERIFY(window.notifyWhenReady());
    }

    void notifiesHowEachRunEndedWhenInactive() {
        struct Case {
            Outcome expected;
            bool withWake;
            bool withClient;
            std::vector<ProbeStatus> statuses;
            bool wakeOk;
            bool launchOk;
            int overallTimeoutMs;
            QString title;
            QString bodyStart;
        };
        const std::vector<Case> cases = {
            {Outcome::ReadyWithoutWake, true, true, {ProbeStatus::Ready}, true, true, 2000, QStringLiteral("PC is ready"),
             QStringLiteral("Service was already ready")},
            {Outcome::ReadyAfterWake, true, false, {ProbeStatus::TimedOut, ProbeStatus::Ready}, true, true, 2000,
             QStringLiteral("PC is ready"), QStringLiteral("Service ready")},
            {Outcome::TimedOut, true, false, {ProbeStatus::TimedOut}, true, true, 60, QStringLiteral("PC did not answer"),
             QStringLiteral("No answer from")},
            {Outcome::WakeFailed, true, false, {ProbeStatus::TimedOut}, false, true, 2000, QStringLiteral("Could not wake PC"),
             QStringLiteral("The wake request could not be sent")},
            {Outcome::LaunchFailed, false, true, {ProbeStatus::Ready}, true, false, 2000,
             QStringLiteral("PC is ready, but the client did not open"), QStringLiteral("The service answered, but the client")},
        };
        for (const Case& c : cases) {
            QTemporaryDir dir;
            const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
            Profile profile = sampleProfile(QStringLiteral("PC"), c.withWake, c.withClient);
            profile.overallTimeoutMs = c.overallTimeoutMs;
            QVERIFY(store.save({profile}, nullptr));
            auto script = std::make_shared<Script>();
            script->statuses = c.statuses;
            script->wakeOk = c.wakeOk;
            script->launchOk = c.launchOk;
            MainWindow window(store, fakeFactories(script));
            const auto log = useFakeSystem(window);
            std::optional<Outcome> outcome;
            window.startWakeAndConnect();
            QVERIFY(waitForRun(window, outcome));
            QCOMPARE(*outcome, c.expected);
            QCOMPARE(log->notifications.size(), std::size_t(1));
            QCOMPARE(log->notifications[0].first, c.title);
            const QString body = log->notifications[0].second;
            QVERIFY2(body.startsWith(c.bodyStart), qPrintable(body));
            QVERIFY2(body.endsWith(QLatin1Char('.')) && !body.contains(QLatin1Char('\n')), qPrintable(body));
        }
    }

    void noNotificationWhenActiveOffCancelledOrForSingleSteps() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        Profile profile = sampleProfile(QStringLiteral("PC"), true, true);
        profile.overallTimeoutMs = 10000;
        QVERIFY(store.save({profile}, nullptr));
        auto script = std::make_shared<Script>();
        MainWindow window(store, fakeFactories(script));
        const auto log = useFakeSystem(window);
        auto run = [&window] {
            std::optional<Outcome> outcome;
            QObject::connect(&window, &MainWindow::runFinished, &window, [&outcome](Outcome o) { outcome = o; },
                             Qt::SingleShotConnection);
            window.startWakeAndConnect();
            return QTest::qWaitFor([&outcome] { return outcome.has_value(); }, 5000) ? outcome : std::nullopt;
        };

        log->active = true;  // the user is looking at WakeDeck
        QCOMPARE(run(), std::optional<Outcome>(Outcome::ReadyWithoutWake));
        log->active = false;
        window.setNotifyWhenReady(false);
        QCOMPARE(run(), std::optional<Outcome>(Outcome::ReadyWithoutWake));
        window.setNotifyWhenReady(true);

        script->statuses = {ProbeStatus::TimedOut};
        QTimer::singleShot(50, &window, [&window] { window.cancelRun(); });
        QCOMPARE(run(), std::optional<Outcome>(Outcome::Cancelled));

        QSignalSpy steps(&window, &MainWindow::stepFinished);
        window.startCheckOnly();
        QTRY_COMPARE_WITH_TIMEOUT(steps.count(), 1, 5000);
        window.startWakeOnly();
        QTRY_COMPARE_WITH_TIMEOUT(steps.count(), 2, 5000);
        window.startOpenClient();
        QTRY_COMPARE_WITH_TIMEOUT(steps.count(), 3, 5000);
        QTest::qWait(50);
        QVERIFY(log->notifications.empty());

        script->statuses = {ProbeStatus::Ready};  // the same window still notifies when it should
        QCOMPARE(run(), std::optional<Outcome>(Outcome::ReadyWithoutWake));
        QCOMPARE(log->notifications.size(), std::size_t(1));
    }

    void aReadyRunIsJudgedByTheMomentTheServiceAnswered() {
        // Review finding B: the client takes the focus before the run ends.
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), true, true)}, nullptr));
        auto script = std::make_shared<Script>();
        MainWindow window(store, fakeFactories(script));
        const auto log = useFakeSystem(window);

        // Active when the service answered, inactive at the end: no notification.
        log->active = true;
        script->onLaunch = [log] { log->active = false; };
        std::optional<Outcome> outcome;
        window.startWakeAndConnect();
        QVERIFY(waitForRun(window, outcome));
        QCOMPARE(*outcome, Outcome::ReadyWithoutWake);
        QVERIFY(!log->active);
        QVERIFY(log->notifications.empty());

        // Inactive when it answered, active at the end: one notification.
        log->active = false;
        script->onLaunch = [log] { log->active = true; };
        script->probesCreated = 0;
        outcome.reset();
        window.startWakeAndConnect();
        QVERIFY(waitForRun(window, outcome));
        QCOMPARE(*outcome, Outcome::ReadyWithoutWake);
        QCOMPARE(log->notifications.size(), std::size_t(1));
        QCOMPARE(log->notifications.front().first, QStringLiteral("PC is ready"));

        // A timeout is judged at the end, as before.
        script->statuses = {ProbeStatus::TimedOut};
        script->probesCreated = 0;
        script->onLaunch = {};
        log->active = true;
        Profile slow = sampleProfile(QStringLiteral("PC"), true, true);
        slow.overallTimeoutMs = 60;
        QVERIFY(window.addProfile(slow));
        outcome.reset();
        QTimer::singleShot(0, &window, [log] { log->active = false; });
        window.startWakeAndConnect();
        QVERIFY(waitForRun(window, outcome));
        QCOMPARE(*outcome, Outcome::TimedOut);
        QCOMPARE(log->notifications.size(), std::size_t(2));
        QCOMPARE(log->notifications.back().first, QStringLiteral("PC did not answer"));
    }

    void switchedOffNotificationsAreNotedOncePerLaunch() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), true, true)}, nullptr));
        auto script = std::make_shared<Script>();
        MainWindow window(store, fakeFactories(script));
        const auto log = useFakeSystem(window);
        log->refuse = true;
        const QString line = QStringLiteral("Notifications are switched off for WakeDeck (System Settings ▸ Notifications)");

        std::optional<Outcome> outcome;
        window.startWakeAndConnect();
        QVERIFY(waitForRun(window, outcome));
        QTRY_COMPARE_WITH_TIMEOUT(window.timelineTexts().filter(line).size(), 1, 2000);
        QTest::qWait(50);
        QCOMPARE(window.timelineTexts().filter(line).size(), 1);

        outcome.reset();
        window.startWakeAndConnect();  // a new timeline; the note is not repeated
        QVERIFY(QTest::qWaitFor([&outcome] { return outcome.has_value(); }, 5000));
        QTest::qWait(50);
        QCOMPARE(log->notifications.size(), std::size_t(2));
        QVERIFY2(window.timelineTexts().filter(line).isEmpty(), qPrintable(window.timelineTexts().join(QLatin1Char('\n'))));
    }

    void progressIsShownWhileWaitingAndClearedAtTheEnd() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        Profile profile = sampleProfile(QStringLiteral("PC"), true, false);
        profile.overallTimeoutMs = 1300;
        QVERIFY(store.save({profile}, nullptr));
        auto script = std::make_shared<Script>();
        script->statuses = {ProbeStatus::TimedOut};
        MainWindow window(store, fakeFactories(script));
        const auto log = useFakeSystem(window);
        window.setProgressIntervalMs(50);  // many updates within the run, however loaded the Mac is
        QVERIFY(!window.progressVisible());
        std::optional<Outcome> outcome;
        window.startWakeAndConnect();
        QTRY_VERIFY_WITH_TIMEOUT(window.progressVisible(), 2000);
        QVERIFY2(QRegularExpression(QStringLiteral("^0:0\\d of up to 0:01$")).match(window.progressText()).hasMatch(),
                 qPrintable(window.progressText()));
        QVERIFY(waitForRun(window, outcome));
        QCOMPARE(*outcome, Outcome::TimedOut);
        QVERIFY(!window.progressVisible());
        QVERIFY(window.progressText().isEmpty());
        QCOMPARE(window.progressPermille(), 0);

        QVERIFY2(log->dock.size() >= 3, qPrintable(QString::number(log->dock.size())));  // start, ticks, clear
        QCOMPARE(log->dock.back(), kDockCleared);
        QCOMPARE(countOf(log->dock, kDockCleared), 1);
        double previous = 0.0;
        for (std::size_t i = 0; i + 1 < log->dock.size(); ++i) {
            QVERIFY(log->dock[i] >= previous);
            QVERIFY(log->dock[i] <= wakedeck::app::kMaxWaitFraction);
            previous = log->dock[i];
        }
        QVERIFY2(previous > 0.5, qPrintable(QString::number(previous)));  // the last tick, near the end of 1.3 s
    }

    void progressCountsFromTheStartOfTheRun() {
        // Review finding F: without a learned time the bar runs against the limit,
        // which counts from the start of the run, so it reaches the limit.
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        Profile profile = sampleProfile(QStringLiteral("PC"), true, false);
        profile.overallTimeoutMs = 10000;
        QVERIFY(store.save({profile}, nullptr));
        auto script = std::make_shared<Script>();
        script->statuses = {ProbeStatus::TimedOut};
        script->probeDelayMs = 1100;  // the first check alone takes over a second
        MainWindow window(store, fakeFactories(script));
        useFakeSystem(window);
        window.setProgressIntervalMs(20);
        window.startWakeAndConnect();
        QTRY_VERIFY_WITH_TIMEOUT(window.progressVisible(), 5000);
        // The wake request went out after the first check, but the time shown
        // includes that check.
        QVERIFY2(window.progressText().startsWith(QStringLiteral("0:01 of up to 0:10")), qPrintable(window.progressText()));
        std::optional<Outcome> outcome;
        QTimer::singleShot(0, &window, [&window] { window.cancelRun(); });
        QVERIFY(waitForRun(window, outcome));
    }

    void progressAlsoWhenWaitingWithoutWake() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), false, false)}, nullptr));
        auto script = std::make_shared<Script>();
        script->statuses = {ProbeStatus::Refused, ProbeStatus::Refused, ProbeStatus::Ready};
        script->probeDelayMs = 20;
        MainWindow window(store, fakeFactories(script));
        const auto log = useFakeSystem(window);
        bool seen = false;
        QTimer poll;
        QObject::connect(&poll, &QTimer::timeout, &window, [&] { seen = seen || window.progressVisible(); });
        poll.start(5);
        std::optional<Outcome> outcome;
        window.startWakeAndConnect();
        QVERIFY(waitForRun(window, outcome));
        QCOMPARE(*outcome, Outcome::ReadyWithoutWake);
        QVERIFY(seen);
        QVERIFY(!window.progressVisible());
        QVERIFY(log->dock.size() >= 2);
        QVERIFY(log->dock.front() < 0.1);
        QCOMPARE(log->dock.back(), kDockCleared);
    }

    void noProgressWhenTheFirstCheckSucceeds() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), true, true)}, nullptr));
        auto script = std::make_shared<Script>();
        MainWindow window(store, fakeFactories(script));
        const auto log = useFakeSystem(window);
        std::optional<Outcome> outcome;
        window.startWakeAndConnect();
        QVERIFY(waitForRun(window, outcome));
        QCOMPARE(*outcome, Outcome::ReadyWithoutWake);
        QVERIFY(log->dock.empty());
        QVERIFY(!window.progressVisible());
    }

    void closingTheWindowClearsTheProgress() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        Profile profile = sampleProfile(QStringLiteral("PC"), true, false);
        profile.overallTimeoutMs = 10000;
        QVERIFY(store.save({profile}, nullptr));
        auto script = std::make_shared<Script>();
        script->statuses = {ProbeStatus::TimedOut};
        MainWindow window(store, fakeFactories(script));
        const auto log = useFakeSystem(window);
        window.startWakeAndConnect();
        QTRY_VERIFY_WITH_TIMEOUT(window.progressVisible(), 2000);
        QVERIFY2(window.progressText().endsWith(QStringLiteral("of up to 0:10")), qPrintable(window.progressText()));
        window.keepWaiting();  // the limit grows by a minute
        QVERIFY2(window.progressText().endsWith(QStringLiteral("of up to 1:10")), qPrintable(window.progressText()));
        QSignalSpy finished(&window, &MainWindow::runFinished);
        QVERIFY(window.close());  // never shown, so the test application is not asked to quit
        QVERIFY(!window.progressVisible());
        QCOMPARE(log->dock.back(), kDockCleared);
        QCOMPARE(finished.size(), 1);
        QCOMPARE(finished.constFirst().constFirst().value<Outcome>(), Outcome::Cancelled);
        QCOMPARE(countOf(log->dock, kDockCleared), 1);
    }

    void waitProgressFunction() {
        using wakedeck::app::waitProgress;
        QCOMPARE(waitProgress(0, 0, 120000).fraction, 0.0);
        QCOMPARE(waitProgress(0, 0, 120000).text, QStringLiteral("0:00 of up to 2:00"));
        QCOMPARE(waitProgress(12000, 0, 120000).fraction, 0.1);
        QCOMPARE(waitProgress(12000, 0, 120000).text, QStringLiteral("0:12 of up to 2:00"));
        QCOMPARE(waitProgress(114000, 0, 120000).fraction, 0.95);
        QCOMPARE(waitProgress(119999, 0, 120000).fraction, 0.95);  // never full while still waiting
        QCOMPARE(waitProgress(300000, 0, 120000).fraction, 0.95);
        QCOMPARE(waitProgress(300000, 0, 120000).text, QStringLiteral("5:00 of up to 2:00"));
        QCOMPARE(waitProgress(-500, 0, 120000).fraction, 0.0);
        QCOMPARE(waitProgress(5000, 0, 0).fraction, 0.0);
        // With a typical time the fraction runs against it instead of the limit.
        QCOMPARE(waitProgress(15000, 30000, 120000).fraction, 0.5);
        QCOMPARE(waitProgress(12000, 30000, 120000).text, QStringLiteral("usually about 0:30 — 0:12 so far"));
        QCOMPARE(waitProgress(45000, 30000, 120000).fraction, 0.95);
    }

    void diagnoseWritesItsReportWithoutTheSystemServices() {
        using wakedeck::app::diagnoseTarget;
        QCOMPARE(diagnoseTarget({QStringLiteral("WakeDeck")}), std::optional<QString>());
        QCOMPARE(diagnoseTarget({QStringLiteral("WakeDeck"), QStringLiteral("--diagnose"), QStringLiteral("/tmp/x.txt")}),
                 std::optional<QString>(QStringLiteral("/tmp/x.txt")));
        QCOMPARE(diagnoseTarget({QStringLiteral("WakeDeck"), QStringLiteral("--diagnose")}), std::optional<QString>(QString()));

        // On the offscreen platform: nothing of the system's is asked, the
        // picture is still drawn.
        QTemporaryDir dir;
        const QString report = dir.filePath(QStringLiteral("diagnose.txt"));
        QCOMPARE(wakedeck::app::runDiagnose(report), 0);
        QFile file(report);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QStringList lines = QString::fromUtf8(file.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        QCOMPARE(lines.size(), 9);
        QVERIFY(lines[0].startsWith(QStringLiteral("version=")));
        QCOMPARE(lines[1], QStringLiteral("platform=offscreen"));
        QCOMPARE(lines[2], QStringLiteral("bundleId=none"));
        QCOMPARE(lines[3], QStringLiteral("notifications=unavailable"));
        QCOMPARE(lines[4], QStringLiteral("dockTile=unavailable"));
        QCOMPARE(lines[5], QStringLiteral("urlScheme=none"));
        // Tailscale: the suite points the tool at a missing path, so it is never run.
        QCOMPARE(lines[6], QStringLiteral("tailscaleCli=not found"));
        QVERIFY2(lines[7].startsWith(QStringLiteral("tailscaleState=error: ")), qPrintable(lines[7]));
        QCOMPARE(lines[8], QStringLiteral("tailscalePeers=0"));
        QFile picture(report + QStringLiteral(".dock.png"));
        QVERIFY(picture.open(QIODevice::ReadOnly));
        QCOMPARE(picture.read(8), QByteArray("\x89PNG\r\n\x1a\n", 8));
        QVERIFY(picture.size() > 1000);

        QVERIFY(wakedeck::app::runDiagnose(dir.filePath(QStringLiteral("no-such-folder/diagnose.txt"))) != 0);
        QVERIFY(wakedeck::app::runDiagnose(QString()) != 0);
    }

    // ---- A profiles file that was not read is never written (review finding A) ----

    void aRefusedStoreIsNeverWritten() {
        QTemporaryDir dir;
        struct Case {
            QString file;
            QByteArray content;
        };
        const std::vector<Case> cases = {
            {QStringLiteral("profiles.json"), R"({"schemaVersion": 3, "profiles": [{"name": "Future PC", "check": {"host": "h"}}]})"},
            {QStringLiteral("single.json"), R"({"schemaVersion": 2, "name": "Exported PC", "check": {"host": "h"}})"},
        };
        for (const Case& c : cases) {
            const QString path = dir.filePath(c.file);
            {
                QFile file(path);
                QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
                file.write(c.content);
            }
            MainWindow window{ProfileStore(path), fakeFactories(std::make_shared<Script>())};
            QVERIFY(window.profiles().empty());
            QVERIFY(!window.storeRefusal().isEmpty());
            QString error;
            QVERIFY(!window.addProfile(sampleProfile(QStringLiteral("New PC"), true, false), &error));
            QVERIFY2(error.contains(QStringLiteral("Nothing was changed")), qPrintable(error));
            QVERIFY(!window.loadExample(&error));
            error.clear();
            QVERIFY(!window.updateProfile(QStringLiteral("Future PC"), sampleProfile(QStringLiteral("Other PC"), false, false), &error));
            QVERIFY2(error.contains(QStringLiteral("Nothing was changed")), qPrintable(error));
            // Removing needs a computer in the list, and a refused file lists none.
            QVERIFY(window.profiles().empty());
            QFile file(path);
            QVERIFY(file.open(QIODevice::ReadOnly));
            QCOMPARE(file.readAll(), c.content);
            QVERIFY(!QFile::exists(ProfileStore(path).v1BackupPath()));
        }
    }

    // ---- Learned timing and Tailscale in the window ----

    void aFailedLaunchAfterAWakeIsRecorded() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), true, true)}, nullptr));
        auto script = std::make_shared<Script>();
        script->statuses = {ProbeStatus::TimedOut, ProbeStatus::Ready};
        script->launchOk = false;
        MainWindow window(store, fakeFactories(script));
        std::optional<Outcome> outcome;
        window.startWakeAndConnect();
        QVERIFY(waitForRun(window, outcome));
        QCOMPARE(*outcome, Outcome::LaunchFailed);
        QCOMPARE(window.timingHistory().entries(QStringLiteral("PC")).size(), std::size_t(1));
    }

    void withoutAWakeTheProgressRunsAgainstTheLimit() {
        // Learned times exist, but the wake was switched off since: the bar must
        // not wait for a wake request that never comes.
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        Profile profile = sampleProfile(QStringLiteral("PC"), false, false);
        profile.overallTimeoutMs = 10000;
        QVERIFY(store.save({profile}, nullptr));
        const TimingHistory history(dir.filePath(QStringLiteral("history.json")));
        for (int i = 0; i < 3; ++i) QVERIFY(history.record(QStringLiteral("PC"), 30000));
        auto script = std::make_shared<Script>();
        script->statuses = {ProbeStatus::Refused};
        script->probeDelayMs = 50;
        MainWindow window(store, fakeFactories(script));
        useFakeSystem(window);
        window.setProgressIntervalMs(20);
        window.startWakeAndConnect();
        QTRY_VERIFY_WITH_TIMEOUT(window.progressVisible(), 2000);
        QVERIFY2(window.progressText().endsWith(QStringLiteral(" of up to 0:10")), qPrintable(window.progressText()));
        QTRY_VERIFY_WITH_TIMEOUT(window.progressText().startsWith(QStringLiteral("0:01 of up to 0:10")), 5000);  // it moves
        QVERIFY(window.progressPermille() > 0);
        std::optional<Outcome> outcome;
        QTimer::singleShot(0, &window, [&window] { window.cancelRun(); });
        QVERIFY(waitForRun(window, outcome));
    }

    void keepWaitingIsRefusedOnceTimedOut() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        Profile profile = sampleProfile(QStringLiteral("PC"), true, false);
        profile.check.host = QStringLiteral("100.64.0.10");
        profile.overallTimeoutMs = 60;
        QVERIFY(store.save({profile}, nullptr));
        auto script = std::make_shared<Script>();
        script->statuses = {ProbeStatus::TimedOut};
        script->tailscaleState = QStringLiteral("Running");
        script->lateReadMs = 600;  // the read at the timeout answers late
        MainWindow window(store, fakeFactories(script));
        useFakeSystem(window);
        QPushButton* keep = nullptr;
        for (QPushButton* button : window.findChildren<QPushButton*>()) {
            if (button->text() == QStringLiteral("Keep waiting 1:00")) keep = button;
        }
        QVERIFY(keep != nullptr);
        std::optional<Outcome> outcome;
        QObject::connect(&window, &MainWindow::runFinished, [&outcome](Outcome o) { outcome = o; });
        window.startWakeAndConnect();
        QTRY_VERIFY_WITH_TIMEOUT(!window.timelineTexts().filter(QStringLiteral("Timed out after")).isEmpty(), 3000);
        QVERIFY(!outcome.has_value());  // still reading Tailscale
        QVERIFY(keep->isHidden());
        const QString before = window.progressText();
        window.keepWaiting();
        QVERIFY(window.timelineTexts().filter(QStringLiteral("Waiting one more minute")).isEmpty());
        QCOMPARE(window.progressText(), before);
        QTRY_VERIFY_WITH_TIMEOUT(outcome.has_value(), 5000);
        QCOMPARE(*outcome, Outcome::TimedOut);
        QCOMPARE(script->readersAsked, 2);
    }

    void checkNowAddsWhatTailscaleShows() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        Profile tailnet = sampleProfile(QStringLiteral("Tailnet PC"), true, false);
        tailnet.check.host = QStringLiteral("100.64.0.10");
        QVERIFY(store.save({tailnet, sampleProfile(QStringLiteral("Local PC"), true, false)}, nullptr));
        auto script = std::make_shared<Script>();
        script->statuses = {ProbeStatus::TimedOut};
        script->tailscaleState = QStringLiteral("Running");
        MainWindow window(store, fakeFactories(script));
        int checks = 0;
        QObject::connect(&window, &MainWindow::checkFinished, [&checks](bool) { ++checks; });
        const QString line = QStringLiteral("Tailscale is connected; it shows living-room-pc online");

        window.selectProfile(QStringLiteral("Tailnet PC"));
        window.startCheckOnly();
        QTRY_COMPARE_WITH_TIMEOUT(checks, 1, 3000);
        QVERIFY(!window.isRunning());
        QVERIFY2(window.timelineTexts().filter(line).size() == 1, qPrintable(window.timelineTexts().join(QLatin1Char('\n'))));
        QCOMPARE(script->readersAsked, 1);

        // Ready: nothing to add, no reader.
        script->statuses = {ProbeStatus::Ready};
        script->probesCreated = 0;
        window.startCheckOnly();
        QTRY_COMPARE_WITH_TIMEOUT(checks, 2, 3000);
        QCOMPARE(script->readersAsked, 1);
        QVERIFY(window.timelineTexts().filter(QStringLiteral("Tailscale")).isEmpty());

        // Another kind of host: never a reader.
        script->statuses = {ProbeStatus::TimedOut};
        script->probesCreated = 0;
        window.selectProfile(QStringLiteral("Local PC"));
        window.startCheckOnly();
        QTRY_COMPARE_WITH_TIMEOUT(checks, 3, 3000);
        QCOMPARE(script->readersAsked, 1);
        QVERIFY(window.timelineTexts().filter(QStringLiteral("Tailscale")).isEmpty());

        // No answer from the tool: no line.
        script->tailscaleState.clear();
        script->probesCreated = 0;
        window.selectProfile(QStringLiteral("Tailnet PC"));
        window.startCheckOnly();
        QTRY_COMPARE_WITH_TIMEOUT(checks, 4, 3000);
        QCOMPARE(script->readersAsked, 2);
        QVERIFY(window.timelineTexts().filter(QStringLiteral("Tailscale")).isEmpty());
    }

    void helpExplainsResendsNetworksTailscaleAndLearnedTime() {
        const QString text = MainWindow::howWakingWorksText();
        QVERIFY(text.contains(QStringLiteral("every %1 seconds by default").arg(WakeConfig::kDefaultResendSeconds)));
        QVERIFY(text.contains(QStringLiteral("Every local network this Mac is on")));
        QVERIFY(text.contains(QStringLiteral("Tailscale's own status command on this Mac")));
        QVERIFY(text.contains(QStringLiteral("nothing is stored or sent anywhere")));
        QVERIFY(text.contains(QStringLiteral("Learned time")));
        QVERIFY(!text.contains(QStringLiteral("so it is awake and connected")));
    }

    void aSecondRunShowsTheLearnedTime() {
        QTemporaryDir dir;
        const QString storePath = dir.filePath(QStringLiteral("profiles.json"));
        const ProfileStore store(storePath);
        QVERIFY(store.save({sampleProfile(QStringLiteral("Gaming PC"), true, false)}, nullptr));
        auto script = std::make_shared<Script>();
        script->statuses = {ProbeStatus::TimedOut, ProbeStatus::TimedOut, ProbeStatus::Ready};
        MainWindow window(store, fakeFactories(script));
        std::optional<Outcome> outcome;
        window.startWakeAndConnect();
        QVERIFY(waitForRun(window, outcome));
        QCOMPARE(*outcome, Outcome::ReadyAfterWake);
        QVERIFY(window.timelineTexts().filter(QStringLiteral("Last time")).isEmpty());  // nothing learned yet
        const QString historyPath = dir.filePath(QStringLiteral("history.json"));
        QVERIFY(QFile::exists(historyPath));
        QCOMPARE(window.timingHistory().path(), historyPath);
        QCOMPARE(window.timingHistory().entries(QStringLiteral("gaming pc")).size(), std::size_t(1));

        script->probesCreated = 0;
        outcome.reset();
        window.startWakeAndConnect();
        QVERIFY(waitForRun(window, outcome));
        QCOMPARE(*outcome, Outcome::ReadyAfterWake);
        const QStringList texts = window.timelineTexts();
        const QStringList learned = texts.filter(QRegularExpression(QStringLiteral("  Last time: \\d:\\d\\d$")));
        QCOMPARE(learned.size(), 1);
        int sent = -1;
        for (int i = 0; i < texts.size() && sent < 0; ++i) {
            if (texts[i].contains(QStringLiteral("  Wake request sent: "))) sent = i;
        }
        QVERIFY(sent >= 0);
        QCOMPARE(texts.indexOf(learned.first()), sent + 1);  // right after the wake request
        QCOMPARE(window.timingHistory().entries(QStringLiteral("Gaming PC")).size(), std::size_t(2));

        // A run that is ready at once, and one that times out, record nothing.
        script->statuses = {ProbeStatus::Ready};
        script->probesCreated = 0;
        outcome.reset();
        window.startWakeAndConnect();
        QVERIFY(waitForRun(window, outcome));
        QCOMPARE(*outcome, Outcome::ReadyWithoutWake);
        QCOMPARE(window.timingHistory().entries(QStringLiteral("Gaming PC")).size(), std::size_t(2));
    }

    void theLearnedTimeFeedsTheProgress() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        Profile profile = sampleProfile(QStringLiteral("PC"), true, false);
        profile.overallTimeoutMs = 10000;
        QVERIFY(store.save({profile}, nullptr));
        const TimingHistory history(dir.filePath(QStringLiteral("history.json")));
        for (int i = 0; i < 3; ++i) QVERIFY(history.record(QStringLiteral("PC"), 30000));
        auto script = std::make_shared<Script>();
        script->statuses = {ProbeStatus::TimedOut};
        MainWindow window(store, fakeFactories(script));
        const auto log = useFakeSystem(window);
        window.startWakeAndConnect();
        QTRY_VERIFY_WITH_TIMEOUT(window.progressVisible(), 2000);
        QTRY_VERIFY_WITH_TIMEOUT(!window.timelineTexts().filter(QStringLiteral("Usually ready")).isEmpty(), 2000);
        QVERIFY2(window.timelineTexts().filter(QStringLiteral("Usually ready about 0:30 after the wake request (last 3 runs)")).size() == 1,
                 qPrintable(window.timelineTexts().join(QLatin1Char('\n'))));
        QVERIFY2(window.progressText().startsWith(QStringLiteral("usually about 0:30 — 0:0")), qPrintable(window.progressText()));
        QVERIFY(!log->dock.empty());
        std::optional<Outcome> outcome;
        QTimer::singleShot(0, &window, [&window] { window.cancelRun(); });
        QVERIFY(waitForRun(window, outcome));
        QCOMPARE(history.entries(QStringLiteral("PC")).size(), std::size_t(3));  // a cancelled run adds nothing
    }

    void deletingAndRenamingCarryTheHistory() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("Gaming PC"), true, false), sampleProfile(QStringLiteral("Office PC"), true, false)},
                           nullptr));
        const TimingHistory history(dir.filePath(QStringLiteral("history.json")));
        QVERIFY(history.record(QStringLiteral("Gaming PC"), 20000));
        QVERIFY(history.record(QStringLiteral("Office PC"), 40000));
        MainWindow window(store, fakeFactories(std::make_shared<Script>()));
        window.selectProfile(QStringLiteral("Gaming PC"));
        Profile renamed = *window.currentProfile();
        renamed.name = QStringLiteral("Den PC");
        QString error;
        QVERIFY2(window.updateProfile(QStringLiteral("Gaming PC"), renamed, &error), qPrintable(error));
        QVERIFY(findProfile(window.profiles(), QStringLiteral("Gaming PC")) == nullptr);
        QVERIFY(history.entries(QStringLiteral("Gaming PC")).empty());
        QCOMPARE(history.learned(QStringLiteral("Den PC"))->lastMs, qint64(20000));
        // An edit that keeps the name keeps the history where it is.
        Profile same = *window.currentProfile();
        same.notes = QStringLiteral("edited");
        QVERIFY(window.updateProfile(QStringLiteral("den pc"), same, &error));
        QCOMPARE(history.entries(QStringLiteral("Den PC")).size(), std::size_t(1));

        window.selectProfile(QStringLiteral("Office PC"));
        QVERIFY(window.removeCurrentProfile(&error));
        QVERIFY(history.entries(QStringLiteral("Office PC")).empty());
        QCOMPARE(history.entries(QStringLiteral("Den PC")).size(), std::size_t(1));
    }

    void tailscaleOffEndsTheRunAtOnce() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        Profile profile = sampleProfile(QStringLiteral("Living Room PC"), true, false);
        profile.check.host = QStringLiteral("100.64.0.10");
        QVERIFY(store.save({profile}, nullptr));
        auto script = std::make_shared<Script>();
        script->tailscaleState = QStringLiteral("Stopped");
        MainWindow window(store, fakeFactories(script));
        const auto log = useFakeSystem(window);
        std::optional<Outcome> outcome;
        window.startWakeAndConnect();
        QVERIFY(waitForRun(window, outcome));
        QCOMPARE(*outcome, Outcome::TailscaleOff);
        QCOMPARE(script->probesCreated, 0);
        QCOMPARE(script->wakersCreated, 0);
        QCOMPARE(window.serviceStatusText(), QStringLiteral("not checked: Tailscale is off on this Mac"));
        QCOMPARE(window.wakeStatusText(), QStringLiteral("not sent"));
        QVERIFY(window.explanationVisible());
        QVERIFY2(window.explanationText().contains(QStringLiteral("Turn Tailscale on and try again")), qPrintable(window.explanationText()));
        QPushButton* tryAgain = nullptr;
        for (QPushButton* button : window.findChildren<QPushButton*>()) {
            if (button->text() == QStringLiteral("Try again")) tryAgain = button;
        }
        QVERIFY(tryAgain != nullptr);
        QVERIFY(!tryAgain->isHidden());
        QVERIFY(!window.locateOffered());
        QVERIFY(window.timelineTexts().filter(QStringLiteral("Tailscale is not connected on this Mac (state: Stopped)")).size() == 1);
        QCOMPARE(log->notifications.size(), std::size_t(1));
        QCOMPARE(log->notifications.front().first, QStringLiteral("Living Room PC cannot be reached"));
        QVERIFY(log->notifications.front().second.startsWith(QStringLiteral("Tailscale is not connected on this Mac")));
        QVERIFY(!QFile::exists(dir.filePath(QStringLiteral("history.json"))));

        // Running, with the computer shown online: the run goes on and says so.
        script->tailscaleState = QStringLiteral("Running");
        outcome.reset();
        window.startWakeAndConnect();
        QVERIFY(waitForRun(window, outcome));
        QCOMPARE(*outcome, Outcome::ReadyWithoutWake);
        QVERIFY2(window.timelineTexts().filter(QStringLiteral("Tailscale is connected; it shows living-room-pc online")).size() == 1,
                 qPrintable(window.timelineTexts().join(QLatin1Char('\n'))));
    }

    // ---- Editor ----

    void editorRoundTrip() {
        Profile profile = sampleProfile(QStringLiteral("Round Trip"), true, false);
        profile.notes = QStringLiteral("notes here");
        profile.client.preset = ClientConfig::Preset::Moonlight;
        profile.client.launchMode = QStringLiteral("stream");
        profile.client.appName = QStringLiteral("Desktop");
        profile.pollIntervalMs = 4000;
        profile.overallTimeoutMs = 90000;
        ProfileEditorDialog dialog(profile, false);
        QString error;
        const auto collected = dialog.collect(&error);
        QVERIFY2(collected.has_value(), qPrintable(error));
        QCOMPARE(toJson(*collected), toJson(profile));
    }

    void editorValidatesStepByStep() {
        ProfileEditorDialog dialog(Profile{}, true);
        QString error;
        QVERIFY(!dialog.collect(&error).has_value());
        QVERIFY2(error.contains(QStringLiteral("name")), qPrintable(error));

        dialog.findChild<QLineEdit*>(QStringLiteral("nameEdit"))->setText(QStringLiteral("PC"));
        QVERIFY(!dialog.collect(&error).has_value());
        QVERIFY2(error.contains(QStringLiteral("host")), qPrintable(error));

        dialog.findChild<QLineEdit*>(QStringLiteral("hostEdit"))->setText(QStringLiteral("pc.example.net"));
        QVERIFY2(dialog.collect(&error).has_value(), qPrintable(error));  // a check-only computer is complete

        dialog.findChild<QCheckBox*>(QStringLiteral("wakeEnabled"))->setChecked(true);
        dialog.findChild<QLineEdit*>(QStringLiteral("macEdit"))->setText(QStringLiteral("nope"));
        QVERIFY(!dialog.collect(&error).has_value());
        QVERIFY2(error.contains(QStringLiteral("MAC")), qPrintable(error));

        dialog.findChild<QLineEdit*>(QStringLiteral("macEdit"))->setText(QStringLiteral("00-00-5e-00-53-2a"));
        QVERIFY(!dialog.collect(&error).has_value());
        QVERIFY2(error.contains(QStringLiteral("send")), qPrintable(error));

        dialog.findChild<QLineEdit*>(QStringLiteral("destinationEdit"))->setText(QStringLiteral("192.168.1.255"));
        dialog.findChild<QLineEdit*>(QStringLiteral("portsEdit"))->setText(QStringLiteral("9,x"));
        QVERIFY(!dialog.collect(&error).has_value());
        QVERIFY2(error.contains(QStringLiteral("ports")), qPrintable(error));

        dialog.findChild<QLineEdit*>(QStringLiteral("portsEdit"))->setText(QStringLiteral("9,7"));
        dialog.findChild<QComboBox*>(QStringLiteral("clientCombo"))->setCurrentIndex(2);  // custom, no path
        QVERIFY(!dialog.collect(&error).has_value());
        QVERIFY2(error.contains(QStringLiteral("path")), qPrintable(error));

        dialog.findChild<QLineEdit*>(QStringLiteral("clientPathEdit"))->setText(QStringLiteral("/usr/bin/true"));
        const auto profile = dialog.collect(&error);
        QVERIFY2(profile.has_value(), qPrintable(error));
        QCOMPARE(QString::fromStdString(profile->wake->mac.toString()), QStringLiteral("00:00:5E:00:53:2A"));
        QCOMPARE(profile->client.preset, ClientConfig::Preset::Custom);
    }

    void editorMoonlightNeedsAnAppToStream() {
        Profile profile = sampleProfile(QStringLiteral("PC"), false, false);
        profile.client.preset = ClientConfig::Preset::Moonlight;
        ProfileEditorDialog dialog(profile, false);
        dialog.findChild<QComboBox*>(QStringLiteral("launchCombo"))->setCurrentIndex(1);  // stream
        QString error;
        QVERIFY(!dialog.collect(&error).has_value());
        QVERIFY2(error.contains(QStringLiteral("app")), qPrintable(error));
        dialog.findChild<QLineEdit*>(QStringLiteral("appEdit"))->setText(QStringLiteral("Desktop"));
        const auto collected = dialog.collect(&error);
        QVERIFY2(collected.has_value(), qPrintable(error));
        QCOMPARE(collected->client.appName, QStringLiteral("Desktop"));
        QCOMPARE(collected->client.launchMode, QStringLiteral("stream"));
    }

    // ---- F1: URL Scheme & Dock Menu ----

    void urlCommandParsing() {
        using app::UrlAction;
        using app::parseWakeDeckUrl;

        QString error;
        const auto c1 = parseWakeDeckUrl(QUrl(QStringLiteral("wakedeck://connect/Living%20Room%20PC")), &error);
        QVERIFY2(c1.has_value(), qPrintable(error));
        QCOMPARE(c1->action, UrlAction::Connect);
        QCOMPARE(c1->profileName, QStringLiteral("Living Room PC"));

        const auto c2 = parseWakeDeckUrl(QUrl(QStringLiteral("wakedeck://check/Living%20Room%20PC")), &error);
        QVERIFY2(c2.has_value(), qPrintable(error));
        QCOMPARE(c2->action, UrlAction::Check);

        const auto c3 = parseWakeDeckUrl(QUrl(QStringLiteral("wakedeck://wake/Living%20Room%20PC")), &error);
        QVERIFY2(c3.has_value(), qPrintable(error));
        QCOMPARE(c3->action, UrlAction::Wake);

        const auto c4 = parseWakeDeckUrl(QUrl(QStringLiteral("wakedeck://open/Living%20Room%20PC")), &error);
        QVERIFY2(c4.has_value(), qPrintable(error));
        QCOMPARE(c4->action, UrlAction::Open);

        // Query fallback:
        const auto cQuery = parseWakeDeckUrl(QUrl(QStringLiteral("wakedeck://connect?profile=My%20PC")), &error);
        QVERIFY2(cQuery.has_value(), qPrintable(error));
        QCOMPARE(cQuery->profileName, QStringLiteral("My PC"));

        // Case insensitivity:
        const auto cCase = parseWakeDeckUrl(QUrl(QStringLiteral("WAKEDECK://CONNECT/Living%20Room%20PC/")), &error);
        QVERIFY2(cCase.has_value(), qPrintable(error));
        QCOMPARE(cCase->action, UrlAction::Connect);
        QCOMPARE(cCase->profileName, QStringLiteral("Living Room PC"));

        // Invalid scheme:
        QVERIFY(!parseWakeDeckUrl(QUrl(QStringLiteral("https://connect/My%20PC")), &error).has_value());
        QVERIFY(error.contains(QStringLiteral("scheme")));

        // Invalid action:
        QVERIFY(!parseWakeDeckUrl(QUrl(QStringLiteral("wakedeck://destroy/My%20PC")), &error).has_value());
        QVERIFY(error.contains(QStringLiteral("destroy")));

        // Extra path segments:
        QVERIFY(!parseWakeDeckUrl(QUrl(QStringLiteral("wakedeck://connect/a/b")), &error).has_value());
        QVERIFY(error.contains(QStringLiteral("Extra path")));

        // Missing profile:
        QVERIFY(!parseWakeDeckUrl(QUrl(QStringLiteral("wakedeck://connect/")), &error).has_value());
        QVERIFY(!parseWakeDeckUrl(QUrl(QStringLiteral("wakedeck://connect?profile=")), &error).has_value());
    }

    void urlCommandWindowExecution() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));

        Profile pFull = sampleProfile(QStringLiteral("Full PC"), true, true);
        Profile pNoWake = sampleProfile(QStringLiteral("NoWake PC"), false, true);
        pNoWake.wake = std::nullopt;
        Profile pNoClient = sampleProfile(QStringLiteral("NoClient PC"), true, false);
        pNoClient.client.preset = ClientConfig::Preset::None;

        QVERIFY(store.save({pFull, pNoWake, pNoClient}, nullptr));

        auto script = std::make_shared<Script>();
        MainWindow window(store, fakeFactories(script));

        QString error;
        // Connect
        QVERIFY(window.openUrl(QUrl(QStringLiteral("wakedeck://connect/Full%20PC")), &error));
        QCOMPARE(window.currentProfile()->name, QStringLiteral("Full PC"));
        QVERIFY(window.isRunning());

        // Busy refusal
        QVERIFY(!window.openUrl(QUrl(QStringLiteral("wakedeck://check/Full%20PC")), &error));
        QVERIFY(error.contains(QStringLiteral("in progress")));

        window.cancelRun();
        // Wait until run finishes cancel
        QTRY_VERIFY(!window.isRunning());

        // Check
        QVERIFY(window.openUrl(QUrl(QStringLiteral("wakedeck://check/Full%20PC")), &error));
        QTRY_VERIFY(!window.isRunning());

        // Wake on profile with wake switched off
        QVERIFY(!window.openUrl(QUrl(QStringLiteral("wakedeck://wake/NoWake%20PC")), &error));
        QVERIFY(error.contains(QStringLiteral("switched off")));

        // Open on profile with no client configured
        QVERIFY(!window.openUrl(QUrl(QStringLiteral("wakedeck://open/NoClient%20PC")), &error));
        QVERIFY(error.contains(QStringLiteral("no client")));

        // Missing profile
        QVERIFY(!window.openUrl(QUrl(QStringLiteral("wakedeck://connect/NoSuchPC")), &error));
        QVERIFY(error.contains(QStringLiteral("not found")));
    }

    void dockMenuTracksStateAndSignals() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("Living Room PC"), true, true)}, nullptr));

        auto script = std::make_shared<Script>();
        script->probeDelayMs = 100;
        MainWindow window(store, fakeFactories(script));

        auto fakeDock = std::make_unique<FakeDockMenu>();
        FakeDockMenu* dockPtr = fakeDock.get();
        window.setDockMenu(std::move(fakeDock));

        // When idle with profiles
        QVERIFY(!dockPtr->calls.empty());
        QCOMPARE(dockPtr->calls.back().profileNames.size(), 1);
        QCOMPARE(dockPtr->calls.back().profileNames.first(), QStringLiteral("Living Room PC"));
        QVERIFY(!dockPtr->calls.back().running);

        // Start run via dock menu signal
        emit dockPtr->connectRequested(QStringLiteral("Living Room PC"));
        QVERIFY(window.isRunning());
        QVERIFY(dockPtr->calls.back().running);
        QCOMPARE(dockPtr->calls.back().runningProfile, QStringLiteral("Living Room PC"));
        QVERIFY(dockPtr->calls.back().cancellable);

        // Cancel via dock menu signal
        emit dockPtr->cancelRequested();
        QTRY_VERIFY(!window.isRunning());
        QVERIFY(!dockPtr->calls.back().running);
    }

    // ---- F2: Duplicate & Reorder Computers ----

    void updateProfilePreservesListOrder() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        Profile pa = sampleProfile(QStringLiteral("Alpha"), false, false);
        Profile pb = sampleProfile(QStringLiteral("Beta"), false, false);
        Profile pc = sampleProfile(QStringLiteral("Gamma"), false, false);
        QVERIFY(store.save({pa, pb, pc}, nullptr));

        MainWindow window(store, fakeFactories(std::make_shared<Script>()));
        QCOMPARE(window.profiles().size(), std::size_t(3));

        // Rename Beta to Beta2: should remain at index 1
        Profile pb2 = pb;
        pb2.name = QStringLiteral("Beta2");
        QString error;
        QVERIFY(window.updateProfile(QStringLiteral("Beta"), pb2, &error));
        QCOMPARE(window.profiles().size(), std::size_t(3));
        QCOMPARE(window.profiles()[0].name, QStringLiteral("Alpha"));
        QCOMPARE(window.profiles()[1].name, QStringLiteral("Beta2"));
        QCOMPARE(window.profiles()[2].name, QStringLiteral("Gamma"));
        QCOMPARE(window.profileNameAt(1), QStringLiteral("Beta2"));

        // Rename Beta2 onto Gamma: Gamma replaced, Beta2 remains at slot 1
        Profile pGamma = pb2;
        pGamma.name = QStringLiteral("Gamma");
        QVERIFY(window.updateProfile(QStringLiteral("Beta2"), pGamma, &error));
        QCOMPARE(window.profiles().size(), std::size_t(2));
        QCOMPARE(window.profiles()[0].name, QStringLiteral("Alpha"));
        QCOMPARE(window.profiles()[1].name, QStringLiteral("Gamma"));
    }

    void duplicateProfileAndMoveActions() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        Profile pa = sampleProfile(QStringLiteral("A"), false, false);
        Profile pb = sampleProfile(QStringLiteral("B"), false, false);
        QVERIFY(store.save({pa, pb}, nullptr));

        MainWindow window(store, fakeFactories(std::make_shared<Script>()));

        // Duplicate A -> adds "A Copy"
        QString error;
        QVERIFY(window.duplicateProfile(QStringLiteral("A"), QString(), &error));
        QCOMPARE(window.profiles().size(), std::size_t(3));
        QCOMPARE(window.profiles()[2].name, QStringLiteral("A Copy"));

        // Move B (at row 1) Up by delta -1 -> order becomes B, A, A Copy
        window.selectProfile(QStringLiteral("B"));
        QVERIFY(window.moveCurrentProfile(-1, &error));
        QCOMPARE(window.profiles()[0].name, QStringLiteral("B"));
        QCOMPARE(window.profiles()[1].name, QStringLiteral("A"));
        QCOMPARE(window.profiles()[2].name, QStringLiteral("A Copy"));

        // Move B Down by delta +1 -> order becomes A, B, A Copy
        QVERIFY(window.moveCurrentProfile(1, &error));
        QCOMPARE(window.profiles()[0].name, QStringLiteral("A"));
        QCOMPARE(window.profiles()[1].name, QStringLiteral("B"));
        QCOMPARE(window.profiles()[2].name, QStringLiteral("A Copy"));
    }

    void refusedStoreSafetyInGui() {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("profiles.json"));
        // Create schema version 99 file to force refusal
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("{\"schemaVersion\": 99, \"profiles\": []}");
        file.close();

        MainWindow window(ProfileStore(path), fakeFactories(std::make_shared<Script>()));
        QVERIFY(!window.storeRefusal().isEmpty());

        QString error;
        QVERIFY(!window.duplicateProfile(QStringLiteral("A"), QString(), &error));
        QVERIFY(!window.moveCurrentProfile(1, &error));
        QCOMPARE(window.importMoonlightHosts({}, false, &error), -1);
    }

    // ---- F3: Tailscale Peer Picker & Moonlight Importer ----

    void tailscalePeerPickerInEditor() {
        Profile p = sampleProfile(QStringLiteral("Test"), false, false);
        ProfileEditorDialog dialog(p, false);

        TailscalePeer peer;
        peer.hostName = QStringLiteral("living-room-pc");
        peer.dnsName = QStringLiteral("living-room-pc.example-tailnet.ts.net.");
        peer.addresses = {QStringLiteral("100.64.0.10")};
        peer.online = true;

        dialog.applyTailscalePeer(peer);
        auto* hostEdit = dialog.findChild<QLineEdit*>(QStringLiteral("hostEdit"));
        QVERIFY(hostEdit != nullptr);
        QCOMPARE(hostEdit->text(), QStringLiteral("living-room-pc.example-tailnet.ts.net"));

        // Tailscale reader factory injection
        TailscaleStatus status;
        status.available = true;
        status.backendState = QStringLiteral("Stopped");
        dialog.setTailscaleReaderFactory([status](QObject* parent) -> TailscaleReader* {
            return new FakeTailscaleReader(status, parent);
        });

        auto* btn = dialog.findChild<QPushButton*>(QStringLiteral("chooseTailscaleButton"));
        QVERIFY(btn != nullptr);
        btn->click();
    }

    void moonlightImportInWindow() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        Profile existing = sampleProfile(QStringLiteral("Gaming PC"), false, false);
        existing.check.host = QStringLiteral("192.168.1.10");
        QVERIFY(store.save({existing}, nullptr));

        MainWindow window(store, fakeFactories(std::make_shared<Script>()));

        MoonlightHost h1;
        h1.name = QStringLiteral("Gaming PC");
        h1.localAddress = QStringLiteral("192.168.1.99");

        MoonlightHost h2;
        h2.name = QStringLiteral("Office PC");
        h2.localAddress = QStringLiteral("192.168.1.100");

        // Without replace: Gaming PC skipped, Office PC added
        QString error;
        int imported = window.importMoonlightHosts({h1, h2}, false, &error);
        QCOMPARE(imported, 1);
        QCOMPARE(window.profiles().size(), std::size_t(2));
        QCOMPARE(window.profiles()[0].check.host, QStringLiteral("192.168.1.10"));
        QCOMPARE(window.profiles()[1].name, QStringLiteral("Office PC"));

        // With replace: Gaming PC replaced
        imported = window.importMoonlightHosts({h1}, true, &error);
        QCOMPARE(imported, 1);
        QCOMPARE(window.profiles()[0].check.host, QStringLiteral("192.168.1.99"));
    }

    // ---- F4: Check All Computers ----

    void checkAllComputersInWindow() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        Profile p1 = sampleProfile(QStringLiteral("PC1"), false, false);
        Profile p2 = sampleProfile(QStringLiteral("PC2"), false, false);
        QVERIFY(store.save({p1, p2}, nullptr));

        auto script = std::make_shared<Script>();
        script->statuses = {ProbeStatus::Ready, ProbeStatus::Refused};

        MainWindow window(store, fakeFactories(script));

        int readyCount = -1;
        int totalCount = -1;
        bool finished = false;
        QObject::connect(&window, &MainWindow::checkAllFinished, [&](int r, int t) {
            readyCount = r;
            totalCount = t;
            finished = true;
        });

        window.startCheckAll();
        QTRY_VERIFY(finished);

        QCOMPARE(readyCount, 1);
        QCOMPARE(totalCount, 2);
        QCOMPARE(window.profileCheckBadge(QStringLiteral("PC1")), QStringLiteral("ready"));
        QCOMPARE(window.profileCheckBadge(QStringLiteral("PC2")), QStringLiteral("not ready"));
        QCOMPARE(window.serviceStatusText(), QStringLiteral("checked all: 1 of 2 ready"));

        // Verify selectProfile still works with badges on list items
        window.selectProfile(QStringLiteral("pc2"));
        QCOMPARE(window.currentProfile()->name, QStringLiteral("PC2"));
        window.selectProfile(QStringLiteral("pc1"));
        QCOMPARE(window.currentProfile()->name, QStringLiteral("PC1"));
    }

    void quitActionAndMenuRoles() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        Profile profile = sampleProfile(QStringLiteral("PC"), true, false);
        profile.overallTimeoutMs = 10000;
        QVERIFY(store.save({profile}, nullptr));

        auto script = std::make_shared<Script>();
        script->statuses = {ProbeStatus::TimedOut};

        MainWindow window(store, fakeFactories(script));
        const auto log = useFakeSystem(window);
        window.setProgressIntervalMs(50);
        window.setQuitWhenClientCloses(true);

        auto* quitWhenClientClosesAction = window.findChild<QAction*>(QStringLiteral("quitWhenClientClosesAction"));
        QVERIFY(quitWhenClientClosesAction != nullptr);
        QCOMPARE(quitWhenClientClosesAction->menuRole(), QAction::NoRole);

        auto* aboutAction = window.findChild<QAction*>(QStringLiteral("aboutAction"));
        QVERIFY(aboutAction != nullptr);
        QCOMPARE(aboutAction->menuRole(), QAction::AboutRole);

        auto* quitAction = window.findChild<QAction*>(QStringLiteral("quitAction"));
        QVERIFY(quitAction != nullptr);
        QCOMPARE(quitAction->menuRole(), QAction::QuitRole);
        QCOMPARE(quitAction->shortcut(), QKeySequence(QKeySequence::Quit));

        int quits = 0;
        window.setQuitHook([&quits] { ++quits; });

        window.startWakeAndConnect();
        QTRY_VERIFY_WITH_TIMEOUT(window.isRunning(), 2000);
        QTRY_VERIFY_WITH_TIMEOUT(window.progressVisible(), 2000);

        quitAction->trigger();

        QCOMPARE(quits, 1);
        QVERIFY(!window.isRunning());
        QVERIFY(!window.progressVisible());
        QVERIFY(!log->dock.empty());
        QCOMPARE(log->dock.back(), kDockCleared);
        QCOMPARE(window.quitWhenClientCloses(), true);
    }

    void editingRenamingAndDeletingClearCheckAllBadges() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        Profile p1 = sampleProfile(QStringLiteral("Alpha"), false, false);
        Profile p2 = sampleProfile(QStringLiteral("Beta"), false, false);
        Profile p3 = sampleProfile(QStringLiteral("Gamma"), false, false);
        Profile p4 = sampleProfile(QStringLiteral("Delta"), false, false);
        QVERIFY(store.save({p1, p2, p3, p4}, nullptr));

        auto script = std::make_shared<Script>();
        script->statuses = {ProbeStatus::Ready, ProbeStatus::Ready, ProbeStatus::Ready, ProbeStatus::Ready};

        MainWindow window(store, fakeFactories(script));

        bool finished = false;
        QObject::connect(&window, &MainWindow::checkAllFinished, [&](int, int) {
            finished = true;
        });

        window.startCheckAll();
        QTRY_VERIFY(finished);

        auto* list = window.findChild<QListWidget*>(QStringLiteral("profileList"));
        QVERIFY(list != nullptr);
        QCOMPARE(list->count(), 4);

        QCOMPARE(window.profileCheckBadge(QStringLiteral("Alpha")), QStringLiteral("ready"));
        QCOMPARE(window.profileCheckBadge(QStringLiteral("Beta")), QStringLiteral("ready"));
        QCOMPARE(window.profileCheckBadge(QStringLiteral("Gamma")), QStringLiteral("ready"));
        QCOMPARE(window.profileCheckBadge(QStringLiteral("Delta")), QStringLiteral("ready"));

        auto findItem = [&](const QString& name) -> QListWidgetItem* {
            for (int i = 0; i < list->count(); ++i) {
                if (list->item(i)->data(Qt::UserRole).toString() == name) return list->item(i);
            }
            return nullptr;
        };

        QVERIFY(findItem(QStringLiteral("Alpha")) != nullptr);
        QCOMPARE(findItem(QStringLiteral("Alpha"))->text(), QStringLiteral("Alpha — ready"));
        QVERIFY(findItem(QStringLiteral("Beta")) != nullptr);
        QCOMPARE(findItem(QStringLiteral("Beta"))->text(), QStringLiteral("Beta — ready"));
        QVERIFY(findItem(QStringLiteral("Gamma")) != nullptr);
        QCOMPARE(findItem(QStringLiteral("Gamma"))->text(), QStringLiteral("Gamma — ready"));
        QVERIFY(findItem(QStringLiteral("Delta")) != nullptr);
        QCOMPARE(findItem(QStringLiteral("Delta"))->text(), QStringLiteral("Delta — ready"));

        // 1. Edit Alpha (same name)
        Profile editedAlpha = p1;
        editedAlpha.notes = QStringLiteral("Edited notes");
        QVERIFY(window.updateProfile(QStringLiteral("Alpha"), editedAlpha));
        QVERIFY(window.profileCheckBadge(QStringLiteral("Alpha")).isEmpty());
        QCOMPARE(findItem(QStringLiteral("Alpha"))->text(), QStringLiteral("Alpha"));

        // 2. Rename Beta to Beta Renamed
        Profile renamedBeta = p2;
        renamedBeta.name = QStringLiteral("Beta Renamed");
        QVERIFY(window.updateProfile(QStringLiteral("Beta"), renamedBeta));
        QVERIFY(window.profileCheckBadge(QStringLiteral("Beta")).isEmpty());
        QVERIFY(window.profileCheckBadge(QStringLiteral("Beta Renamed")).isEmpty());
        QVERIFY(findItem(QStringLiteral("Beta")) == nullptr);
        QVERIFY(findItem(QStringLiteral("Beta Renamed")) != nullptr);
        QCOMPARE(findItem(QStringLiteral("Beta Renamed"))->text(), QStringLiteral("Beta Renamed"));

        // 3. Delete Gamma
        window.selectProfile(QStringLiteral("Gamma"));
        QVERIFY(window.removeCurrentProfile());
        QVERIFY(window.profileCheckBadge(QStringLiteral("Gamma")).isEmpty());
        QVERIFY(findItem(QStringLiteral("Gamma")) == nullptr);

        // 4. Untouched Delta keeps its badge
        QCOMPARE(window.profileCheckBadge(QStringLiteral("Delta")), QStringLiteral("ready"));
        QVERIFY(findItem(QStringLiteral("Delta")) != nullptr);
        QCOMPARE(findItem(QStringLiteral("Delta"))->text(), QStringLiteral("Delta — ready"));

        // 5. Replacing an existing computer with addProfile clears its badge too
        Profile replacedDelta = p4;
        replacedDelta.notes = QStringLiteral("Replaced notes");
        // Re-set badge for Delta to test replacement clear
        window.startCheckAll();
        QTRY_VERIFY_WITH_TIMEOUT(window.profileCheckBadge(QStringLiteral("Delta")) == QStringLiteral("ready"), 2000);
        QVERIFY(window.addProfile(replacedDelta));
        QVERIFY(window.profileCheckBadge(QStringLiteral("Delta")).isEmpty());
        QCOMPARE(findItem(QStringLiteral("Delta"))->text(), QStringLiteral("Delta"));

        // 6. Replacing an existing computer via importMoonlightHosts(..., true) clears its badge too
        window.startCheckAll();
        QTRY_VERIFY_WITH_TIMEOUT(window.profileCheckBadge(QStringLiteral("Delta")) == QStringLiteral("ready"), 2000);
        MoonlightHost mh;
        mh.name = QStringLiteral("Delta");
        mh.localAddress = QStringLiteral("127.0.0.1");
        QCOMPARE(window.importMoonlightHosts({mh}, true), 1);
        QVERIFY(window.profileCheckBadge(QStringLiteral("Delta")).isEmpty());
        QCOMPARE(findItem(QStringLiteral("Delta"))->text(), QStringLiteral("Delta"));
    }

    // ---- 1.4 F1: Connect on Launch ----

    void connectOnLaunchCountsDownThenRuns() {
        const auto unmark = clearLaunchMarkAfterwards();
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("A"), true, true), sampleProfile(QStringLiteral("B"), true, true)}, nullptr));
        auto script = std::make_shared<Script>();
        MainWindow window(store, fakeFactories(script));
        const auto finished = countRuns(window);
        QVERIFY(window.setConnectOnLaunch(QStringLiteral("b")));  // names compare without case; the saved name is kept
        QCOMPARE(window.connectOnLaunchName(), QStringLiteral("B"));
        QVERIFY(!window.setConnectOnLaunch(QStringLiteral("Nope")));
        QCOMPARE(window.connectOnLaunchName(), QStringLiteral("B"));
        QVERIFY(!window.isCountingDown());  // building a window or marking never starts it
        QCOMPARE(window.currentProfile()->name, QStringLiteral("A"));

        window.setLaunchCountdownMs(200);
        window.beginConnectOnLaunch();
        QVERIFY(window.isCountingDown());
        QVERIFY(!window.isRunning());
        QCOMPARE(window.currentProfile()->name, QStringLiteral("B"));
        QCOMPARE(window.launchCountdownText(), QStringLiteral("Connecting to B in 1 s…"));
        auto* cancel = window.findChild<QPushButton*>(QStringLiteral("cancelButton"));
        QVERIFY(cancel != nullptr);
        QVERIFY(!cancel->isHidden());
        QVERIFY(cancel->isEnabled());
        QTest::qWait(50);
        QVERIFY(window.isCountingDown());
        QCOMPARE(script->probesCreated, 0);  // nothing is checked or sent during the countdown
        QCOMPARE(script->wakersCreated, 0);

        QTRY_COMPARE_WITH_TIMEOUT(*finished, 1, 3000);
        QVERIFY(!window.isCountingDown());
        QVERIFY(window.launchCountdownText().isEmpty());
        QCOMPARE(script->probesCreated, 1);
        QCOMPARE(window.currentProfile()->name, QStringLiteral("B"));
        const QStringList lines = window.timelineTexts();
        QVERIFY2(lines.size() >= 2 && lines[0].endsWith(QStringLiteral("Connect on launch: B in 1 second (Cancel to stay in WakeDeck)")) &&
                     lines[1].contains(QStringLiteral("Checking")),
                 qPrintable(lines.join(QLatin1Char('\n'))));
        QTest::qWait(100);
        QCOMPARE(*finished, 1);
    }

    void connectOnLaunchSaysWhatItWillDo() {
        const auto unmark = clearLaunchMarkAfterwards();
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("Living Room PC"), true, true)}, nullptr));
        auto script = std::make_shared<Script>();
        MainWindow window(store, fakeFactories(script));
        QVERIFY(window.setConnectOnLaunch(QStringLiteral("Living Room PC")));
        QVERIFY(window.launchCountdownText().isEmpty());
        window.beginConnectOnLaunch();  // the real length, 3 seconds
        QVERIFY(window.isCountingDown());
        QCOMPARE(window.launchCountdownText(), QStringLiteral("Connecting to Living Room PC in 3 s…"));
        QVERIFY2(window.timelineTexts().constLast().endsWith(
                     QStringLiteral("  Connect on launch: Living Room PC in 3 seconds (Cancel to stay in WakeDeck)")),
                 qPrintable(window.timelineTexts().join(QLatin1Char('\n'))));
        window.cancelLaunchCountdown();
        QVERIFY(!window.isCountingDown());
        QVERIFY(window.launchCountdownText().isEmpty());
        QVERIFY2(window.timelineTexts().constLast().endsWith(QStringLiteral("  Connect on launch cancelled")),
                 qPrintable(window.timelineTexts().join(QLatin1Char('\n'))));
        QCOMPARE(script->probesCreated, 0);
        window.cancelLaunchCountdown();  // nothing to cancel: no second line
        QCOMPARE(window.timelineTexts().filter(QStringLiteral("Connect on launch cancelled")).size(), 1);
        window.beginConnectOnLaunch();  // once per window
        QVERIFY(!window.isCountingDown());
        QCOMPARE(window.connectOnLaunchName(), QStringLiteral("Living Room PC"));  // cancelling keeps the mark
    }

    void connectOnLaunchEndsWithoutARun_data() {
        QTest::addColumn<QString>("ending");
        QTest::addColumn<int>("runs");  // Wake & Connect runs the ending itself starts
        const char* const noRun[] = {"cancel button", "run menu cancel", "escape", "cancelRun", "another computer",
                                     "check now", "wake only", "open client", "check all", "check link",
                                     "new computer", "edit computer", "duplicate computer", "delete computer",
                                     "import profile", "import from moonlight", "load example", "move up",
                                     "how waking works", "about", "close window", "quit"};
        for (const char* ending : noRun) QTest::newRow(ending) << QString::fromLatin1(ending) << 0;
        QTest::newRow("wake and connect") << QStringLiteral("wake and connect") << 1;
        QTest::newRow("dock menu") << QStringLiteral("dock menu") << 1;
    }

    void connectOnLaunchEndsWithoutARun() {
        QFETCH(QString, ending);
        QFETCH(int, runs);
        const auto unmark = clearLaunchMarkAfterwards();
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("A"), true, true), sampleProfile(QStringLiteral("B"), true, true)}, nullptr));
        auto script = std::make_shared<Script>();
        MainWindow window(store, fakeFactories(script));
        window.setQuitHook([] {});
        auto fakeDock = std::make_unique<FakeDockMenu>();
        FakeDockMenu* dock = fakeDock.get();
        window.setDockMenu(std::move(fakeDock));
        window.setMoonlightReader([] {
            MoonlightReadResult result;
            result.ok = true;
            MoonlightHost host;
            host.name = QStringLiteral("Office PC");
            host.localAddress = QStringLiteral("192.0.2.20");
            result.hosts.push_back(host);
            return result;
        });
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        const auto finished = countRuns(window);
        QVERIFY(window.setConnectOnLaunch(QStringLiteral("B")));
        window.selectProfile(QStringLiteral("B"));
        QVERIFY(window.copyLink(app::UrlAction::Check));  // unrelated history on the original computer
        window.setLaunchCountdownMs(150);
        window.beginConnectOnLaunch();
        QVERIFY(window.isCountingDown());
        QCOMPARE(window.currentProfile()->name, QStringLiteral("B"));
        ModalCloser closer;

        auto trigger = [&window](const QString& text) {
            QAction* action = actionWithText(window, text);
            if (action) action->trigger();
            return action != nullptr;
        };
        if (ending == QLatin1String("cancel button")) {
            QTest::mouseClick(window.findChild<QPushButton*>(QStringLiteral("cancelButton")), Qt::LeftButton);
        } else if (ending == QLatin1String("run menu cancel")) {
            QVERIFY(window.findChild<QAction*>(QStringLiteral("cancelRunAction")) != nullptr);
            window.findChild<QAction*>(QStringLiteral("cancelRunAction"))->trigger();
        } else if (ending == QLatin1String("escape")) {
            QTest::keyClick(&window, Qt::Key_Escape);
        } else if (ending == QLatin1String("cancelRun")) {
            window.cancelRun();
        } else if (ending == QLatin1String("another computer")) {
            window.selectProfile(QStringLiteral("A"));
        } else if (ending == QLatin1String("wake and connect")) {
            window.startWakeAndConnect();
        } else if (ending == QLatin1String("check now")) {
            window.startCheckOnly();
        } else if (ending == QLatin1String("wake only")) {
            window.startWakeOnly();
        } else if (ending == QLatin1String("open client")) {
            window.startOpenClient();
        } else if (ending == QLatin1String("check all")) {
            QVERIFY(window.findChild<QAction*>(QStringLiteral("checkAllAction")) != nullptr);
            window.findChild<QAction*>(QStringLiteral("checkAllAction"))->trigger();
        } else if (ending == QLatin1String("check link")) {
            QVERIFY(window.openUrl(QUrl(QStringLiteral("wakedeck://check/A"))));
        } else if (ending == QLatin1String("dock menu")) {
            emit dock->connectRequested(QStringLiteral("A"));
        } else if (ending == QLatin1String("new computer")) {
            QVERIFY(trigger(QStringLiteral("&New Computer…")));
        } else if (ending == QLatin1String("edit computer")) {
            QVERIFY(trigger(QStringLiteral("&Edit Computer…")));
        } else if (ending == QLatin1String("duplicate computer")) {
            QVERIFY(trigger(QStringLiteral("&Duplicate Computer…")));
        } else if (ending == QLatin1String("delete computer")) {
            QVERIFY(trigger(QStringLiteral("&Delete Computer")));
        } else if (ending == QLatin1String("import profile")) {
            QVERIFY(trigger(QStringLiteral("&Import Profile…")));
        } else if (ending == QLatin1String("import from moonlight")) {
            QVERIFY(trigger(QStringLiteral("Import from &Moonlight…")));
        } else if (ending == QLatin1String("load example")) {
            QVERIFY(trigger(QStringLiteral("Load E&xample")));
        } else if (ending == QLatin1String("move up")) {
            window.selectProfile(QStringLiteral("B"));
            QVERIFY(trigger(QStringLiteral("Move &Up")));
        } else if (ending == QLatin1String("how waking works")) {
            QVERIFY(trigger(QStringLiteral("How Waking &Works")));
        } else if (ending == QLatin1String("about")) {
            QVERIFY(trigger(QStringLiteral("&About WakeDeck")));
        } else if (ending == QLatin1String("close window")) {
            window.close();
        } else if (ending == QLatin1String("quit")) {
            window.quitApplication();
        } else {
            QFAIL(qPrintable(ending));
        }
        QVERIFY2(!window.isCountingDown(), qPrintable(ending));
        QVERIFY(window.launchCountdownText().isEmpty());
        if (runs > 0) QTRY_COMPARE_WITH_TIMEOUT(*finished, runs, 3000);
        QTest::qWait(400);  // well past the end of the countdown
        QCOMPARE(*finished, runs);
        QTRY_VERIFY_WITH_TIMEOUT(!window.isRunning(), 3000);
        const QString cancelled = QStringLiteral("Connect on launch cancelled");
        const QStringList resetsDisplay = {QStringLiteral("another computer"), QStringLiteral("wake and connect"),
                                           QStringLiteral("check now"), QStringLiteral("wake only"), QStringLiteral("open client"),
                                           QStringLiteral("check all"), QStringLiteral("check link"), QStringLiteral("dock menu")};
        if (resetsDisplay.contains(ending)) {
            QCOMPARE(window.timelineTexts().filter(cancelled).size(), 1);
            QVERIFY(window.timelineTexts().filter(QStringLiteral("Cancel to stay in WakeDeck")).isEmpty());
            QVERIFY(window.timelineTexts().filter(QStringLiteral("Copied link")).isEmpty());
            window.startCheckOnly();  // a later action starts with its own timeline
            QTRY_VERIFY_WITH_TIMEOUT(!window.isRunning(), 3000);
            QVERIFY(window.timelineTexts().filter(cancelled).isEmpty());
        }
        // A message box that is not modal on macOS (About) is closed by hand.
        const auto topLevels = QApplication::topLevelWidgets();
        for (QWidget* widget : topLevels) {
            if (widget != &window && widget->isVisible()) widget->close();
        }
    }

    void aRefusedLinkCancelsTheCountdown() {
        const auto unmark = clearLaunchMarkAfterwards();
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), true, true)}, nullptr));
        auto script = std::make_shared<Script>();
        MainWindow window(store, fakeFactories(script));
        const auto finished = countRuns(window);
        QVERIFY(window.setConnectOnLaunch(QStringLiteral("PC")));
        window.setLaunchCountdownMs(70);
        window.beginConnectOnLaunch();
        QVERIFY(window.isCountingDown());

        QString error;
        QVERIFY(!window.openUrl(QUrl(QStringLiteral("wakedeck://check/Unknown")), &error));
        QCOMPARE(error, QStringLiteral("Computer \"Unknown\" was not found."));
        QVERIFY(!window.isCountingDown());
        QCOMPARE(window.timelineTexts().filter(QStringLiteral("Connect on launch cancelled")).size(), 1);
        QTest::qWait(150);
        QCOMPARE(*finished, 0);
        QCOMPARE(script->probesCreated, 0);
        QCOMPARE(script->wakersCreated, 0);
    }

    void holdingOptionSkipsConnectOnLaunch() {
        const auto unmark = clearLaunchMarkAfterwards();
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), true, true)}, nullptr));
        auto script = std::make_shared<Script>();
        MainWindow window(store, fakeFactories(script));
        const auto finished = countRuns(window);
        QVERIFY(window.setConnectOnLaunch(QStringLiteral("PC")));
        int asked = 0;
        window.setLaunchSkipPredicate([&asked] {
            ++asked;
            return true;
        });
        window.setLaunchCountdownMs(50);
        window.beginConnectOnLaunch();
        QCOMPARE(asked, 1);
        QVERIFY(!window.isCountingDown());
        QVERIFY2(window.timelineTexts().constLast().endsWith(QStringLiteral("  Connect on launch skipped (Option key held)")),
                 qPrintable(window.timelineTexts().join(QLatin1Char('\n'))));
        QTest::qWait(200);
        QCOMPARE(*finished, 0);
        QCOMPARE(script->probesCreated, 0);
        QCOMPARE(window.connectOnLaunchName(), QStringLiteral("PC"));  // skipping once keeps the mark
    }

    void aLinkAtLaunchRunsOnlyItsOwnAction() {
        const auto unmark = clearLaunchMarkAfterwards();
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("A"), true, true), sampleProfile(QStringLiteral("B"), true, true)}, nullptr));
        {
            // A link that arrives during the countdown.
            auto script = std::make_shared<Script>();
            MainWindow window(store, fakeFactories(script));
            const auto finished = countRuns(window);
            QVERIFY(window.setConnectOnLaunch(QStringLiteral("B")));
            window.setLaunchCountdownMs(150);
            window.beginConnectOnLaunch();
            QVERIFY(window.isCountingDown());
            std::optional<bool> ready;
            QObject::connect(&window, &MainWindow::checkFinished, [&ready](bool r) { ready = r; });
            QVERIFY(window.openUrl(QUrl(QStringLiteral("wakedeck://check/A"))));
            QVERIFY(!window.isCountingDown());
            QCOMPARE(window.currentProfile()->name, QStringLiteral("A"));
            QVERIFY(QTest::qWaitFor([&ready] { return ready.has_value(); }, 3000));
            QTest::qWait(300);
            QCOMPARE(*finished, 0);
            QCOMPARE(script->probesCreated, 1);
        }
        {
            // A link handled before the window is asked to begin: no countdown at all.
            auto script = std::make_shared<Script>();
            MainWindow window(store, fakeFactories(script));
            const auto finished = countRuns(window);
            QVERIFY(window.setConnectOnLaunch(QStringLiteral("B")));
            window.setLaunchCountdownMs(50);
            QVERIFY(window.openUrl(QUrl(QStringLiteral("wakedeck://connect/A"))));
            window.beginConnectOnLaunch();
            QVERIFY(!window.isCountingDown());
            QTRY_COMPARE_WITH_TIMEOUT(*finished, 1, 3000);
            QTest::qWait(300);
            QCOMPARE(*finished, 1);
            QCOMPARE(script->probesCreated, 1);
            QCOMPARE(window.currentProfile()->name, QStringLiteral("A"));
        }
        {
            // A link that names no saved computer still replaces the countdown.
            auto script = std::make_shared<Script>();
            MainWindow window(store, fakeFactories(script));
            const auto finished = countRuns(window);
            QVERIFY(window.setConnectOnLaunch(QStringLiteral("B")));
            window.setLaunchCountdownMs(50);
            QVERIFY(!window.openUrl(QUrl(QStringLiteral("wakedeck://connect/Nope"))));
            window.beginConnectOnLaunch();
            QVERIFY(!window.isCountingDown());
            QTest::qWait(200);
            QCOMPARE(*finished, 0);
            QCOMPARE(script->probesCreated, 0);
        }
    }

    void connectOnLaunchForAComputerThatNoLongerExists() {
        const auto unmark = clearLaunchMarkAfterwards();
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("A"), true, true)}, nullptr));
        QSettings().setValue(QLatin1String(MainWindow::kConnectOnLaunchKey), QStringLiteral("Gone PC"));
        auto script = std::make_shared<Script>();
        MainWindow window(store, fakeFactories(script));
        const auto finished = countRuns(window);
        QCOMPARE(window.connectOnLaunchName(), QStringLiteral("Gone PC"));
        window.setLaunchCountdownMs(50);
        window.beginConnectOnLaunch();
        QVERIFY(!window.isCountingDown());
        QVERIFY2(window.timelineTexts().constLast().endsWith(
                     QStringLiteral("  Connect on launch: \"Gone PC\" no longer exists; the mark was removed")),
                 qPrintable(window.timelineTexts().join(QLatin1Char('\n'))));
        QVERIFY(!QSettings().contains(QLatin1String(MainWindow::kConnectOnLaunchKey)));
        QVERIFY(window.connectOnLaunchName().isEmpty());
        QTest::qWait(200);
        QCOMPARE(*finished, 0);
        QCOMPARE(script->probesCreated, 0);
    }

    void connectOnLaunchWaitsForAStoreMessage() {
        const auto unmark = clearLaunchMarkAfterwards();
        const QString skipped = QStringLiteral("  Connect on launch skipped: WakeDeck has a message about your saved computers");
        auto expectSkipped = [&skipped](const QString& path) {
            QSettings().setValue(QLatin1String(MainWindow::kConnectOnLaunchKey), QStringLiteral("PC"));
            auto script = std::make_shared<Script>();
            MainWindow window(ProfileStore(path), fakeFactories(script));
            const auto finished = countRuns(window);
            window.setLaunchCountdownMs(50);
            window.beginConnectOnLaunch();
            if (window.isCountingDown()) return QStringLiteral("counting down");
            if (!window.timelineTexts().constLast().endsWith(skipped)) return window.timelineTexts().join(QLatin1Char('\n'));
            QTest::qWait(150);
            if (*finished != 0 || script->probesCreated != 0) return QStringLiteral("something ran");
            if (window.connectOnLaunchName() != QLatin1String("PC")) return QStringLiteral("the mark was changed");
            return QString();
        };
        QTemporaryDir dir;
        // One unreadable entry skipped, the marked computer itself read fine.
        const QString partly = dir.filePath(QStringLiteral("partly.json"));
        {
            QJsonArray entries;
            entries.append(toJson(sampleProfile(QStringLiteral("PC"), true, true)));
            entries.append(QJsonObject{{QStringLiteral("name"), QStringLiteral("Broken")}});
            QJsonObject root;
            root.insert(QStringLiteral("schemaVersion"), Profile::kSchemaVersion);
            root.insert(QStringLiteral("profiles"), entries);
            QFile file(partly);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write(QJsonDocument(root).toJson());
        }
        QString problem = expectSkipped(partly);
        QVERIFY2(problem.isEmpty(), qPrintable(problem));
        // A damaged file, moved aside.
        const QString damaged = dir.filePath(QStringLiteral("damaged.json"));
        {
            QFile file(damaged);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("this is not json");
        }
        problem = expectSkipped(damaged);
        QVERIFY2(problem.isEmpty(), qPrintable(problem));
        // A file written by a newer WakeDeck, refused and left alone.
        const QString newer = dir.filePath(QStringLiteral("newer.json"));
        {
            QFile file(newer);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("{\"schemaVersion\": 99, \"profiles\": []}");
        }
        problem = expectSkipped(newer);
        QVERIFY2(problem.isEmpty(), qPrintable(problem));
    }

    void theLaunchMarkFollowsTheComputer() {
        const auto unmark = clearLaunchMarkAfterwards();
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("A"), true, true), sampleProfile(QStringLiteral("B"), true, true),
                            sampleProfile(QStringLiteral("C"), true, true)},
                           nullptr));
        MainWindow window(store, fakeFactories(std::make_shared<Script>()));
        QVERIFY(window.setConnectOnLaunch(QStringLiteral("A")));

        Profile renamed = sampleProfile(QStringLiteral("A2"), true, true);
        QVERIFY(window.updateProfile(QStringLiteral("A"), renamed));
        QCOMPARE(window.connectOnLaunchName(), QStringLiteral("A2"));  // a rename moves the mark

        renamed.name = QStringLiteral("a2");
        QVERIFY(window.updateProfile(QStringLiteral("A2"), renamed));
        QCOMPARE(window.connectOnLaunchName(), QStringLiteral("a2"));  // so does a change of case only

        QVERIFY(window.duplicateProfile(QStringLiteral("a2")));
        QVERIFY(findProfile(window.profiles(), QStringLiteral("a2 Copy")) != nullptr);
        QCOMPARE(window.connectOnLaunchName(), QStringLiteral("a2"));  // the copy is not marked

        Profile replacement = sampleProfile(QStringLiteral("A2"), false, false);
        QVERIFY(window.addProfile(replacement));  // a computer of the same name replaces it
        QCOMPARE(window.connectOnLaunchName(), QStringLiteral("A2"));

        Profile lowerAgain = replacement;
        lowerAgain.name = QStringLiteral("a2");
        QVERIFY(window.updateProfile(QStringLiteral("A2"), lowerAgain));
        QCOMPARE(window.connectOnLaunchName(), QStringLiteral("a2"));

        MoonlightHost host;
        host.name = QStringLiteral("A2");
        host.localAddress = QStringLiteral("192.0.2.30");
        QCOMPARE(window.importMoonlightHosts({host}, true), 1);  // replaced by an import
        QCOMPARE(window.connectOnLaunchName(), QStringLiteral("A2"));

        QVERIFY(window.addProfile(sampleProfile(QStringLiteral("b"), false, false)));  // replacing an unmarked computer leaves the mark alone
        QCOMPARE(window.connectOnLaunchName(), QStringLiteral("A2"));

        Profile otherRenamed = sampleProfile(QStringLiteral("C2"), true, true);
        QVERIFY(window.updateProfile(QStringLiteral("C"), otherRenamed));  // other computers leave it alone
        QVERIFY(sameProfileName(window.connectOnLaunchName(), QStringLiteral("a2")));
        window.selectProfile(QStringLiteral("B"));
        QVERIFY(window.removeCurrentProfile());
        QVERIFY(sameProfileName(window.connectOnLaunchName(), QStringLiteral("a2")));

        window.selectProfile(QStringLiteral("a2"));
        QVERIFY(window.removeCurrentProfile());
        QVERIFY(window.connectOnLaunchName().isEmpty());  // deleting the computer clears the mark
        QVERIFY(!QSettings().contains(QLatin1String(MainWindow::kConnectOnLaunchKey)));
    }

    void theLaunchMarkIsRememberedAndBeginsOnce() {
        const auto unmark = clearLaunchMarkAfterwards();
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("A"), true, true), sampleProfile(QStringLiteral("PC"), true, true)}, nullptr));
        {
            MainWindow first(store, fakeFactories(std::make_shared<Script>()));
            QVERIFY(first.setConnectOnLaunch(QStringLiteral("PC")));
        }
        auto script = std::make_shared<Script>();
        MainWindow window(store, fakeFactories(script));
        const auto finished = countRuns(window);
        QCOMPARE(window.connectOnLaunchName(), QStringLiteral("PC"));
        window.selectProfile(QStringLiteral("PC"));
        QVERIFY(window.findChild<QAction*>(QStringLiteral("connectOnLaunchAction"))->isChecked());
        window.setLaunchCountdownMs(100);
        window.beginConnectOnLaunch();
        window.beginConnectOnLaunch();  // a second call does nothing
        QVERIFY(window.isCountingDown());
        QCOMPARE(window.timelineTexts().filter(QStringLiteral("Connect on launch:")).size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(*finished, 1, 3000);
        window.beginConnectOnLaunch();  // nor does a later one
        QVERIFY(!window.isCountingDown());
        QTest::qWait(300);
        QCOMPARE(*finished, 1);
        QCOMPARE(script->probesCreated, 1);
    }

    void anEndedCountdownNeverStartsARun() {
        const auto unmark = clearLaunchMarkAfterwards();
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("A"), true, true), sampleProfile(QStringLiteral("B"), true, true)}, nullptr));
        {
            // Ended before its last tick could be delivered.
            auto script = std::make_shared<Script>();
            MainWindow window(store, fakeFactories(script));
            const auto finished = countRuns(window);
            QVERIFY(window.setConnectOnLaunch(QStringLiteral("B")));
            window.setLaunchCountdownMs(0);
            window.beginConnectOnLaunch();
            QVERIFY(window.isCountingDown());
            window.cancelLaunchCountdown();
            QTest::qWait(200);
            QCOMPARE(*finished, 0);
            QCOMPARE(script->probesCreated, 0);
        }
        {
            // The marked computer deleted during the countdown: nothing runs, not even for another one.
            auto script = std::make_shared<Script>();
            MainWindow window(store, fakeFactories(script));
            const auto finished = countRuns(window);
            QVERIFY(window.setConnectOnLaunch(QStringLiteral("B")));
            window.setLaunchCountdownMs(50);
            window.beginConnectOnLaunch();
            QVERIFY(window.removeCurrentProfile());
            QVERIFY(!window.isCountingDown());
            QTest::qWait(200);
            QCOMPARE(*finished, 0);
            QCOMPARE(script->probesCreated, 0);
        }
        {
            // The mark moved to another computer during the countdown: the countdown ends.
            QVERIFY(store.save({sampleProfile(QStringLiteral("A"), true, true), sampleProfile(QStringLiteral("B"), true, true)}, nullptr));
            auto script = std::make_shared<Script>();
            MainWindow window(store, fakeFactories(script));
            const auto finished = countRuns(window);
            QVERIFY(window.setConnectOnLaunch(QStringLiteral("B")));
            window.setLaunchCountdownMs(50);
            window.beginConnectOnLaunch();
            QVERIFY(window.setConnectOnLaunch(QStringLiteral("A")));
            QVERIFY(!window.isCountingDown());
            QTest::qWait(200);
            QCOMPARE(*finished, 0);
        }
    }

    void connectOnLaunchMenuFollowsTheSelection() {
        const auto unmark = clearLaunchMarkAfterwards();
        QTemporaryDir dir;
        {
            MainWindow empty(ProfileStore(dir.filePath(QStringLiteral("empty.json"))), fakeFactories(std::make_shared<Script>()));
            auto* action = empty.findChild<QAction*>(QStringLiteral("connectOnLaunchAction"));
            QVERIFY(action != nullptr);
            QCOMPARE(action->text(), QStringLiteral("Connect on &Launch"));
            QVERIFY(action->isCheckable());
            QCOMPARE(action->menuRole(), QAction::NoRole);
            QVERIFY(!action->isEnabled());  // no computer selected
        }
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("A"), true, true), sampleProfile(QStringLiteral("B"), true, true)}, nullptr));
        MainWindow window(store, fakeFactories(std::make_shared<Script>()));
        auto* action = window.findChild<QAction*>(QStringLiteral("connectOnLaunchAction"));
        QVERIFY(action != nullptr);
        window.selectProfile(QStringLiteral("A"));
        QVERIFY(action->isEnabled());
        QVERIFY(!action->isChecked());
        action->trigger();  // as a click in the menu would
        QVERIFY(action->isChecked());
        QCOMPARE(window.connectOnLaunchName(), QStringLiteral("A"));
        window.selectProfile(QStringLiteral("B"));
        QVERIFY(!action->isChecked());
        action->trigger();  // moves the mark
        QVERIFY(action->isChecked());
        QCOMPARE(window.connectOnLaunchName(), QStringLiteral("B"));
        window.selectProfile(QStringLiteral("A"));
        QVERIFY(!action->isChecked());
        window.selectProfile(QStringLiteral("B"));
        QVERIFY(action->isChecked());
        action->trigger();  // unchecking clears it
        QVERIFY(!action->isChecked());
        QVERIFY(window.connectOnLaunchName().isEmpty());
    }

    void sidebarAndDetailsShowTheLaunchMark() {
        const auto unmark = clearLaunchMarkAfterwards();
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("A"), false, false), sampleProfile(QStringLiteral("B"), false, false)}, nullptr));
        auto script = std::make_shared<Script>();
        MainWindow window(store, fakeFactories(script));
        auto* list = window.findChild<QListWidget*>(QStringLiteral("profileList"));
        QVERIFY(list != nullptr);
        QVERIFY(window.setConnectOnLaunch(QStringLiteral("A")));
        QCOMPARE(list->item(0)->text(), QStringLiteral("A · on launch"));
        QCOMPARE(list->item(0)->data(Qt::UserRole).toString(), QStringLiteral("A"));
        QCOMPARE(list->item(1)->text(), QStringLiteral("B"));
        window.selectProfile(QStringLiteral("A"));
        QCOMPARE(window.onLaunchDetailsText(), QStringLiteral("On launch: WakeDeck connects to this computer"));
        window.selectProfile(QStringLiteral("B"));
        QVERIFY(window.onLaunchDetailsText().isEmpty());

        bool checked = false;
        QObject::connect(&window, &MainWindow::checkAllFinished, [&checked](int, int) { checked = true; });
        window.startCheckAll();
        QTRY_VERIFY(checked);
        QCOMPARE(list->item(0)->text(), QStringLiteral("A · on launch — ready"));
        QCOMPARE(list->item(1)->text(), QStringLiteral("B — ready"));
        window.selectProfile(QStringLiteral("a"));
        QCOMPARE(window.currentProfile()->name, QStringLiteral("A"));
        QCOMPARE(window.onLaunchDetailsText(), QStringLiteral("On launch: WakeDeck connects to this computer"));
        QVERIFY(window.setConnectOnLaunch(QString()));
        QCOMPARE(list->item(0)->text(), QStringLiteral("A — ready"));
        QVERIFY(window.onLaunchDetailsText().isEmpty());
    }

    // ---- 1.4 F2: Copy Link ----

    void copiedLinksOpenTheSameComputer() {
        using app::UrlAction;
        QCOMPARE(app::formatWakeDeckUrl(UrlAction::Connect, QStringLiteral("Living Room PC")).toString(QUrl::FullyEncoded),
                 QStringLiteral("wakedeck://connect/Living%20Room%20PC"));
        QCOMPARE(app::formatWakeDeckUrl(UrlAction::Check, QStringLiteral("Office")).toString(QUrl::FullyEncoded),
                 QStringLiteral("wakedeck://check/Office"));
        QCOMPARE(app::formatWakeDeckUrl(UrlAction::Wake, QStringLiteral("Office")).toString(QUrl::FullyEncoded),
                 QStringLiteral("wakedeck://wake/Office"));
        QCOMPARE(app::formatWakeDeckUrl(UrlAction::Open, QStringLiteral("Office")).toString(QUrl::FullyEncoded),
                 QStringLiteral("wakedeck://open/Office"));
        // A name the path form cannot carry through the parser uses ?profile=.
        QVERIFY(app::formatWakeDeckUrl(UrlAction::Connect, QStringLiteral("Lab/2")).toString(QUrl::FullyEncoded)
                    .startsWith(QStringLiteral("wakedeck://connect?profile=")));

        const QStringList names = {
            QStringLiteral("Living Room PC"), QStringLiteral("Lab/2"), QStringLiteral("/leading and trailing/"),
            QStringLiteral("What?"), QStringLiteral("PC #2"), QStringLiteral("100% PC"), QStringLiteral("%41%2F"),
            QStringLiteral("R&D"), QStringLiteral("a=b&profile=c"), QStringLiteral("C++ box"), QStringLiteral("1+1"),
            QStringLiteral("Café Éclair"), QStringLiteral("Wohnzimmer-Rechner ä ö ü ß"), QStringLiteral("  Spaced  "),
            QStringLiteral("back\\slash"), QStringLiteral("semi;colon:colon"), QStringLiteral("quote\"s and 'apostrophes'"),
            QStringLiteral("tab\tinside"), QStringLiteral("日本語のPC")};
        const UrlAction actions[] = {UrlAction::Connect, UrlAction::Check, UrlAction::Wake, UrlAction::Open};
        for (const QString& name : names) {
            for (UrlAction action : actions) {
                const QUrl url = app::formatWakeDeckUrl(action, name);
                const QString text = url.toString(QUrl::FullyEncoded);
                QVERIFY2(!text.contains(QLatin1Char(' ')), qPrintable(text));
                for (const QUrl& candidate : {url, QUrl(text)}) {  // as built, and as pasted from the clipboard
                    QString error;
                    const auto parsed = app::parseWakeDeckUrl(candidate, &error);
                    QVERIFY2(parsed.has_value(), qPrintable(name + QStringLiteral(": ") + text + QStringLiteral(": ") + error));
                    QCOMPARE(parsed->action, action);
                    QVERIFY2(parsed->profileName == name.trimmed(), qPrintable(name + QStringLiteral(" -> ") + parsed->profileName));
                }
            }
        }
    }

    void copyLinkPutsTheLinkOnTheClipboard() {
        const auto unmark = clearLaunchMarkAfterwards();
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        const QString awkward = QStringLiteral("R&D / Lab 100% #2");
        QVERIFY(store.save({sampleProfile(QStringLiteral("Living Room PC"), true, true), sampleProfile(awkward, true, true)}, nullptr));
        auto script = std::make_shared<Script>();
        MainWindow window(store, fakeFactories(script));
        QApplication::clipboard()->clear();
        window.selectProfile(QStringLiteral("Living Room PC"));
        const struct {
            const char* object;
            const char* text;
            const char* link;
        } items[] = {{"copyLinkConnectAction", "Wake && Connect", "wakedeck://connect/Living%20Room%20PC"},
                     {"copyLinkCheckAction", "Check", "wakedeck://check/Living%20Room%20PC"},
                     {"copyLinkWakeAction", "Wake Only", "wakedeck://wake/Living%20Room%20PC"},
                     {"copyLinkOpenAction", "Open Client", "wakedeck://open/Living%20Room%20PC"}};
        for (const auto& item : items) {
            QAction* action = window.findChild<QAction*>(QLatin1String(item.object));
            QVERIFY2(action != nullptr, item.object);
            QCOMPARE(action->text(), QString::fromUtf8(item.text));
            QVERIFY(action->isEnabled());
            action->trigger();
            QCOMPARE(QApplication::clipboard()->text(), QString::fromLatin1(item.link));
            QVERIFY2(window.timelineTexts().constLast().endsWith(QStringLiteral("  Copied link: %1").arg(QLatin1String(item.link))),
                     qPrintable(window.timelineTexts().join(QLatin1Char('\n'))));
        }
        QCOMPARE(window.timelineTexts().filter(QStringLiteral("Copied link:")).size(), 4);  // one line per copy

        // The awkward name: the copied link opens that very computer.
        window.selectProfile(awkward);
        QString error;
        QVERIFY2(window.copyLink(app::UrlAction::Check, &error), qPrintable(error));
        const QString copied = QApplication::clipboard()->text();
        window.selectProfile(QStringLiteral("Living Room PC"));
        std::optional<bool> ready;
        QObject::connect(&window, &MainWindow::checkFinished, [&ready](bool r) { ready = r; });
        QVERIFY2(window.openUrl(QUrl(copied), &error), qPrintable(copied + QStringLiteral(": ") + error));
        QCOMPARE(window.currentProfile()->name, awkward);
        QVERIFY(QTest::qWaitFor([&ready] { return ready.has_value(); }, 3000));
    }

    void copyLinkMenuFollowsTheComputer() {
        const auto unmark = clearLaunchMarkAfterwards();
        QTemporaryDir dir;
        const QStringList objects = {QStringLiteral("copyLinkConnectAction"), QStringLiteral("copyLinkCheckAction"),
                                     QStringLiteral("copyLinkWakeAction"), QStringLiteral("copyLinkOpenAction")};
        {
            MainWindow empty(ProfileStore(dir.filePath(QStringLiteral("empty.json"))), fakeFactories(std::make_shared<Script>()));
            auto* menu = empty.findChild<QMenu*>(QStringLiteral("copyLinkMenu"));
            QVERIFY(menu != nullptr);
            QCOMPARE(menu->title(), QStringLiteral("Copy &Link"));
            QVERIFY(!menu->isEnabled());  // no computer selected
            QVERIFY(!menu->menuAction()->isEnabled());
            QCOMPARE(menu->menuAction()->menuRole(), QAction::NoRole);
            for (const QString& object : objects) {
                QAction* action = empty.findChild<QAction*>(object);
                QVERIFY2(action != nullptr, qPrintable(object));
                QCOMPARE(action->menuRole(), QAction::NoRole);
            }
            QString error;
            QVERIFY(!empty.copyLink(app::UrlAction::Connect, &error));
            QVERIFY(!error.isEmpty());
        }
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("Full"), true, true), sampleProfile(QStringLiteral("No Wake"), false, true),
                            sampleProfile(QStringLiteral("No Client"), true, false)},
                           nullptr));
        MainWindow window(store, fakeFactories(std::make_shared<Script>()));
        auto* menu = window.findChild<QMenu*>(QStringLiteral("copyLinkMenu"));
        QVERIFY(menu != nullptr);
        auto* wake = window.findChild<QAction*>(QStringLiteral("copyLinkWakeAction"));
        auto* open = window.findChild<QAction*>(QStringLiteral("copyLinkOpenAction"));
        window.selectProfile(QStringLiteral("Full"));
        QVERIFY(menu->isEnabled());
        QVERIFY(wake->isEnabled());
        QVERIFY(open->isEnabled());
        window.selectProfile(QStringLiteral("No Wake"));
        QVERIFY(!wake->isEnabled());
        QVERIFY(open->isEnabled());
        QApplication::clipboard()->setText(QStringLiteral("unchanged"));
        QString error;
        QVERIFY(!window.copyLink(app::UrlAction::Wake, &error));
        QVERIFY2(error.contains(QStringLiteral("switched off")), qPrintable(error));
        QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("unchanged"));
        QVERIFY(window.copyLink(app::UrlAction::Open, &error));
        window.selectProfile(QStringLiteral("No Client"));
        QVERIFY(wake->isEnabled());
        QVERIFY(!open->isEnabled());
        QVERIFY(!window.copyLink(app::UrlAction::Open, &error));
        QVERIFY2(error.contains(QStringLiteral("no client")), qPrintable(error));
        QVERIFY(window.copyLink(app::UrlAction::Connect, &error));
        QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("wakedeck://connect/No%20Client"));
    }

    // ---- 1.4 F3: stream app picker ----

    void moonlightAppPickerInEditor() {
        Profile profile = sampleProfile(QStringLiteral("Living Room PC"), false, false);
        profile.check.host = QStringLiteral("192.168.1.10");
        profile.client.preset = ClientConfig::Preset::Moonlight;
        profile.client.launchMode = QStringLiteral("stream");
        profile.client.appName = QStringLiteral("Desktop");
        ProfileEditorDialog dialog(profile, false);
        int reads = 0;
        dialog.setMoonlightReader([&reads] {
            ++reads;
            return fakeMoonlight(true);
        });
        auto* button = dialog.findChild<QPushButton*>(QStringLiteral("chooseMoonlightAppButton"));
        QVERIFY(button != nullptr);
        QCOMPARE(button->text(), QStringLiteral("Choose from Moonlight…"));
        auto* appEdit = dialog.findChild<QLineEdit*>(QStringLiteral("appEdit"));
        auto* clientCombo = dialog.findChild<QComboBox*>(QStringLiteral("clientCombo"));
        auto* launchCombo = dialog.findChild<QComboBox*>(QStringLiteral("launchCombo"));
        auto* label = dialog.findChild<QLabel*>(QStringLiteral("clientTestLabel"));
        QVERIFY(appEdit && clientCombo && launchCombo && label);

        // Enabled exactly when the app field is: Moonlight with "Start streaming an app".
        QVERIFY(button->isEnabled());
        QVERIFY(appEdit->isEnabled());
        launchCombo->setCurrentIndex(0);  // Open Moonlight
        QVERIFY(!appEdit->isEnabled());
        QVERIFY(!button->isEnabled());
        launchCombo->setCurrentIndex(1);
        clientCombo->setCurrentIndex(0);  // nothing
        QVERIFY(!button->isEnabled());
        clientCombo->setCurrentIndex(2);  // another application
        QVERIFY(!button->isEnabled());
        clientCombo->setCurrentIndex(1);
        QVERIFY(button->isEnabled());
        QCOMPARE(reads, 0);  // nothing is read until the button is used

        // Moonlight knows this PC by its address: only its apps, without the PC's name.
        QCOMPARE(pickMoonlightApp(button, 1), (QStringList{QStringLiteral("Desktop"), QStringLiteral("Steam Big Picture")}));
        QCOMPARE(reads, 1);
        QCOMPARE(appEdit->text(), QStringLiteral("Steam Big Picture"));
        QString error;
        const auto collected = dialog.collect(&error);
        QVERIFY2(collected.has_value(), qPrintable(error));
        QCOMPARE(collected->client.appName, QStringLiteral("Steam Big Picture"));

        // Cancelling the list leaves the field as it was.
        QCOMPARE(pickMoonlightApp(button, -1).size(), 2);
        QCOMPARE(appEdit->text(), QStringLiteral("Steam Big Picture"));

        // No PC matches: every app, with its PC's name beside it.
        dialog.findChild<QLineEdit*>(QStringLiteral("hostEdit"))->setText(QStringLiteral("192.0.2.99"));
        dialog.findChild<QLineEdit*>(QStringLiteral("nameEdit"))->setText(QStringLiteral("Other"));
        QCOMPARE(pickMoonlightApp(button, 3),
                 (QStringList{QStringLiteral("Desktop — LIVING-ROOM-PC"), QStringLiteral("Steam Big Picture — LIVING-ROOM-PC"),
                              QStringLiteral("Desktop — OFFICE-PC"), QStringLiteral("Remote Work — OFFICE-PC")}));
        QCOMPARE(appEdit->text(), QStringLiteral("Remote Work"));
        dialog.applyMoonlightApp(QStringLiteral("Desktop"));
        QCOMPARE(appEdit->text(), QStringLiteral("Desktop"));

        // Read fine, but Moonlight has no saved apps: one sentence, the field stays as typed.
        dialog.setMoonlightReader([] { return fakeMoonlight(false); });
        QVERIFY(pickMoonlightApp(button, 0).isEmpty());
        QCOMPARE(label->text(), QStringLiteral("Moonlight has no saved apps yet. Open Moonlight and connect to the computer once, "
                                               "or type the app's name."));
        QCOMPARE(appEdit->text(), QStringLiteral("Desktop"));
        dialog.setMoonlightReader([] { return fakeMoonlight(true); });
        QCOMPARE(pickMoonlightApp(button, 1).size(), 4);
        QCOMPARE(appEdit->text(), QStringLiteral("Steam Big Picture"));
        QVERIFY(label->text().isEmpty());
        appEdit->setText(QStringLiteral("Desktop"));

        // The reader failed: its own words.
        dialog.setMoonlightReader([] {
            MoonlightReadResult failed;
            failed.error = QStringLiteral("Moonlight preferences file \"/nonexistent/wakedeck-test-moonlight.plist\" does not exist");
            return failed;
        });
        QVERIFY(pickMoonlightApp(button, 0).isEmpty());
        QCOMPARE(label->text(), QStringLiteral("Moonlight preferences file \"/nonexistent/wakedeck-test-moonlight.plist\" does not exist"));
        QCOMPARE(appEdit->text(), QStringLiteral("Desktop"));
        QVERIFY(button->isEnabled());
        dialog.setMoonlightReader([] { return fakeMoonlight(true); });
        QCOMPARE(pickMoonlightApp(button, 3).size(), 4);
        QCOMPARE(appEdit->text(), QStringLiteral("Remote Work"));
        QVERIFY(label->text().isEmpty());
    }

    void moonlightAppPickerFromTheWindowIsSaved() {
        const auto unmark = clearLaunchMarkAfterwards();
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        Profile profile = sampleProfile(QStringLiteral("Living Room PC"), false, false);
        profile.check.host = QStringLiteral("192.168.1.10");
        profile.client.preset = ClientConfig::Preset::Moonlight;
        profile.client.launchMode = QStringLiteral("stream");
        profile.client.appName = QStringLiteral("Desktop");
        QVERIFY(store.save({profile}, nullptr));
        MainWindow window(store, fakeFactories(std::make_shared<Script>()));
        int reads = 0;
        window.setMoonlightReader([&reads] {
            ++reads;
            return fakeMoonlight(true);
        });
        bool clicked = false;
        bool accepted = false;
        QTimer driver;
        driver.setInterval(10);
        QObject::connect(&driver, &QTimer::timeout, [&] {
            auto* modal = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (!modal) return;
            if (modal->objectName() == QLatin1String("moonlightAppPicker")) {
                modal->findChild<QListWidget*>(QStringLiteral("moonlightAppList"))->setCurrentRow(1);
                modal->accept();
            } else if (auto* editor = qobject_cast<ProfileEditorDialog*>(modal)) {
                auto* choose = editor->findChild<QPushButton*>(QStringLiteral("chooseMoonlightAppButton"));
                if (!choose) {
                    editor->reject();  // no picker: the assertions below fail instead of hanging
                } else if (!clicked) {
                    clicked = true;
                    QTimer::singleShot(0, choose, &QPushButton::click);
                } else if (!accepted && editor->findChild<QLineEdit*>(QStringLiteral("appEdit"))->text() == QLatin1String("Steam Big Picture")) {
                    accepted = true;
                    QPushButton* ok = editor->findChild<QDialogButtonBox*>(QStringLiteral("buttons"))->button(QDialogButtonBox::Ok);
                    QTimer::singleShot(0, ok, &QPushButton::click);
                }
            }
        });
        driver.start();
        QAction* edit = actionWithText(window, QStringLiteral("&Edit Computer…"));
        QVERIFY(edit != nullptr);
        edit->trigger();  // returns when the editor has closed
        driver.stop();
        QVERIFY(clicked);
        QVERIFY(accepted);
        QCOMPARE(reads, 1);  // the window's reader, handed to the editor
        QCOMPARE(window.profiles().front().client.appName, QStringLiteral("Steam Big Picture"));
        QCOMPARE(store.load().profiles.front().client.appName, QStringLiteral("Steam Big Picture"));
    }

    // ---- 1.4 F4: keeping the Mac awake during a run ----

    void onlyAWakeAndConnectRunKeepsTheMacAwake() {
        const auto unmark = clearLaunchMarkAfterwards();
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), true, true), sampleProfile(QStringLiteral("Other"), true, true)}, nullptr));
        auto script = std::make_shared<Script>();
        script->statuses = {ProbeStatus::Refused};
        MainWindow window(store, fakeFactories(script));
        window.setQuitHook([] {});
        window.selectProfile(QStringLiteral("PC"));

        // The single steps and Check All hold nothing.
        std::optional<bool> ready;
        QObject::connect(&window, &MainWindow::checkFinished, [&ready](bool r) { ready = r; });
        window.startCheckOnly();
        QVERIFY(QTest::qWaitFor([&ready] { return ready.has_value(); }, 3000));
        int steps = 0;
        QObject::connect(&window, &MainWindow::stepFinished, [&steps] { ++steps; });
        window.startWakeOnly();
        QTRY_COMPARE_WITH_TIMEOUT(steps, 1, 3000);
        window.startOpenClient();
        QTRY_COMPARE_WITH_TIMEOUT(steps, 2, 3000);
        bool all = false;
        QObject::connect(&window, &MainWindow::checkAllFinished, [&all](int, int) { all = true; });
        window.startCheckAll();
        QTRY_VERIFY_WITH_TIMEOUT(all, 3000);
        QCOMPARE(script->awakeTaken, 0);

        // A Connect on Launch countdown holds nothing; the run it starts does.
        QVERIFY(window.setConnectOnLaunch(QStringLiteral("PC")));
        script->statuses = {ProbeStatus::Ready};
        window.setLaunchCountdownMs(150);
        window.beginConnectOnLaunch();
        QVERIFY(window.isCountingDown());
        QTest::qWait(50);
        QCOMPARE(script->awakeTaken, 0);
        const auto finished = countRuns(window);
        QTRY_COMPARE_WITH_TIMEOUT(*finished, 1, 3000);
        QCOMPARE(script->awakeTaken, 1);
        QCOMPARE(script->awakeHeld, 0);

        // Quitting mid-run lets go of the hold.
        script->statuses = {ProbeStatus::TimedOut};
        window.startWakeAndConnect();
        QVERIFY(window.isRunning());
        QCOMPARE(script->awakeHeld, 1);
        window.quitApplication();
        QCOMPARE(script->awakeHeld, 0);
        QCOMPARE(script->awakeTaken, 2);
    }

    void closingTheWindowMidRunLetsGoOfTheHold() {
        QTemporaryDir dir;
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        QVERIFY(store.save({sampleProfile(QStringLiteral("PC"), true, true)}, nullptr));
        auto script = std::make_shared<Script>();
        script->statuses = {ProbeStatus::TimedOut};
        MainWindow window(store, fakeFactories(script));
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QSignalSpy finished(&window, &MainWindow::runFinished);
        window.startWakeAndConnect();
        QVERIFY(window.isRunning());
        QCOMPARE(script->awakeHeld, 1);

        QVERIFY(window.close());
        QVERIFY(!window.isVisible());
        QCOMPARE(script->awakeHeld, 0);  // close must release the hold while the window is still alive
        QVERIFY(!window.isRunning());
        QCOMPARE(finished.size(), 1);
        QCOMPARE(finished.constFirst().constFirst().value<Outcome>(), Outcome::Cancelled);
        const int probes = script->probesCreated;
        QTest::qWait(100);
        QCOMPARE(script->probesCreated, probes);
        QCOMPARE(finished.size(), 1);
        QCOMPARE(script->awakeTaken, 1);
    }

    void theAppHoldsTheMacAwakeByDefault() {
        // The window's default factories ask for the system's hold (not taken here: no run starts).
        Profile profile = sampleProfile(QStringLiteral("PC"), true, true);
        QVERIFY(static_cast<bool>(MainWindow::defaultFactories()(profile).keepAwake));
    }

    // ---- 1.4.1 B1: Synchronized menus, buttons, and refused-store guards ----

    void menuActionsAndButtonsFollowSelectionCapabilitiesAndRuns() {
        const auto unmark = clearLaunchMarkAfterwards();
        QTemporaryDir dir;

        // 1. Empty store: verify all named actions, menu roles, buttons, and empty-store states.
        {
            MainWindow empty(ProfileStore(dir.filePath(QStringLiteral("empty.json"))), fakeFactories(std::make_shared<Script>()));
            const QStringList noRoleActions = {
                QStringLiteral("newAction"),       QStringLiteral("editAction"),
                QStringLiteral("duplicateAction"), QStringLiteral("deleteAction"),
                QStringLiteral("moveUpAction"),    QStringLiteral("moveDownAction"),
                QStringLiteral("connectOnLaunchAction"), QStringLiteral("copyLinkMenuAction"),
                QStringLiteral("copyLinkConnectAction"), QStringLiteral("copyLinkCheckAction"),
                QStringLiteral("copyLinkWakeAction"),    QStringLiteral("copyLinkOpenAction"),
                QStringLiteral("importProfileAction"),   QStringLiteral("importMoonlightAction"),
                QStringLiteral("exportProfileAction"),   QStringLiteral("loadExampleAction"),
                QStringLiteral("wakeConnectAction"),     QStringLiteral("checkNowAction"),
                QStringLiteral("checkAllAction"),        QStringLiteral("wakeOnlyAction"),
                QStringLiteral("openClientAction"),      QStringLiteral("cancelRunAction"),
                QStringLiteral("quitWhenClientClosesAction"), QStringLiteral("notifyWhenReadyAction"),
                QStringLiteral("howWakingWorksAction")};
            for (const QString& name : noRoleActions) {
                auto* act = empty.findChild<QAction*>(name);
                QVERIFY2(act != nullptr, qPrintable(name));
                QCOMPARE(act->menuRole(), QAction::NoRole);
            }
            auto* quitAct = empty.findChild<QAction*>(QStringLiteral("quitAction"));
            QVERIFY(quitAct != nullptr);
            QCOMPARE(quitAct->menuRole(), QAction::QuitRole);
            auto* aboutAct = empty.findChild<QAction*>(QStringLiteral("aboutAction"));
            QVERIFY(aboutAct != nullptr);
            QCOMPARE(aboutAct->menuRole(), QAction::AboutRole);

            auto* addBtn = empty.findChild<QPushButton*>(QStringLiteral("addButton"));
            auto* editBtn = empty.findChild<QPushButton*>(QStringLiteral("editButton"));
            auto* delBtn = empty.findChild<QPushButton*>(QStringLiteral("deleteButton"));
            QVERIFY(addBtn && editBtn && delBtn);

            QVERIFY(empty.findChild<QAction*>(QStringLiteral("newAction"))->isEnabled());
            QVERIFY(addBtn->isEnabled());
            QVERIFY(empty.findChild<QAction*>(QStringLiteral("importProfileAction"))->isEnabled());
            QVERIFY(empty.findChild<QAction*>(QStringLiteral("importMoonlightAction"))->isEnabled());
            QVERIFY(empty.findChild<QAction*>(QStringLiteral("loadExampleAction"))->isEnabled());

            const QStringList emptyDisabledActions = {
                QStringLiteral("editAction"),         QStringLiteral("duplicateAction"),
                QStringLiteral("deleteAction"),       QStringLiteral("moveUpAction"),
                QStringLiteral("moveDownAction"),     QStringLiteral("exportProfileAction"),
                QStringLiteral("connectOnLaunchAction"), QStringLiteral("copyLinkMenuAction"),
                QStringLiteral("wakeConnectAction"),  QStringLiteral("checkNowAction"),
                QStringLiteral("checkAllAction"),     QStringLiteral("wakeOnlyAction"),
                QStringLiteral("openClientAction"),   QStringLiteral("cancelRunAction")};
            for (const QString& name : emptyDisabledActions) {
                QVERIFY2(!empty.findChild<QAction*>(name)->isEnabled(), qPrintable(name));
            }
            QVERIFY(!editBtn->isEnabled());
            QVERIFY(!delBtn->isEnabled());
        }

        // 2. Populated store with Full, No Wake, and No Client profiles.
        const ProfileStore store(dir.filePath(QStringLiteral("profiles.json")));
        Profile pFull = sampleProfile(QStringLiteral("Full"), true, true);
        Profile pNoWake = sampleProfile(QStringLiteral("No Wake"), false, true);
        Profile pNoClient = sampleProfile(QStringLiteral("No Client"), true, false);
        QVERIFY(store.save({pFull, pNoWake, pNoClient}, nullptr));

        auto script = std::make_shared<Script>();
        script->statuses = {ProbeStatus::TimedOut};
        script->probeDelayMs = 200;
        MainWindow window(store, fakeFactories(script));

        auto act = [&window](const char* name) { return window.findChild<QAction*>(QLatin1String(name)); };
        auto btn = [&window](const char* name) { return window.findChild<QPushButton*>(QLatin1String(name)); };

        window.selectProfile(QStringLiteral("Full"));
        QVERIFY(act("wakeConnectAction")->isEnabled());
        QVERIFY(act("checkNowAction")->isEnabled());
        QVERIFY(act("wakeOnlyAction")->isEnabled());
        QVERIFY(act("openClientAction")->isEnabled());
        QVERIFY(act("editAction")->isEnabled());
        QVERIFY(act("deleteAction")->isEnabled());
        QVERIFY(act("exportProfileAction")->isEnabled());
        QVERIFY(!act("cancelRunAction")->isEnabled());

        window.selectProfile(QStringLiteral("No Wake"));
        QVERIFY(!act("wakeOnlyAction")->isEnabled());
        QVERIFY(act("openClientAction")->isEnabled());

        window.selectProfile(QStringLiteral("No Client"));
        QVERIFY(act("wakeOnlyAction")->isEnabled());
        QVERIFY(!act("openClientAction")->isEnabled());

        // 3. During Connect-on-Launch countdown: cancelRunAction enabled, AND File/Run actions remain enabled.
        window.selectProfile(QStringLiteral("Full"));
        QVERIFY(window.setConnectOnLaunch(QStringLiteral("Full")));
        window.setLaunchCountdownMs(500);
        window.beginConnectOnLaunch();
        QVERIFY(window.isCountingDown());
        QVERIFY(!window.isRunning());
        QVERIFY(act("cancelRunAction")->isEnabled());
        QVERIFY(act("editAction")->isEnabled());
        QVERIFY(act("checkNowAction")->isEnabled());
        QVERIFY(act("loadExampleAction")->isEnabled());

        std::optional<bool> checkReady;
        QObject::connect(&window, &MainWindow::checkFinished, [&checkReady](bool r) { checkReady = r; });
        act("checkNowAction")->trigger();
        QVERIFY(!window.isCountingDown());
        QVERIFY(window.isRunning());
        QVERIFY(window.timelineTexts().filter(QStringLiteral("Connect on launch cancelled")).size() == 1);

        // 4. During single step (checkNow probe pending): isRunning() == true, cancelRunAction disabled, mutating/start actions disabled.
        QVERIFY(!act("cancelRunAction")->isEnabled());
        const QStringList disabledWhileRunning = {
            QStringLiteral("newAction"),           QStringLiteral("editAction"),
            QStringLiteral("duplicateAction"),     QStringLiteral("deleteAction"),
            QStringLiteral("moveUpAction"),        QStringLiteral("moveDownAction"),
            QStringLiteral("importProfileAction"), QStringLiteral("importMoonlightAction"),
            QStringLiteral("exportProfileAction"), QStringLiteral("loadExampleAction"),
            QStringLiteral("wakeConnectAction"),   QStringLiteral("checkNowAction"),
            QStringLiteral("checkAllAction"),      QStringLiteral("wakeOnlyAction"),
            QStringLiteral("openClientAction")};
        for (const QString& name : disabledWhileRunning) {
            QVERIFY2(!window.findChild<QAction*>(name)->isEnabled(), qPrintable(name));
        }
        QVERIFY(!btn("addButton")->isEnabled());
        QVERIFY(!btn("editButton")->isEnabled());
        QVERIFY(!btn("deleteButton")->isEnabled());
        QVERIFY(QTest::qWaitFor([&checkReady] { return checkReady.has_value(); }, 3000));
        QVERIFY(!window.isRunning());
        QVERIFY(act("checkNowAction")->isEnabled());

        // 5. During active Session run: cancelRunAction enabled, mutating/start actions disabled, loadExampleAction->trigger() guarded.
        window.selectProfile(QStringLiteral("No Wake"));  // row 1 so moveUp and moveDown would otherwise be enabled
        QVERIFY(act("moveUpAction")->isEnabled());
        QVERIFY(act("moveDownAction")->isEnabled());
        window.startWakeAndConnect();
        QVERIFY(window.isRunning());
        QVERIFY(act("cancelRunAction")->isEnabled());
        QVERIFY(!btn("addButton")->isEnabled());
        QVERIFY(!btn("editButton")->isEnabled());
        QVERIFY(!btn("deleteButton")->isEnabled());
        for (const QString& name : disabledWhileRunning) {
            QVERIFY2(!window.findChild<QAction*>(name)->isEnabled(), qPrintable(name));
        }
        const std::size_t countBefore = window.profiles().size();
        act("loadExampleAction")->trigger();
        QCOMPARE(window.profiles().size(), countBefore);

        std::optional<Outcome> outcome;
        QObject::connect(&window, &MainWindow::runFinished, [&outcome](Outcome o) { outcome = o; });
        act("cancelRunAction")->trigger();
        QVERIFY(QTest::qWaitFor([&outcome] { return outcome.has_value(); }, 3000));
        QCOMPARE(*outcome, Outcome::Cancelled);
        QVERIFY(!window.isRunning());
        QVERIFY(!act("cancelRunAction")->isEnabled());
        QVERIFY(btn("addButton")->isEnabled());
        QVERIFY(act("newAction")->isEnabled());
        QVERIFY(act("editAction")->isEnabled());
        QVERIFY(act("wakeConnectAction")->isEnabled());
    }

    void refusedStoreDisablesAllMutatingButtonsAndMenus() {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("profiles.json"));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("{\"schemaVersion\": 99, \"profiles\": []}");
        file.close();

        MainWindow window(ProfileStore(path), fakeFactories(std::make_shared<Script>()));
        QVERIFY(!window.storeRefusal().isEmpty());

        const QStringList disabledButtons = {QStringLiteral("addButton"), QStringLiteral("editButton"), QStringLiteral("deleteButton")};
        for (const QString& name : disabledButtons) {
            auto* button = window.findChild<QPushButton*>(name);
            QVERIFY2(button != nullptr, qPrintable(name));
            QVERIFY2(!button->isEnabled(), qPrintable(name));
        }

        const QStringList disabledActions = {
            QStringLiteral("newAction"),       QStringLiteral("editAction"),
            QStringLiteral("duplicateAction"), QStringLiteral("deleteAction"),
            QStringLiteral("moveUpAction"),    QStringLiteral("moveDownAction"),
            QStringLiteral("importProfileAction"), QStringLiteral("importMoonlightAction"),
            QStringLiteral("loadExampleAction")};
        for (const QString& name : disabledActions) {
            auto* action = window.findChild<QAction*>(name);
            QVERIFY2(action != nullptr, qPrintable(name));
            QVERIFY2(!action->isEnabled(), qPrintable(name));
        }

        auto* howAction = window.findChild<QAction*>(QStringLiteral("howWakingWorksAction"));
        auto* quitAction = window.findChild<QAction*>(QStringLiteral("quitAction"));
        QVERIFY(howAction != nullptr && howAction->isEnabled());
        QVERIFY(quitAction != nullptr && quitAction->isEnabled());
    }

    // ---- 1.4.1 B2: Picker error feedback cleanup ----

    void pickerErrorFeedbackClearsOnRetryAndModeChangeWithoutClearingTestOutput() {
        auto findButtonByText = [](QDialog& dlg, const QString& text) -> QPushButton* {
            for (QPushButton* button : dlg.findChildren<QPushButton*>()) {
                if (button->text() == text) return button;
            }
            return nullptr;
        };

        // 1. Tailscale picker retry clears earlier Tailscale error without wiping Test check output.
        {
            Profile p = sampleProfile(QStringLiteral("Test"), false, false);
            ProfileEditorDialog dialog(p, false);
            auto* chooseTailscaleBtn = dialog.findChild<QPushButton*>(QStringLiteral("chooseTailscaleButton"));
            auto* hostEdit = dialog.findChild<QLineEdit*>(QStringLiteral("hostEdit"));
            auto* checkTestLabel = dialog.findChild<QLabel*>(QStringLiteral("checkTestLabel"));
            auto* testCheckBtn = findButtonByText(dialog, QStringLiteral("Test check"));
            QVERIFY(chooseTailscaleBtn && hostEdit && checkTestLabel && testCheckBtn);

            int readCall = 0;
            dialog.setTailscaleReaderFactory([&readCall](QObject* parent) -> TailscaleReader* {
                ++readCall;
                TailscaleStatus status;
                status.available = true;
                if (readCall == 1) {
                    status.backendState = QStringLiteral("Stopped");
                } else {
                    status.backendState = QStringLiteral("Running");
                    TailscalePeer peer;
                    peer.hostName = QStringLiteral("living-room-pc");
                    peer.dnsName = QStringLiteral("living-room-pc.example-tailnet.ts.net.");
                    peer.addresses = {QStringLiteral("100.64.0.10")};
                    peer.online = true;
                    status.peers.push_back(peer);
                }
                return new FakeTailscaleReader(status, parent);
            });

            chooseTailscaleBtn->click();
            QTRY_COMPARE_WITH_TIMEOUT(checkTestLabel->text(), QStringLiteral("Tailscale is not running (state: Stopped)"), 3000);

            auto pickTailscalePeer = [&](QPushButton* btn) {
                bool picked = false;
                QTimer timer;
                timer.setInterval(10);
                QObject::connect(&timer, &QTimer::timeout, [&picked, &timer] {
                    auto* modal = qobject_cast<QDialog*>(QApplication::activeModalWidget());
                    if (!modal || modal->windowTitle() != QLatin1String("Choose Tailscale Computer")) return;
                    picked = true;
                    timer.stop();
                    modal->accept();
                });
                timer.start();
                btn->click();
                return QTest::qWaitFor([&picked] { return picked; }, 3000);
            };

            QVERIFY(pickTailscalePeer(chooseTailscaleBtn));
            QCOMPARE(hostEdit->text(), QStringLiteral("living-room-pc.example-tailnet.ts.net"));
            QVERIFY2(checkTestLabel->text().isEmpty(), qPrintable(checkTestLabel->text()));

            // Now set checkTestLabel via Test check (invalid empty host -> validation message), restore host,
            // and verify a subsequent Choose from Tailscale… leaves Test check's output intact.
            hostEdit->clear();
            testCheckBtn->click();
            const QString testCheckMsg = checkTestLabel->text();
            QVERIFY(!testCheckMsg.isEmpty());
            hostEdit->setText(QStringLiteral("192.0.2.10"));
            QVERIFY(pickTailscalePeer(chooseTailscaleBtn));
            QCOMPARE(checkTestLabel->text(), testCheckMsg);
        }

        // 2. Moonlight picker mode switch clears stale Moonlight picker error without wiping Find client output.
        {
            Profile p = sampleProfile(QStringLiteral("Living Room PC"), false, false);
            p.client.preset = ClientConfig::Preset::Moonlight;
            p.client.launchMode = QStringLiteral("stream");
            p.client.appName = QStringLiteral("Desktop");
            ProfileEditorDialog dialog(p, false);
            dialog.setMoonlightReader([] { return fakeMoonlight(false); });

            auto* chooseMoonlightBtn = dialog.findChild<QPushButton*>(QStringLiteral("chooseMoonlightAppButton"));
            auto* launchCombo = dialog.findChild<QComboBox*>(QStringLiteral("launchCombo"));
            auto* clientTestLabel = dialog.findChild<QLabel*>(QStringLiteral("clientTestLabel"));
            auto* findClientBtn = findButtonByText(dialog, QStringLiteral("Find client"));
            QVERIFY(chooseMoonlightBtn && launchCombo && clientTestLabel && findClientBtn);

            QVERIFY(pickMoonlightApp(chooseMoonlightBtn, 0).isEmpty());
            QVERIFY(clientTestLabel->text().contains(QStringLiteral("Moonlight has no saved apps yet")));

            launchCombo->setCurrentIndex(0);  // Open Moonlight
            QVERIFY2(clientTestLabel->text().isEmpty(), qPrintable(clientTestLabel->text()));

            findClientBtn->click();
            const QString findOutput = clientTestLabel->text();
            QVERIFY(!findOutput.isEmpty());

            launchCombo->setCurrentIndex(1);  // Start streaming an app
            QCOMPARE(clientTestLabel->text(), findOutput);
            launchCombo->setCurrentIndex(0);  // Open Moonlight
            QCOMPARE(clientTestLabel->text(), findOutput);
        }
    }
};

int main(int argc, char** argv) {
    // Reject a home-folder TMPDIR before creating any temporary fixtures.
    const QString problem = temporaryFolderProblem();
    if (!problem.isEmpty()) {
        qCritical("%s", qPrintable(problem));
        return 1;
    }
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
    // No test may run the real Tailscale tool: a missing path switches it off.
    qputenv("WAKEDECK_TAILSCALE_CLI", QByteArrayLiteral("/nonexistent/wakedeck-test-tailscale"));
    qputenv("WAKEDECK_MOONLIGHT_PLIST", QByteArrayLiteral("/nonexistent/wakedeck-test-moonlight.plist"));
    // Settings go to an INI file in a temporary folder under a test name, so the
    // window never reads or writes the user's own WakeDeck preferences.
    QTemporaryDir settingsDir;
    if (!settingsDir.isValid()) return 1;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir.path());
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, settingsDir.path());
    QApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("WakeDeckTests"));
    QCoreApplication::setApplicationName(QStringLiteral("test_gui"));
    GuiTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "test_gui.moc"
