// MainWindow: the WakeDeck window. Saved computers on the left; on the right the
// selected computer's settings, the Wake & Connect button, the two facts that
// matter ("wake request" and "service") and the timeline of the current run.
// Everything network-related goes through the engine's Session, probes, waker
// and launcher; the window only displays what they report.
#pragma once

#include <QElapsedTimer>
#include <QMainWindow>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "SystemServices.h"
#include "UrlCommand.h"
#include "engine/BatchChecker.h"
#include "engine/Moonlight.h"
#include "engine/Profile.h"
#include "engine/ProfileStore.h"
#include "engine/Session.h"
#include "engine/TimingHistory.h"

class QAction;
class QCloseEvent;
class QFormLayout;
class QKeyEvent;
class QLabel;
class QListWidget;
class QMenu;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QTimer;
class QWidget;

namespace wakedeck {
class ProcessWatcher;
}

namespace wakedeck::app {

class MainWindow final : public QMainWindow {
    Q_OBJECT
public:
    // Produces the factories for one run. Tests hand in fakes; the default uses
    // the real probes and waker and the profile's own client.
    using FactoriesFor = std::function<SessionFactories(const Profile&)>;

    explicit MainWindow(ProfileStore store, FactoriesFor factoriesFor = defaultFactories(), QWidget* parent = nullptr);
    static FactoriesFor defaultFactories();

    // Called when the client WakeDeck launched has closed and "Quit When Client
    // Closes" is on. The default asks the application to quit on the next turn
    // of the event loop; tests replace it so the test runner keeps running.
    using QuitHook = std::function<void()>;
    void setQuitHook(QuitHook hook) { quitHook_ = std::move(hook); }

    // Adjusts the configuration of each Wake & Connect run before it starts.
    // Tests use it for millisecond intervals a profile cannot hold (resends).
    using SessionConfigHook = std::function<void(SessionConfig&)>;
    void setSessionConfigHook(SessionConfigHook hook) { sessionConfigHook_ = std::move(hook); }

    // "Quit When Client Closes" (Run menu): on by default, remembered with
    // QSettings under kQuitWhenClientClosesKey for the application's
    // organization and name. Turning it off stops a current watch.
    static constexpr const char* kQuitWhenClientClosesKey = "quitWhenClientCloses";
    bool quitWhenClientCloses() const;
    void setQuitWhenClientCloses(bool on);
    bool isWatchingClient() const;    // WakeDeck will quit when the watched client closes
    qint64 watchedClientPid() const;  // 0 when not watching
    qint64 ownedClientPid() const;    // the live client process WakeDeck itself started, or 0

    // The "ready" notification and the Dock progress. The defaults are the
    // system's on macOS (cocoa) and do nothing elsewhere; tests hand in fakes.
    // The predicate says whether WakeDeck is the active application (default:
    // QGuiApplication::applicationState() == Qt::ApplicationActive).
    ~MainWindow() override;
    void setNotifier(std::unique_ptr<Notifier> notifier);
    void setDockProgress(std::unique_ptr<DockProgress> dock);
    void setDockMenu(std::unique_ptr<DockMenu> dockMenu);
    using ActivePredicate = std::function<bool()>;
    void setAppActivePredicate(ActivePredicate isActive) { isAppActive_ = std::move(isActive); }

    // Opens a wakedeck:// link (connect, check, wake, open).
    bool openUrl(const QUrl& url, QString* error = nullptr);
    // File ▸ Copy Link: puts the selected computer's link for `action` on the
    // clipboard and says so in the timeline. False (and why) with no computer
    // selected, or for Wake Only / Open Client when it has no wake / no client.
    bool copyLink(UrlAction action, QString* error = nullptr);

    // "Notify When Ready" (Run menu): on by default, remembered with QSettings
    // under kNotifyWhenReadyKey. When a Wake & Connect run ends (ready, timed
    // out, wake failed, client not opened) while WakeDeck is not the active
    // application, one notification and a Dock bounce say so.
    static constexpr const char* kNotifyWhenReadyKey = "notifyWhenReady";
    bool notifyWhenReady() const;
    void setNotifyWhenReady(bool on);

    // "Connect on Launch" (File menu): one computer can be marked, by name, in
    // QSettings under kConnectOnLaunchKey. main() calls beginConnectOnLaunch()
    // once, right after show(): after a countdown of kLaunchCountdownMs, which
    // the user can cancel and during which nothing is checked or sent, Wake &
    // Connect starts for that computer. Building a window never starts it.
    static constexpr const char* kConnectOnLaunchKey = "connectOnLaunch";  // the marked computer's name
    static constexpr int kLaunchCountdownMs = 3000;
    QString connectOnLaunchName() const;                 // empty: none marked
    bool setConnectOnLaunch(const QString& name);        // empty clears; false when no such computer
    void beginConnectOnLaunch();                         // once per window; later calls do nothing
    bool isCountingDown() const;
    void cancelLaunchCountdown();                        // cancelRun() also ends a countdown
    QString launchCountdownText() const;                 // "Connecting to <name> in 3 s…", empty when idle
    QString onLaunchDetailsText() const;                 // the details pane's "On launch:" line, empty when not marked
    void setLaunchCountdownMs(int ms);                   // tests
    // Holding Option (⌥) while WakeDeck opens skips the countdown. The default
    // asks QGuiApplication::queryKeyboardModifiers(); tests replace it.
    using SkipPredicate = std::function<bool()>;
    void setLaunchSkipPredicate(SkipPredicate held) { launchSkipHeld_ = std::move(held); }

    // The wait progress in the "This run" box (and on the Dock icon). It is
    // updated every second; tests may shorten that.
    void setProgressIntervalMs(int ms);
    bool progressVisible() const;
    QString progressText() const;
    int progressPermille() const;  // the bar's value, 0 to 1000

    // State, for tests and scripting.
    const std::vector<Profile>& profiles() const { return profiles_; }
    const Profile* currentProfile() const;
    QString profileNameAt(int row) const;
    // True while a Wake & Connect run or a single step (check, wake, open) is in flight.
    bool isRunning() const { return session_ != nullptr || stepInFlight_; }
    int listCount() const;
    // Set when the profiles file could not be loaded and was left in place (for
    // example written by a newer WakeDeck): nothing is written to it then, and
    // every change is refused with this explanation, until a load succeeds.
    QString storeRefusal() const { return storeRefusal_; }
    QString pendingWarningText() const { return pendingWarnings_; }
    QStringList timelineTexts() const;
    QString wakeStatusText() const;
    QString serviceStatusText() const;
    QString explanationText() const;
    bool explanationVisible() const;
    bool locateOffered() const;
    QString wakeDetailsText() const;  // the selected computer's "Wake:" line in the details pane
    static QString howWakingWorksText();  // Help ▸ How Waking Works
    // How long each computer took from the wake request to ready, in the file
    // beside the profiles store (TimingHistory::pathBeside).
    TimingHistory timingHistory() const;

    // Actions, also bound to the buttons and menus.
    bool addProfile(Profile profile, QString* error = nullptr);  // adds or replaces, then saves
    bool removeCurrentProfile(QString* error = nullptr);
    // Saves an edited computer that was called `oldName`; a new name replaces any
    // computer already called that, and the learned timing moves with it.
    bool updateProfile(const QString& oldName, Profile edited, QString* error = nullptr);
    bool duplicateProfile(const QString& sourceName, const QString& newName = {}, QString* error = nullptr);
    bool moveCurrentProfile(int delta, QString* error = nullptr);
    bool loadExample(QString* error = nullptr);

    using MoonlightReaderFn = std::function<MoonlightReadResult()>;
    void setMoonlightReader(MoonlightReaderFn reader) { moonlightReader_ = std::move(reader); }
    int importMoonlightHosts(const std::vector<MoonlightHost>& hosts, bool replaceExisting, QString* error = nullptr);

    void startCheckAll();
    QString profileCheckBadge(const QString& name) const;

    void selectProfile(const QString& name);
    void startWakeAndConnect();
    void startCheckOnly();
    void startWakeOnly();
    void startOpenClient();
    void keepWaiting();
    void cancelRun();
    void quitApplication();

signals:
    void runFinished(wakedeck::Outcome outcome);
    void checkFinished(bool ready);
    void stepFinished();
    void checkAllFinished(int readyCount, int totalCount);

protected:
    void showEvent(QShowEvent* event) override;
    void closeEvent(QCloseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;  // Esc ends a Connect on Launch countdown

private:
    void buildUi();
    void buildMenus();
    void reloadFromStore();
    void refreshList();
    void refreshDetails();
    void setRunning(bool running);
    void beginStep(const Profile& profile);
    void endStep();
    void resetRunDisplay();
    void startRunDisplay(const QString& profileName);
    std::optional<TimelineEvent> cancelCountdownAndRecord();
    const Profile* runProfile() const;  // the profile the displayed run belongs to
    void appendTimeline(const TimelineEvent& event);
    void onSessionEvent(const TimelineEvent& event);
    void onSessionState(SessionState state);
    void onSessionFinished(Outcome outcome, const QString& summary);
    void watchClient(qint64 launchedPid, qint64 runningPid, const QString& client);  // after a successful launch
    void stopWatchingClient();
    void onClientExited(qint64 pid);
    void onQuitOptionToggled(bool on);
    void note(const QString& text, EventKind kind = EventKind::Info);  // a timeline line stamped now
    void showExplanation(const QString& text, bool offerLocate);
    void addNew();
    void editCurrent();
    void deleteCurrent();
    void duplicateCurrent();
    void importProfile();
    void importMoonlight();
    void exportCurrent();
    void locateClient();
    void showHowWakingWorks();
    void showAbout();
    bool saveProfiles(QString* error);
    bool storeWritable(QString* error);  // false (and says why) while storeRefusal_ is set
    void showError(const QString& title, const QString& text);
    void updateDockMenu();
    void notifyRunEnded(Outcome outcome, const QString& summary);  // the "ready" notification, when it applies
    void onNotificationsRefused();
    void startProgress();
    void updateProgress();
    void stopProgress();
    // How long this computer usually takes to answer after the wake request, in
    // ms, learned from earlier runs; 0 = unknown, which makes the progress run
    // against the time limit.
    qint64 typicalWaitMs(const Profile& profile) const;
    void forgetHistory(const QString& name);                      // a computer was deleted
    void moveHistory(const QString& from, const QString& to);     // a computer was renamed
    void clearBadge(const QString& name);
    // Connect on Launch.
    bool isLaunchMarked(const QString& name) const;
    void storeLaunchMark(const QString& name);                    // empty removes the setting
    void forgetLaunchMark(const QString& name);                   // a computer was deleted
    void moveLaunchMark(const QString& from, const QString& to);  // a computer was renamed
    QString listText(const QString& name) const;                  // the sidebar text: name, mark, badge
    void refreshListTexts();
    void stopCountdown();                                         // ends it without a timeline line
    void onCountdownEnded();
    void updateCountdownDisplay();

    ProfileStore store_;
    FactoriesFor factoriesFor_;
    std::vector<Profile> profiles_;
    Session* session_ = nullptr;  // child of this window while a run is active
    bool stepInFlight_ = false;   // a single check, wake or open is in progress
    QString runProfileName_;      // which computer the displayed run belongs to
    int wakeSendCount_ = 0;       // wake requests sent in the displayed run, resends included
    QString pendingWarnings_;     // load warnings to show once the window is visible
    QString storeRefusal_;        // why the profiles file must not be written (see storeRefusal())
    std::optional<bool> activeAtReady_;  // was WakeDeck active when the service answered (this run)?
    // Follows the client process WakeDeck itself started last, for as long as it
    // lives, so that a later launch that only finds it running can watch it again.
    ProcessWatcher* clientWatcher_ = nullptr;
    bool quitArmed_ = false;      // its exit quits WakeDeck (option on, no newer run or step)
    QString watchedClient_;       // its description, for the timeline
    QuitHook quitHook_;
    SessionConfigHook sessionConfigHook_;
    QAction* quitWhenClientClosesAction_ = nullptr;

    QListWidget* list_ = nullptr;
    QWidget* details_ = nullptr;
    QLabel* emptyHint_ = nullptr;
    QLabel* nameLabel_ = nullptr;
    QLabel* checkLabel_ = nullptr;
    QLabel* wakeLabel_ = nullptr;
    QLabel* clientLabel_ = nullptr;
    QLabel* notesLabel_ = nullptr;
    QPushButton* wakeConnectButton_ = nullptr;
    QPushButton* checkButton_ = nullptr;
    QPushButton* wakeOnlyButton_ = nullptr;
    QPushButton* openClientButton_ = nullptr;
    QPushButton* cancelButton_ = nullptr;
    QPushButton* keepWaitingButton_ = nullptr;
    QPushButton* addButton_ = nullptr;
    QPushButton* editButton_ = nullptr;
    QPushButton* deleteButton_ = nullptr;
    QLabel* wakeStatus_ = nullptr;
    QLabel* serviceStatus_ = nullptr;
    QListWidget* timeline_ = nullptr;
    QWidget* explanationPanel_ = nullptr;
    QPlainTextEdit* explanation_ = nullptr;
    QPushButton* locateButton_ = nullptr;
    QPushButton* tryAgainButton_ = nullptr;

    // Notification and progress.
    std::unique_ptr<Notifier> notifier_;
    std::unique_ptr<DockProgress> dock_;
    std::unique_ptr<DockMenu> dockMenu_;
    ActivePredicate isAppActive_;
    QAction* notifyWhenReadyAction_ = nullptr;
    MoonlightReaderFn moonlightReader_ = [] { return readMoonlightFile(); };
    std::map<QString, QString> profileBadges_;
    QAction* newAction_ = nullptr;
    QAction* editAction_ = nullptr;
    QAction* duplicateAction_ = nullptr;
    QAction* deleteAction_ = nullptr;
    QAction* moveUpAction_ = nullptr;
    QAction* moveDownAction_ = nullptr;
    QAction* importProfileAction_ = nullptr;
    QAction* importMoonlightAction_ = nullptr;
    QAction* exportProfileAction_ = nullptr;
    QAction* loadExampleAction_ = nullptr;
    QAction* wakeConnectAction_ = nullptr;
    QAction* checkNowAction_ = nullptr;
    QAction* checkAllAction_ = nullptr;
    QAction* wakeOnlyAction_ = nullptr;
    QAction* openClientAction_ = nullptr;
    QAction* howWakingWorksAction_ = nullptr;
    QAction* quitAction_ = nullptr;
    bool refusalNoted_ = false;      // the "switched off" line is shown once per launch (one window per launch)
    QFormLayout* factsLayout_ = nullptr;
    QWidget* progressRow_ = nullptr;
    QProgressBar* progressBar_ = nullptr;
    QLabel* progressLabel_ = nullptr;
    QTimer* progressTimer_ = nullptr;
    QElapsedTimer waitClock_;        // valid while the progress is shown
    QElapsedTimer runClock_;         // since the Wake & Connect run started (the limit counts from there)
    QElapsedTimer firstWakeClock_;   // since the run's first wake request (the learned time counts from there)
    bool progressStartedThisRun_ = false;  // shown once per run; closing the window ends it for good
    qint64 progressTypicalMs_ = 0;
    qint64 progressLimitMs_ = 0;     // the run's limit, plus "Keep waiting"

    // Connect on Launch.
    QAction* connectOnLaunchAction_ = nullptr;
    QMenu* copyLinkMenu_ = nullptr;
    QAction* copyLinkWakeAction_ = nullptr;
    QAction* copyLinkOpenAction_ = nullptr;
    QAction* cancelRunAction_ = nullptr;
    QLabel* onLaunchLabel_ = nullptr;
    QFormLayout* summaryLayout_ = nullptr;
    QLabel* countdownLabel_ = nullptr;
    QTimer* countdownTimer_ = nullptr;      // single shot: the end of the countdown
    QTimer* countdownTick_ = nullptr;       // refreshes the "Connecting to … in 3 s…" text
    int launchCountdownMs_ = kLaunchCountdownMs;
    SkipPredicate launchSkipHeld_;
    QString countdownName_;                 // the computer the countdown runs for; empty when idle
    bool launchBegun_ = false;              // beginConnectOnLaunch() runs once per window
    bool linkHandled_ = false;              // a wakedeck:// link came first: it replaces the countdown
    bool storeMessage_ = false;             // the last load had a warning or was refused
    bool rebuildingList_ = false;           // refreshList() is rebuilding: selection changes are not the user's
    std::optional<TimelineEvent> carriedLine_;  // the launch line for the action starting now
};

}  // namespace wakedeck::app
