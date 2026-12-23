#pragma once

// Backport — the owner's PS5 Backport GUI (the 0.3.6-test9 testing build by
// default on Windows, Linux and macOS, or 0.3.5-test8, test7 or test5; on
// Windows 0.3.5-test4 or 0.3.4 too, see cmake/BackportEngine.cmake), built
// into the app.
//
// The page is a native, v5-styled replacement for that program's window and
// behaves one-to-one: the same scan rules, options, dialogs, texts, run order
// and results. Every build, SDK rebuild, PS5 Pro build, AMPR / PlayGo switch
// and restore runs in the bundled PS5 Backport engine (app/backport/
// BackportHost.h), so outputs are byte-identical to the standalone program.
//
// Layout: Game library (scan folders, search, tick games) · Progress and
// Activity on the left; Save to (backport ZIPs, originals backup ZIPs),
// Options (Target SDK with its Extra builds +, Apply, PS5 Pro console, Offline
// mode: what that window has, and nothing else), the black-screen tip,
// Settings (Your console, Game packages, Troubleshooting with the PS5 Pro GPU
// fix and "Allow a Target SDK above a game's own SDK") and Backups & support on
// the right; Start Backport / Cancel, "Switch AMPR / PlayGo…", "Add DLC…" and
// "More tools" (the jobs on a ZIP or folder the user chooses, and the checks of
// the ticked games) in the page header. A game's own jobs are in its menu.
//
// Before a run (0.3.6) every ticked game folder is checked for a broken dump
// (BackportDumpCheck.h) and, when the console's firmware is set, the Target
// SDK is checked against it (BackportConsoleFw.h). During it the worker may ask
// whether to build a game whose imports a firmware lacks (onQuestion).
// What the 0.3.6 window added lives in BackportPageChecks.cpp.
//
// A dump repair (GitHub #26, app/services/DumpRepair.h) hands its restore and
// backport steps to this page (navigation argument "repair"): the game is
// listed and selected, its originals restored from the app's backup (no
// second question: the repair's sheet asked), then it is backported with the
// repair's Target SDK, applied to the game folder, through the usual run (its
// destination check and its questions about them still apply). The user sees
// and can cancel it here. At the end the dump is checked again.

#include "app/backport/BackportCore.h"
#include "app/backport/BackportCrash.h"
#include "app/backport/BackportDumpCheck.h"
#include "app/backport/BackportHost.h"
#include "app/pages/Page.h"
#include "app/services/AppStores.h"
#include "app/ui/Components.h"

#include <QAbstractTableModel>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QPointer>
#include <QElapsedTimer>
#include <QHash>
#include <QSet>
#include <QSortFilterProxyModel>
#include <QUrl>

#include <atomic>
#include <functional>
#include <memory>

class QComboBox;
class QLineEdit;
class QSpinBox;
class QTableView;
class QTextEdit;

namespace fw::ui {
class Sheet;
} // namespace fw::ui

namespace fw {
class JobQueueModel;
class LogModel;
} // namespace fw

namespace fw::pages {

// ---- game list model -----------------------------------------------------------------

struct BackportRow {
    bp::Game game;
    bool checked = true;
    QString status = QStringLiteral("Ready");
    int statusArg = 0; // fills the %1 of a status such as "Needs SDK ≤ %1" (0: none)
    QString tone = QStringLiteral("idle"); // idle info warn muted busy good bad
    QString detail;
    QJsonObject result;
    int pct = 0;
    // This session's checks of the game (no build): the import report, what the
    // game has for a PS5 Pro, and whether the dump check stops a build.
    QJsonObject importCheck;
    QString proInfo;
    bool dumpStop = false;
};

class BackportGameModel : public QAbstractTableModel {
    Q_OBJECT
public:
    enum Column { SelectCol, CoverCol, TitleCol, PpsaCol, SdkCol, FwCol, StatusCol, ColumnCount };
    enum Role { RowRole = Qt::UserRole + 1, SortRole, FilterRole };

    explicit BackportGameModel(QObject* parent = nullptr);
    int rowCount(const QModelIndex& parent = {}) const override;
    int columnCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QVariant headerData(int section, Qt::Orientation o, int role) const override;
    Qt::ItemFlags flags(const QModelIndex& index) const override;

    std::vector<BackportRow>& rows() { return m_rows; }
    const std::vector<BackportRow>& rows() const { return m_rows; }
    int indexOfKey(const QString& key) const;
    BackportRow* rowByKey(const QString& key);
    void clear();
    void append(BackportRow row);
    void removeKey(const QString& key);
    void rowChanged(const QString& key);
    void allChanged();

    // The Status column's badge: its text ("Patching… 42%"), its tone, and
    // the width a row asks of the column (with room for a percentage that is
    // still growing, so the column does not twitch while a game runs).
    static QString statusText(const BackportRow& row);
    static ui::Tone statusTone(const BackportRow& row);
    static int statusWidth(const BackportRow& row);
    // The title and the status share what the other columns leave by the
    // table's width alone (never by the states shown): the status half of it
    // within these limits, the title at least kTitleColMin.
    static constexpr int kStatusColMin = 150, kStatusColMax = 300, kTitleColMin = 176;

signals:
    void checkedChanged();

private:
    std::vector<BackportRow> m_rows;
};

class BackportFilterModel : public QSortFilterProxyModel {
    Q_OBJECT
public:
    using QSortFilterProxyModel::QSortFilterProxyModel;
    void setSearch(const QString& text);

protected:
    bool filterAcceptsRow(int row, const QModelIndex& parent) const override;
    bool lessThan(const QModelIndex& a, const QModelIndex& b) const override;

private:
    QString m_search;
};

// ---- page ----------------------------------------------------------------------------

class BackportPage : public Page {
    Q_OBJECT
public:
    BackportPage(AppContext& ctx, JobQueueModel& queueModel, LogModel& logModel, ui::LibraryStore& library,
                 QWidget* parent = nullptr);
    ~BackportPage() override;

    bool hasPrimaryAction() const override { return true; }
    void primaryAction() override; // starts a run; it never cancels one
    void refresh() override { rescan(); }
    bool acceptsDrop(const QList<QUrl>& urls) const override;
    void dropUrls(const QList<QUrl>& urls) override;
    void navigateWith(const QVariantMap& args) override;
    QString statusContext() const override;
    void setDragHighlight(bool on) override;
    void onShown() override;
    QStringList demoStates() const override;
    void applyDemoState(const QString& name) override;
    void clearDemoState() override;

    // Close handling (MainWindow): a run or restore in progress, the
    // destination check before a run, or a worker that is still alive
    // whatever the page's state says.
    bool isBusy() const { return isPreflight() || isRunning() || (m_worker && m_worker->isRunning()); }
    // A restore cannot be cancelled: closing has to wait for it.
    bool isRestoring() const { return isBusy() && m_kind == Kind::Restore; }
    // A dump repair's restore or backport is under way here.
    bool isRepairing() const { return m_repairStage != RepairStage::None; }
    // Cancels (a restore is only waited for; a run still checking its
    // destinations will not start), then pumps events until the current
    // worker exits (at most `ms`).
    void cancelAndWait(int ms);

    // Tests only: replaces the destination check of Start Backport (it runs
    // on a pool thread, as the real one); an empty function restores it.
    using PreflightFn = std::function<bp::Preflight(const QString& out, const QString& bak, const QStringList& games)>;
    static void setPreflightForTests(PreflightFn fn);
    // Tests only: replaces the check of each game folder before a run.
    using DumpCheckFn = std::function<bp::dumpcheck::Report(const QString& folder, const QString& sdk)>;
    static void setDumpCheckForTests(DumpCheckFn fn);

    // The "sdk" job that rebuilds a backport ZIP with Target SDK `pair`. For
    // the row's own ZIP from this session (`ownRow`), the job also names the
    // game folder and what that build left unchanged, so PS5 Backport GUI
    // 0.3.5 rebuilds those executables too (0.3.4 ignores the keys).
    // `allowSdkRaise` adds allow_sdk_raise (0.3.5-test6 and later).
    static QJsonObject sdkJob(int pair, const QString& zip, const QString& outputRoot, const BackportRow* ownRow,
                              bool allowSdkRaise = false);
    // What a newer engine (0.3.5) adds to a result, as (label, text) pairs for
    // the details and the Activity log: functions without a replacement,
    // Offline mode, SDK-field and SDK-check notes, what a restore left
    // (the result keys of 0.3.5-test4). Labels are English source texts (shown translated). None
    // for a 0.3.4 result.
    static QList<QPair<QString, QString>> newerEngineDetails(const QJsonObject& result);
    // True when the bundled engine knows the Offline mode job option (0.3.5).
    static bool engineHasOfflineMode();
    // True when it has the "dlc" job, the fakelib job's omit_appcontent and
    // the GTA VI title package (0.3.5-test5).
    static bool engineHasDlc();
    // True when its worker reads `allow_sdk_raise` (a Target SDK above the
    // game's own SDK, built on request; 0.3.5-test6 and later, pinned: test7, test8).
    static bool engineHasSdkRaise();
    // True for 0.3.5-test8 and later: the explain and smplus jobs, and the
    // window's Extra builds and test-result report that came with them.
    static bool engineHasTest8Tools();
    // True for 0.3.6 and later: the import check (its question before a build
    // and the "check" job), the console's firmware in a job, game packages
    // (.pkg) as a source and their update package.
    static bool engineHasImportCheck();
    // A game left out at the import check question ("Skip this game"): shown
    // as "Skipped", neither a failure nor a cancelled run.
    static bool skippedByUser(const QJsonObject& result);
    // "about 12 min left" from the time the finished games took; "" when not known.
    static QString batchLeft(const QList<qint64>& tookMs, int remaining);
    // This session's results as plain text for a report (file names, no folders).
    static QString sessionResultsText(const std::vector<BackportRow>& rows);

    // Extra builds (0.3.5-test8, the + beside Target SDK): after each game's
    // backport, the SDK N builds of its FW 4xx ZIP and a PS5 Pro build, each
    // the same job as the game's menu runs. Off at every start, never saved.
    struct ExtraBuilds {
        QList<int> sdks; // 5..13
        bool pro = false;
        bool any() const { return !sdks.isEmpty() || pro; }
    };
    struct ExtraJob {
        bool pro = false; // a PS5 Pro build, else an SDK `sdk` build
        int sdk = 0;
        QString what;     // "SDK 9", "PS5 Pro build" (the log's words)
    };
    struct ExtraPlan {
        QList<ExtraJob> run;
        QList<QPair<QString, QString>> skipped; // what, why
    };
    // One game's extra builds (gui.extra_jobs): SDK builds are rebuilds of the
    // FW 4xx ZIP, so only after a Target SDK 4 build, only above 4, and not
    // above the game's own SDK unless `raiseOk`; no PS5 Pro build after a
    // build that already is one.
    static ExtraPlan extraJobs(const ExtraBuilds& extra, int mainSdk, bool mainPro, const QString& gameSdk, bool raiseOk);
    // The log's words for a choice: "also SDK 9, SDK 12", "also a PS5 Pro build".
    static QStringList extraParts(const ExtraBuilds& extra);
    // The "pssr2" job (a PS5 Pro build) of a backport ZIP or backported folder.
    static QJsonObject proBuildJob(const QString& src, const QString& outputRoot, const BackportRow* row, const QString& gameDir);
    // The "smplus" job (0.3.5-test8): the backport ZIP in ShadowMountPlus 1.7's
    // layout, written next to it unless an output folder is set.
    static QJsonObject smplusJob(const QString& zip, const QString& outputRoot, const QString& titleId, const QString& title);
    // "Report a test result…": the GitHub Test result form of PS5 Backport GUI
    // with the game, this build and the options its backport was made with
    // (gui.report_result). No path and nothing personal is in it.
    static QUrl testResultUrl(const BackportRow& row, const QString& revision);
    // The form's "Options used": the build's options and the jobs run on its
    // backport since (gui.result_options).
    static QString resultOptions(const QJsonObject& result);
    // A GitHub "new issue" link with these fields, each value fully encoded
    // (a '+' as %2B: GitHub reads a bare '+' as a space).
    static QUrl issueFormUrl(const QList<QPair<QString, QString>>& fields);
    // Backups & support › Report a problem: the bug report form, filled in.
    QUrl bugReportUrl() const;

    // What the user chose for one package in the Add DLC dialog.
    struct DlcChoice {
        QString titleId, title;
        QJsonArray entries;     // dlc::Entry::toJob() of the ticked DLC
        QJsonArray kept;        // dlc::keptJob(): what an existing dlc_emu.ini holds besides DLC
        bool appcontent = true; // false: "Leave out libSceAppContent.sprx"
    };
    // The "dlc" job for a backport ZIP or backported folder (worker.dlc_job of
    // 0.3.5-test5): package, output_root, entries, kept, appcontent, title_id,
    // title (the game's when the lookup found none) and version.
    static QJsonObject dlcJob(const QString& src, const QString& outputRoot, const DlcChoice& c, const QString& rowTitle,
                              const QString& rowVersion);
    // The "fakelib" job. `gameDir` (the row's game folder, for the row's own
    // ZIP) and omit_appcontent are sent only to an engine that reads them, and
    // omit_appcontent only when ticked, so every other job stays as it was.
    static QJsonObject fakelibJob(const QString& src, const QString& outputRoot, const QJsonValue& ampr, const QJsonValue& playgo,
                                  bool omitAppContent, const QString& gameDir);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    enum class Kind { Backport, Sdk, ProBuild, Fakelib, Restore, Dlc, Explain, SmPlus, Check, DumpCheck };
    static PreflightFn preflightHook(); // what setPreflightForTests() set
    struct Item {
        QJsonObject job;
        QString rowKey; // empty for a chosen file
        QString name;   // for labels and the summary
    };
    enum class Engine { Unknown, Preparing, Ready, Missing, Failed };

    // layout
    void buildLibraryCard();
    void buildProgressCard();
    void buildSideColumn(QVBoxLayout* into);
    void buildSettingsCard(QVBoxLayout* into); // Your console, Game packages, Troubleshooting
    void updateLibraryState();
    void updateStats();
    void updateModeLine();
    void updateButtons();
    void updateStartTip();
    void fitStatusColumn();
    void setScanText(const QString& text); // the search row's "Last scan 14:02"
    void setState(const QString& text, ui::Tone tone);

    // engine
    void prepareEngine();
    void engineReady();
    bool engineUsable(); // says why when it is not
    void showEngineState();
    void offerInterruptedRestores();
    bool offerRestore(const QJsonObject& row);

    // scanning
    void addRoots(const QStringList& dirs);
    void rescan();
    void onScanFinished(quint64 gen, int count);
    void editScanLocations();
    void clearList();

    // runs
    void startOrCancel();
    void startRun(const QStringList& keys);
    // The checks before a run, on a pool thread: the game folders, each game's
    // own SDK (eboot.bin is read when param.json's is too low), then the
    // destinations. A question in between starts them again for the games left.
    struct StartChecks {
        QList<QPair<QString, bp::dumpcheck::Report>> dumps; // by row key
        QList<QPair<QString, QString>> dumpErrors;
        QHash<QString, bp::Game> read; // rows whose eboot.bin was read
        QStringList aboveOwnSdk;
        bool destinations = false; // `pf` was made
        bp::Preflight pf;
    };
    void startChecks(const QStringList& keys);
    void startChecksDone(const StartChecks& checks, const QStringList& keys);
    // A run that ends in its checks: Idle, and a repair that waited for it ends.
    void stopBeforeRun(const QString& why);
    void preflightDone(const bp::Preflight& pf, const QStringList& keys, const QStringList& dirs);
    // The ticked games to build while a search hides some; none: do not start.
    QStringList shownOrAll(const QStringList& keys);
    void showDumpReports(const QList<QPair<QString, bp::dumpcheck::Report>>& reports);
    void beginRun(const QStringList& keys);
    bool idleForNewWork(); // says "wait" when a run or its check is active
    // False, with the reason shown, while a PS5 Backport GUI that this app did
    // not start runs: both use one engine work folder, which every job clears.
    bool standaloneEngineIdle(bool backport = false);
    // Marks waiting rows whose own SDK is below the Target SDK ("Needs SDK ≤ N")
    // and gives "Ready" back to those the Target SDK allows again.
    void markSdkLimits();
    // Ticks, selects and shows the listed game with this folder (Dump check ›
    // Backport…); with `restore`, offers to restore its originals.
    void selectRequested();
    bool enterRunning(Kind kind);
    void requestCancel();
    void runNext();
    void startWorker(const QJsonObject& job);
    void onProgress(const QJsonObject& ev);
    void onQuestion(bp::Worker* worker, const QJsonObject& ev);
    ui::Sheet* importQuestionSheet(const QString& name, const QJsonObject& ev, bool moreFollow);
    void closeQuestion();
    void onFinished(const QJsonObject& result);
    void rowResult(BackportRow& row, const QJsonObject& r);
    void runFinished();
    void startBatch(Kind kind, std::vector<Item> items);
    void batchFinished();
    void retryFailed();
    // Extra builds after a game's backport (0.3.5-test8): true when the first
    // one was started (the run goes on when they are done).
    bool beginExtraBuilds(const QJsonObject& mainResult);
    void startNextExtraBuild();
    void extraBuildFinished(const QJsonObject& result);
    void finishExtraBuilds(); // keeps their results on the row; then the next game
    void chooseExtraBuilds(); // the + beside Target SDK
    // The chooser; false when it was cancelled.
    bool askExtraBuilds(ExtraBuilds* chosen);
    void updateExtraButton();

    // row menu and dialogs
    void showRowMenu(const QPoint& globalPos);
    void showDetails(const QString& key);
    void rebuildWithSdk(const QStringList& keys);
    void makeProBuild(const QStringList& keys);
    void showToolsMenu(); // More tools
    void explainSdkRebuild();
    // Whether the game has a backport of its own for the tools to work on.
    static bool ownBackport(const BackportRow& row);
    void restoreRow(const QString& key);
    void checkDumps(const QStringList& keys);
    void dumpChecksDone(const QList<QPair<QString, bp::dumpcheck::Report>>& reports, const QList<QPair<QString, QString>>& errors);
    void checkImports(const QStringList& keys);
    void importChecksDone(bool cancelled);
    void showImportReport(const QString& key);
    ui::Sheet* reportSheet(const QString& title, const QString& about, const QStringList& lines, const QString& copiedLine);
    void copySessionResults();
    // Your console
    void saveConsole();
    void showConsole(); // the fields as the settings have them
    void savedConsolesMenu();
    void updateSdkLine();
    void switchFakelib(const QStringList& keys);
    bool chooseFakelib(const QStringList& names, bool anyZip, QJsonValue* ampr, QJsonValue* playgo, bool* omitAppContent);
    void addDlc(const QStringList& keys);
    // One package's dialog: 1 = make it (`out` filled), 0 = skip it, -1 = cancel everything.
    int askDlcChoice(const QString& src, const QString& rowGamePath, const QString& rowTitleId, int index, int total, DlcChoice* out);
    QStringList chooseBackportFiles(const QString& question, const QString& fileTitle, bool* cancelled);
    void pickRestore();
    void runRestore(const QString& backupRun);
    // Explain a console crash (0.3.5-test8): `key` a game of the list ("" for
    // none). The log is read and the build looked up on a pool thread, then
    // the engine's explain job runs as a batch of one.
    void explainCrash(const QString& key);
    struct ExplainInput {
        QString error;
        QList<bp::crash::LogText> logs;
        QStringList titles;
        QString crashed; // the game that crashed, or the last one started
        QString ran; // the firmware the console's build was for ("4.00")
        bool anyException = false;
        std::optional<bp::crash::Build> build;
    };
    void explainRead(const ExplainInput& in, const QStringList& logPaths, const QString& rowKey, const QString& rowZip);
    void explainFinished(const QJsonObject& result);
    // The explanation's sheet: Copy text, Report a problem…, Close.
    ui::Sheet* explanationSheet(const QStringList& lines);
    void makeSmplus(const QStringList& keys);
    void reportTestResult(const QString& key);
    // `ask`: first what the ZIP will hold, and it is written only on Yes.
    // fpkg-cli for game packages: the Backport settings' own, else the one
    // chosen in Settings > Tools for DLC, or the one a private build carries.
    QString fpkgCliToUse(const QString& own) const;
    void exportLogs(const QString& note, bool showSheet, bool ask = false);
    void writeSupportZip(const bp::SupportRequest& req, bool showSheet);
    void syncLibraryStatus();
    void reportProblem();
    void openPath(const QString& path);
    void saveDestinations();
    // The options a dump repair starts from (LibraryStore::backportOptions()).
    void publishOptions();

    // dump repair (#26)
    enum class RepairStage { None, Selecting, Restoring, Rescanning, Backporting };
    void repairSelected();   // the game is listed: restore, or straight to the backport
    void repairBackport();   // the backport step, or the end when the plan has none
    // Ends the repair here: adds the step (when `step` is not empty), then
    // checks the dump again (not after a cancel).
    void endRepair(const QString& step, const QString& status, const QString& tr, const QStringList& args = {});
    RepairStage m_repairStage = RepairStage::None;
    QJsonObject m_repair;   // its account
    QString m_repairKey;    // normKey of its game folder

    // activity log
    void log(const QString& level, const QString& message, bool toBox = true);
    static bool testMode();
    static bool mayReadSharedFiles();
    bool persistAllowed() const;
    bool reloadSettings(int changing = 0);
    void persistSettings(int keys);
    void showSettingsProblem(const QString& title, const QString& message, bool replaced = false);

    QStringList selectedKeys() const; // highlighted rows (view selection)
    QStringList checkedKeys() const;
    BackportRow* currentRow();
    int targetSdk() const;
    // "Allow a Target SDK above a game's own SDK" is on (and the engine knows it).
    bool sdkRaiseAllowed() const;
    QString outputRoot() const;

    // ---- state
    ui::LibraryStore& m_library;
    bp::Settings m_settings;
    BackportGameModel* m_model;
    BackportFilterModel* m_proxy;
    Engine m_engine = Engine::Unknown;
    // The engine's selftest waits while a queue job holds the engine lock
    // (app/backport/EngineLock.h) and starts once it is given back.
    bool m_engineWaiting = false;
    QString m_engineRevision, m_engineError;
    QPointer<bp::Worker> m_worker;
    // The page's run lifecycle. setRunState() is its only writer and refuses
    // every step that is not one of these:
    //   Idle ─▶ Preflight ─▶ Idle | Running            (Start Backport checks the destinations first)
    //   Idle ─▶ Running ─▶ Cancelling ─▶ Idle           (a Restore cannot be cancelled)
    // and never Idle or a new Running while a worker is alive. Every entry
    // point asks idleForNewWork(); enterRunning() is the one gate into Running.
    // Scanning is independent of it (m_scanning): a scan may end during a run.
    enum class RunState { Idle, Preflight, Running, Cancelling };
    RunState m_runState = RunState::Idle;
    bool setRunState(RunState state);
    bool isRunning() const { return m_runState == RunState::Running || m_runState == RunState::Cancelling; }
    bool isCancelling() const { return m_runState == RunState::Cancelling; }
    bool isPreflight() const { return m_runState == RunState::Preflight; }
    bool isIdle() const { return m_runState == RunState::Idle; }
    bool isScanning() const { return m_scanning; }
    void setScanning(bool on);
    bool m_scanning = false;
    // Each game's tick, status and result by key. It outlives the list, so a
    // scan that is restarted before it listed every game loses nothing.
    QHash<QString, BackportRow> m_rowMemory;
    bool m_settingsMissing = false; // settings.json did not exist at the last read
    bool m_offerPending = false;    // interrupted applies are offered when the page is next in front
    bool m_exporting = false;       // a support ZIP is being written
    bool m_abortPreflight = false;  // the app is closing: the run being checked does not start
    QString m_selectKey;            // a game to select once the list has it (navigateWith "select")
    bool m_selectRestore = false;   // ...and to offer its restore for
    quint64 m_scanGen = 0;
    std::shared_ptr<std::atomic_bool> m_scanCancel;
    Kind m_kind = Kind::Backport;
    QStringList m_runKeys;
    int m_runIndex = 0;
    QSet<QString> m_dumpsSeen; // game folders checked for this Start
    bool m_buildAtRisk = false; // "Build all, don't ask again in this run"
    QPointer<ui::Sheet> m_question; // the worker waits for its answer
    QElapsedTimer m_gameClock, m_questionClock;
    qint64 m_questionMs = 0;
    QList<qint64> m_gameTimes; // what the run's finished games took
    std::shared_ptr<std::atomic_bool> m_dumpCancel;
    QString m_runRowKey;
    std::vector<Item> m_items;
    std::vector<std::pair<Item, QJsonObject>> m_batchResults;
    QJsonObject m_runOptions;
    // The destinations the run's check approved: every game of the run gets
    // these, whatever the fields or the shared settings say meanwhile.
    QString m_runOutputDir, m_runBackupDir;
    QString m_lastOutputRoot;
    QString m_lastLabel;
    int m_sdkPair = 5;
    bool m_shownOnce = false;
    bool m_demo = false;
    bool m_demoRun = false; // the "running" demo put the page in Running (no worker)
    void leaveDemoRun();
    bool m_suppressSave = false;
    int m_selected = 0; // ticked games, as counted by updateStats()
    QString m_rowSavedStatus, m_rowSavedTone, m_rowSavedDetail;
    // Extra builds: the choice (off at every start), the run's copy of it, and
    // the current game's queue and results.
    ExtraBuilds m_extra, m_runExtra;
    QList<ExtraJob> m_extraQueue;
    QJsonArray m_extraDone;
    QString m_extraZip, m_extraWhat;
    bool m_inExtra = false;
    // Explain a console crash: what the window read, for the worker's answer.
    QList<bp::crash::LogText> m_explainLogs;
    std::optional<bp::crash::Build> m_explainBuild;
    QString m_explainTemp; // the PS5 connect kernel log written for the worker
    bool m_explainReading = false;
    QPointer<QWidget> m_demoSheet;

    // ---- widgets
    QPushButton* m_start;
    QPushButton* m_switchBtn;
    QPushButton* m_dlcBtn;
    QPushButton* m_toolsBtn = nullptr;
    ui::Card* m_libraryCard;
    ui::Card* m_progressCard;
    ui::Card* m_activityCard;
    ui::Badge* m_countBadge;
    QLineEdit* m_search;
    QPushButton* m_rootsBtn;
    ui::IconButton* m_rescanBtn;
    QPushButton* m_addBtn;
    // Texts that hold a game's title, a path or the engine's words are cut
    // (or wrap) rather than widen the page past its aside.
    ui::ElideLabel* m_scanLabel;
    QTableView* m_table;
    ui::DropZone* m_emptyDrop;
    QLabel* m_emptyText;
    ui::ProgressBar* m_bar;
    QLabel* m_percent;
    ui::ElideLabel* m_current;
    ui::ElideLabel* m_stage;
    QHash<QString, ui::Badge*> m_chips;
    QLabel* m_modeLine;
    QTextEdit* m_logBox;
    QPushButton* m_openOutput;
    QPushButton* m_retry;
    ui::PathField* m_outField;
    ui::PathField* m_bakField;
    QComboBox* m_sdk;
    ui::IconButton* m_extraBtn = nullptr; // 0.3.5-test8 engines only
    QLabel* m_sdkCaption; // which console an SDK is for; what loads on yours once its firmware is set
    ui::Switch* m_apply;
    ui::Switch* m_proFix;
    ui::Switch* m_proBuild;
    ui::Switch* m_offline = nullptr; // 0.3.5 engines only (engineHasOfflineMode)
    QWidget* m_offlineRow = nullptr;
    ui::Switch* m_sdkRaise = nullptr; // 0.3.5-test7 and later (engineHasSdkRaise)
    QWidget* m_sdkRaiseRow = nullptr;
    QSpinBox* m_depth;
    QLineEdit* m_consoleFw = nullptr;
    QComboBox* m_consoleModel = nullptr;
    QLineEdit* m_consoleName = nullptr;
    ui::MessageRow* m_consoleNote = nullptr;
    QPushButton* m_consolesBtn = nullptr;
    ui::Card* m_settingsCard = nullptr;
    ui::PathField* m_fpkgCli = nullptr;
    ui::Switch* m_updatePkg = nullptr;
    QWidget* m_packagesBox = nullptr;
    ui::Badge* m_engineBadge;
    QLabel* m_engineLine;
    ui::InfoBar* m_engineBar;
    ui::InfoBar* m_settingsBar;
};

} // namespace fw::pages
