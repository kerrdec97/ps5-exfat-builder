#include "app/MainWindow.h"

#include "app/AppContext.h"
#include "app/models/JobQueueModel.h"
#include "app/models/LogModel.h"
#include "app/pages/AboutPage.h"
#include "app/pages/BackportPage.h"
#include "app/pages/BuildImagePage.h"
#include "app/pages/DlcPage.h"
#include "app/pages/HomePage.h"
#include "app/pages/ImageToolsPage.h"
#include "app/pages/LibraryPage.h"
#include "app/pages/LogsPage.h"
#include "app/pages/OneShotPage.h"
#include "app/pages/Ps5ConnectPage.h"
#include "app/pages/QueuePage.h"
#include "app/pages/SettingsPage.h"
#include "app/pages/ps5/ConsoleHero.h"
#include "app/pages/ps5/ConsoleToolTab.h"
#include "app/services/JobSubmit.h"
#include "app/services/LauncherIdentity.h"
#include "app/services/QueueSchedule.h"
#include "app/ui/Icons.h"
#include "app/ui/JobRows.h"
#include "app/ui/Theme.h"
#include "app/ui/Widgets.h"
#include "connect/notify/DiscordWebhook.h"
#include "core/ArchiveSource.h"
#include "core/BuildInfo.h"
#include "core/CrashHandler.h"
#include "core/FileUtil.h"
#include "core/Paths.h"
#include "core/Tr.h"
#include "engines/general/Module.h"
#include "engines/tools/Module.h"
#include "engines/tools/ReportBundle.h"

#include <QApplication>
#include <QCloseEvent>
#include <QDesktopServices>
#include <QDir>
#include <QDragEnterEvent>
#include <QLocale>
#include <QDropEvent>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QGridLayout>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLineEdit>
#include <QMenu>
#include <QMimeData>
#include <QResizeEvent>
#include <QScreen>
#include <QScrollBar>
#include <QSessionManager>
#include <QSettings>
#include <QShortcut>
#include <QSignalBlocker>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QUrl>
#include <QWindow>

#include <algorithm>
#include <limits>
#include <memory>

namespace fw {

using namespace ui;
using namespace theme;

namespace {

// The sentences of the queue's end-of-run power action, one set per action
// (core/Power.h names the actions in English for the settings and the log).
struct PowerTexts {
    QString countdown; // "%1": seconds
    QString now;
    QString warning;   // the second sentence of the countdown's text
    QString failed;
};

PowerTexts powerTexts(power::Action action)
{
    switch (action) {
    case power::Action::Sleep:
        return {FW_TR("Sleep in %1 s"), FW_TR("Sleep now"), FW_TR("The computer will sleep unless you cancel."), FW_TR("Sleep did not happen")};
    case power::Action::Hibernate:
        return {FW_TR("Hibernate in %1 s"), FW_TR("Hibernate now"), FW_TR("The computer will hibernate unless you cancel."),
                FW_TR("Hibernate did not happen")};
    case power::Action::Shutdown:
        return {FW_TR("Shut down in %1 s"), FW_TR("Shut down now"), FW_TR("The computer will shut down unless you cancel."),
                FW_TR("Shut down did not happen")};
    case power::Action::Restart:
        return {FW_TR("Restart in %1 s"), FW_TR("Restart now"), FW_TR("The computer will restart unless you cancel."),
                FW_TR("Restart did not happen")};
    case power::Action::None: break;
    }
    return {};
}

// The shortest countdown general.afterQueueDelaySeconds allows.
constexpr int kShortestCountdown = 10;

// "3 jobs done, 1 failed" as a whole phrase (the tray message).
QString jobsDoneText(int succeeded, int failed)
{
    if (failed > 0)
        return succeeded == 1 ? FW_TR("%1 job done, %2 failed").arg(succeeded).arg(failed) : FW_TR("%1 jobs done, %2 failed").arg(succeeded).arg(failed);
    return succeeded == 1 ? FW_TR("%1 job done").arg(succeeded) : FW_TR("%1 jobs done").arg(succeeded);
}

} // namespace

MainWindow::MainWindow(AppContext& ctx, QWidget* parent) : QMainWindow(parent), m_ctx(ctx)
{
    setWindowTitle(QLatin1String(build::kProductName));
    setMinimumSize(size::windowMinW, size::windowMinH);
    setAcceptDrops(true);
    setProperty("fwNoRing", true);
    QPalette pal = palette();
    pal.setColor(QPalette::Window, color::bg_1);
    setPalette(pal);
    setAutoFillBackground(true);

    m_queueModel = new JobQueueModel(ctx.queue(), this);
    m_logModel = &ctx.logModel();
    m_library = new LibraryStore(&ctx.settings(), this); // the folders follow this window's settings
    m_payloads = new PayloadStore(this);
    m_watcher = new QueueCompletionWatcher(ctx.queue(), ctx.settings(), this);
    // general.discordWebhookUrl: a summary of each finished run (update checks
    // and FTP diagnostics are not worth a message).
    auto* discord = new notify::DiscordNotifier(ctx.settings(), this);
    discord->watch(ctx.queue(), *m_watcher, [this](const QString& kind) { return m_ctx.jobFactory().displayName(kind); },
                   [](const QString& kind) { return !jobs::isSystemKind(kind) && kind != QLatin1String("ps5.ftp.diagnose"); });
    connect(discord, &notify::DiscordNotifier::delivered, this, [this](bool ok, int, const QString& message) {
        if (!ok)
            toast(Tone::Warn, FW_TR("Discord notification not sent"), message);
    });

    auto* central = new QWidget(this);
    central->setProperty("fwNoRing", true);
    auto* v = vbox(central, 0);
    m_header = new AppHeader(central);
    v->addWidget(m_header);
    auto* middle = new QWidget(central);
    middle->setProperty("fwNoRing", true);
    auto* h = hbox(middle, 0);
    m_sidebar = new Sidebar(middle);
    h->addWidget(m_sidebar);
    auto* pageColumn = new QWidget(middle);
    pageColumn->setProperty("fwNoRing", true);
    auto* pc = vbox(pageColumn, 0);
    auto* bannerHost = new QWidget(pageColumn);
    bannerHost->setProperty("fwNoRing", true);
    m_banners = vbox(bannerHost, space::sm, QMargins(space::xxl, space::md, space::xxl, 0));
    pc->addWidget(bannerHost);
    bannerHost->hide();
    m_stack = new QStackedWidget(pageColumn);
    m_stack->setProperty("fwNoRing", true);
    pc->addWidget(m_stack, 1);
    h->addWidget(pageColumn, 1);
    v->addWidget(middle, 1);
    m_status = new StatusBar(central);
    v->addWidget(m_status);
    setCentralWidget(central);
    m_focusRing = new FocusRingOverlay(this);
    m_toasts = new ToastHost(this);
    m_toasts->setInsets(size::statusBar, size::scrollBar); // above the status bar, clear of the page's scroll bar

    buildPages();
    m_sidebar->setVersionText(FW_TR("Version %1").arg(QLatin1String(build::kVersion)));
    m_header->setVersion(QStringLiteral("v%1").arg(QLatin1String(build::kVersion)));
    connect(m_sidebar, &Sidebar::selected, this, [this](const QString& key) { navigate(key); });
    connect(m_header->menuButton(), &QToolButton::clicked, this, [this] {
        m_userCompact = !m_sidebar->isCompact();
        setSidebarCompact(m_userCompact);
    });
    connect(m_header, &AppHeader::queueChipClicked, this, [this] { navigate(QStringLiteral("queue")); });
    connect(m_header, &AppHeader::consoleChipClicked, this, [this] { navigate(QStringLiteral("ps5")); });
    connect(m_header->helpButton(), &QToolButton::clicked, this, [this] {
        QMenu menu(this);
        menu.addAction(FW_TR("Keyboard shortcuts"), this, &MainWindow::showShortcuts);
        // Where the log files are written: general.logFolder when it is set, else the default folder.
        menu.addAction(FW_TR("Open logs folder"), this, [this] {
            const QString log = m_ctx.logFilePath();
            openInFileManager(log.isEmpty() ? Paths::logsDir() : QFileInfo(log).absolutePath());
        });
        menu.addAction(FW_TR("Report a problem…"), this, [this] { reportProblem(); });
        auto* upd = menu.addAction(FW_TR("Check for updates"), this, [this] { checkForUpdates(false); });
        upd->setEnabled(jobs::isAvailable(m_ctx, QStringLiteral("update.check")));
        menu.addSeparator();
        menu.addAction(FW_TR("About"), this, [this] { navigate(QStringLiteral("about")); });
        menu.exec(ui::menuAnchor(m_header->helpButton()));
    });

    connect(&ctx.queue(), &JobQueue::jobFinished, this, &MainWindow::onJobFinished);
    // The queue file cannot be written (the log has the details): said once a
    // session, and not while the window closes.
    connect(&ctx.queue(), &JobQueue::persistenceFailed, this, [this](const QString&) {
        if (m_queueSaveWarned || m_closeAccepted)
            return;
        m_queueSaveWarned = true;
        toast(Tone::Warn, FW_TR("The queue could not be saved"),
              FW_TR("Waiting jobs may not be listed after a restart. Check that the data folder can be written: %1").arg(nativePath(Paths::dataDir())));
    });
    connect(m_queueModel, &JobQueueModel::countsChanged, this, [this] {
        updateChips();
        updateStatus();
    });
    connect(m_queueModel, &QAbstractItemModel::dataChanged, this, [this] { updateStatus(); });
    connect(&ctx.queue(), &JobQueue::heldChanged, this, [this] { // "Queue waiting · 2", "2 waiting · press Start queue"
        updateChips();
        updateStatus();
    });
    connect(&ctx.queueSchedule(), &QueueSchedule::changed, this, [this] { updateStatus(); }); // "2 waiting · starts at 23:00"
    connect(m_watcher, &QueueCompletionWatcher::queueFinished, this, &MainWindow::onQueueFinished);
    connect(m_watcher, &QueueCompletionWatcher::actionDue, this, &MainWindow::onActionDue);
    connect(&ctx.settings(), &SettingsStore::changed, this, [this](const QString& key, const QVariant&) {
        if (key == general::keys::kDefaultOutputDir)
            refreshFreeSpace();
        if (key == general::keys::kAfterQueueAction)
            updateChips();
    });
    m_freeSpaceTimer.setInterval(15000);
    connect(&m_freeSpaceTimer, &QTimer::timeout, this, &MainWindow::refreshFreeSpace);
    connect(&m_freeSpaceTimer, &QTimer::timeout, this, [this] {
        if (m_shutdownBlocked && !workBlocksSessionEnd())
            (void)sessionEndMustWait(); // the work ended: Windows may end the session again
    });
    // Windows log-off or shut down. Qt does not close the window then (no
    // closeEvent(), none of its questions): it asks commitDataRequest() and
    // then quits at once, and Windows ends the process a few seconds later.
    // While work would be cut off half-way the session end is refused, with a
    // reason Windows shows beside the app; the user decides there.
    connect(qApp, &QGuiApplication::commitDataRequest, this, [this](QSessionManager& manager) {
        if (sessionEndMustWait())
            manager.cancel();
    });
    m_freeSpaceTimer.start();

    if (QSystemTrayIcon::isSystemTrayAvailable()) {
        m_tray = new QSystemTrayIcon(launcher::appIcon(), this);
        m_tray->setToolTip(windowTitle());
        connect(m_tray, &QSystemTrayIcon::messageClicked, this, [this] {
            showNormal();
            activateWindow();
            navigate(QStringLiteral("queue"));
        });
        // The icon itself brings the window back too.
        connect(m_tray, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason reason) {
            if (reason != QSystemTrayIcon::Trigger && reason != QSystemTrayIcon::DoubleClick)
                return;
            if (isMinimized())
                showNormal();
            raise();
            activateWindow();
        });
    }

    buildShortcuts();
    restoreWindowState();
    refreshFreeSpace();
    updateChips();
    updateStatus();
    ctx.checkDependenciesAsync();
    QTimer::singleShot(500, this, &MainWindow::checkCrashFiles);
    if (const QString problem = m_ctx.queueRestoreProblem(); !problem.isEmpty())
        QTimer::singleShot(500, this, [this, problem] {
            toast(Tone::Warn, FW_TR("The saved queue was not loaded"), problem,
                  {ToastHost::Action{FW_TR("Open data folder"), [] { openInFileManager(Paths::dataDir()); }}});
        });
    if (ctx.settings().value(QStringLiteral("general.checkForUpdatesOnStart")).toBool())
        QTimer::singleShot(3000, this, [this] { checkForUpdates(true); });
}

MainWindow::~MainWindow() = default;

void MainWindow::addPage(pages::Page* page, const QString& iconName, const QString& text, bool footer)
{
    m_pages.insert(page->key(), page);
    m_order << page->key();
    page->header()->setIcon(iconName);
    // Every page keeps the scroll bar's room: header buttons and cards end on
    // the same line on every page and in every state (scrolled or not).
    reserveScrollBarSpace(page->scrollArea());
    // Form + dock pages: their content is at most 760 + 16 + 400 px wide, and
    // in a wider window the header's buttons end where the dock does.
    if (qobject_cast<pages::JobFormPage*>(page))
        page->header()->setContentWidth(size::formMax + space::lg + size::dock);
    m_stack->addWidget(page);
    if (footer)
        m_sidebar->addFooterItem(page->key(), iconName, text);
    else
        m_sidebar->addItem(page->key(), iconName, text);
    connect(page, &pages::Page::navigateRequested, this, [this](const pages::NavRequest& r) { navigate(r.page, r.args); });
    connect(page, &pages::Page::toastRequested, this, [this](Tone tone, const QString& title, const QString& body) { toast(tone, title, body); });
    connect(page, &pages::Page::toastActionRequested, this,
            [this](Tone tone, const QString& title, const QString& body, const QString& actionText, const std::function<void()>& action) {
                toast(tone, title, body, {{actionText, action}});
            });
    connect(page, &pages::Page::statusContextChanged, this, &MainWindow::updateStatus);
    if (auto* form = qobject_cast<pages::JobFormPage*>(page))
        connect(form, &pages::JobFormPage::jobSubmitted, this, [this](const QString& id, bool openFolder) {
            if (openFolder)
                m_openFolderWhenDone.insert(id);
        });
}

void MainWindow::buildPages()
{
    m_home = new pages::HomePage(m_ctx, *m_queueModel, this);
    m_home->setPayloadStore(m_payloads);
    addPage(m_home, QStringLiteral("home"), FW_TR("Home"));
    m_sidebar->addGroup(FW_TR("Workflows"));
    // FPKG packages are built on the Build page (format "fpkg"); see navigate().
    addPage(new pages::BuildImagePage(m_ctx, *m_queueModel, this), QStringLiteral("build"), FW_TR("Build image"));
    addPage(new pages::ImageToolsPage(m_ctx, *m_queueModel, this), QStringLiteral("extract"), FW_TR("Image tools"));
    addPage(new pages::BackportPage(m_ctx, *m_queueModel, *m_logModel, *m_library, this), QStringLiteral("backports"), FW_TR("Backport"));
    addPage(new pages::OneShotPage(m_ctx, *m_queueModel, this), QStringLiteral("zap"), FW_TR("One Shot"));
    addPage(new pages::DlcPage(m_ctx, *m_queueModel, this), QStringLiteral("package_plus"), QStringLiteral("DLC"));
    m_sidebar->addGroup(FW_TR("Tools"));
    m_queuePage = new pages::QueuePage(m_ctx, *m_queueModel, *m_logModel, this);
    addPage(m_queuePage, QStringLiteral("queue"), FW_TR("Queue"));
    m_ps5Page = new pages::Ps5ConnectPage(m_ctx, *m_queueModel, *m_payloads, this);
    addPage(m_ps5Page, QStringLiteral("ps5"), FW_TR("PS5 connect"));
    addPage(new pages::LibraryPage(m_ctx, *m_queueModel, *m_library, this), QStringLiteral("library"), FW_TR("Library"));
    m_sidebar->addGroup(FW_TR("System"));
    addPage(new pages::LogsPage(m_ctx, *m_logModel, this), QStringLiteral("file_text"), FW_TR("Logs"));
    m_settingsPage = new pages::SettingsPage(m_ctx, this);
    addPage(m_settingsPage, QStringLiteral("settings"), FW_TR("Settings"));
    m_sidebar->addStretch();
    m_aboutPage = new pages::AboutPage(m_ctx, this);
    addPage(m_aboutPage, QStringLiteral("credits"), FW_TR("About"), true);
    connect(m_aboutPage, &pages::AboutPage::checkForUpdatesRequested, this, [this] { checkForUpdates(false); });
    connect(m_aboutPage, &pages::AboutPage::updateActionRequested, this, &MainWindow::runUpdateAction);
    connect(m_aboutPage, &pages::AboutPage::reportProblemRequested, this, [this] { reportProblem(); });
    connect(m_aboutPage, &pages::AboutPage::shortcutsRequested, this, &MainWindow::showShortcuts);
    connect(m_ps5Page, &pages::Ps5ConnectPage::connectionChanged, this,
            [this](ui::ConsoleSession::ConnectionState state, const QString& host, const QString&) {
                using State = ui::ConsoleSession::ConnectionState;
                switch (state) {
                case State::Connected:
                    m_header->setConsoleChip(FW_TR("PS5 connected · %1").arg(host), Tone::Ok, true);
                    m_home->setConsoleStatus(host, Tone::Ok);
                    break;
                case State::Connecting:
                    m_header->setConsoleChip(FW_TR("Connecting to %1…").arg(host), Tone::Info, true);
                    m_home->setConsoleStatus(FW_TR("Connecting…"), Tone::Info);
                    break;
                case State::Failed:
                    m_header->setConsoleChip(FW_TR("PS5 not reachable"), Tone::Warn, true);
                    m_home->setConsoleStatus(FW_TR("Not reachable"), Tone::Warn);
                    break;
                case State::Offline:
                    m_header->setConsoleChip(FW_TR("PS5 not connected"), Tone::Neutral, true);
                    m_home->setConsoleStatus(FW_TR("Not connected"), Tone::Neutral);
                    break;
                }
            });
    connect(m_settingsPage, &pages::SettingsPage::attentionChanged, this, &MainWindow::updateStatus);
}

void MainWindow::buildShortcuts()
{
    // A sheet (confirm, countdown) is a child widget, not a modal window: the
    // shortcuts stand down while one is open so Ctrl+B cannot start a job
    // under "Cancel the running job?".
    auto add = [this](const QKeySequence& seq, auto fn) {
        auto* s = new QShortcut(seq, this);
        s->setContext(Qt::WindowShortcut);
        connect(s, &QShortcut::activated, this, [fn] {
            if (Sheet::openCount() == 0)
                fn();
        });
    };
    add(QKeySequence(QStringLiteral("Ctrl+B")), [this] {
        if (auto* p = currentPageWidget(); p && p->hasPrimaryAction())
            p->primaryAction();
    });
    add(QKeySequence(QStringLiteral("Ctrl+L")), [this] { navigate(QStringLiteral("logs")); });
    add(QKeySequence(QStringLiteral("Ctrl+,")), [this] { navigate(QStringLiteral("settings")); });
    // Ctrl+Q everywhere, plus the platform's own quit key where it is another one
    // (the same sequence registered twice would be ambiguous and never fire).
    const QKeySequence ctrlQ(QStringLiteral("Ctrl+Q"));
    add(ctrlQ, [this] { close(); });
    if (const QKeySequence quit(QKeySequence::Quit); !quit.isEmpty() && quit != ctrlQ)
        add(quit, [this] { close(); });
    add(QKeySequence(Qt::Key_F5), [this] {
        if (auto* p = currentPageWidget())
            p->refresh();
    });
    for (int i = 1; i <= 9; ++i)
        add(QKeySequence(QStringLiteral("Ctrl+%1").arg(i)), [this, i] {
            const QStringList keys = m_sidebar->keys();
            if (i - 1 < keys.size())
                navigate(keys[i - 1]);
        });
}

pages::Page* MainWindow::currentPageWidget() const
{
    return qobject_cast<pages::Page*>(m_stack->currentWidget());
}

QString MainWindow::currentPage() const
{
    auto* p = currentPageWidget();
    return p ? p->key() : QString();
}

void MainWindow::navigate(const QString& requested, const QVariantMap& requestedArgs)
{
    // v5: the FPKG page is the Build page with FPKG selected, and "Extract &
    // verify" / "Edit image" became actions of Image tools; their old keys
    // still lead there, with the matching format or action selected.
    QString key = requested;
    QVariantMap args = requestedArgs;
    if (key == QLatin1String("fpkg")) {
        args.insert(QStringLiteral("format"), QStringLiteral("fpkg"));
        key = QStringLiteral("build");
    }
    if (key == QLatin1String("extract") || key == QLatin1String("edit")) {
        if (!args.contains(QStringLiteral("action")))
            args.insert(QStringLiteral("action"), key == QLatin1String("edit") ? QStringLiteral("edit")
                                                  : args.value(QStringLiteral("mode")).toString() == QLatin1String("verify") ? QStringLiteral("verify")
                                                                                                                             : QStringLiteral("extract"));
        key = QStringLiteral("imagetools");
    }
    pages::Page* p = m_pages.value(key);
    if (!p)
        return;
    // The first page added is the stack's current widget from the start, with
    // nothing selected in the sidebar and onShown() not called yet: the first
    // navigation counts as a change even when it leads to that page.
    if (m_stack->currentWidget() != p || m_shownPage != p) {
        m_stack->setCurrentWidget(p);
        m_shownPage = p;
        m_sidebar->setCurrent(key);
        p->onShown();
    }
    if (!args.isEmpty())
        p->navigateWith(args);
    updateStatus();
}

void MainWindow::setSidebarCompact(bool compact)
{
    m_sidebar->setCompact(compact);
}

void MainWindow::toast(Tone tone, const QString& title, const QString& body, const QList<ToastHost::Action>& actions)
{
    m_toasts->show(tone, title, body, actions);
}

void MainWindow::showBanner(InfoBar* bar)
{
    QWidget* host = m_banners->parentWidget();
    m_banners->addWidget(bar);
    host->show();
    connect(bar, &InfoBar::dismissed, this, [this, host] {
        bool any = false;
        for (int i = 0; i < m_banners->count(); ++i)
            if (auto* w = m_banners->itemAt(i)->widget(); w && w->isVisible())
                any = true;
        host->setVisible(any);
    });
}

// ---- status bar and chips ------------------------------------------------------------

static void countUserJobs(const JobQueueModel& model, int& running, int& queued)
{
    running = queued = 0;
    for (int r = 0; r < model.rowCount(); ++r) {
        const JobRecord* rec = model.recordAt(r);
        if (!rec || jobs::isSystemKind(rec->kind))
            continue;
        if (rec->isActive())
            ++running;
        else if (rec->state == JobState::Queued)
            ++queued;
    }
}

void MainWindow::updateChips()
{
    int running = 0, queued = 0;
    countUserJobs(*m_queueModel, running, queued);
    m_sidebar->setCount(QStringLiteral("queue"), running + queued);
    // While an end-of-queue action is chosen the chip says so on every page
    // ("1 running · 0 queued · then sleep", the Jobs dock's words); a click
    // leads to the Queue page, where it is changed.
    const QString afterName = m_ctx.settings().value(general::keys::kAfterQueueAction).toString();
    const power::Action after = power::actionFromName(afterName);
    const QString then = after == power::Action::None ? QString() : QStringLiteral(" · ") + afterQueueText(afterName);
    // A backport run is not a queue job: with nothing in the queue the chip
    // says that the app is at work all the same (V-01).
    if (running == 0 && queued == 0 && backportBusy())
        m_header->setQueueChip(FW_TR("Backport running") + then, after == power::Action::None ? Tone::Info : Tone::Warn, true);
    else if (running == 0 && queued == 0)
        m_header->setQueueChip(FW_TR("Queue idle") + then, after == power::Action::None ? Tone::Neutral : Tone::Warn, true);
    else if (running == 0 && m_ctx.queue().isHeld()) // a list that waits for "Start queue"
        m_header->setQueueChip(FW_TR("Queue waiting · %1").arg(queued) + then, after == power::Action::None ? Tone::Info : Tone::Warn, true);
    else
        m_header->setQueueChip(FW_TR("%1 running · %2 queued").arg(running).arg(queued) + then, after == power::Action::None ? Tone::Info : Tone::Warn, true);
}

void MainWindow::updateStatus()
{
    updateChips(); // the queue chip also follows a backport run, which only this hears about
    int runningUser = 0, queuedUser = 0;
    countUserJobs(*m_queueModel, runningUser, queuedUser);
    Q_UNUSED(runningUser);
    const JobRecord* running = nullptr;
    for (int r = 0; r < m_queueModel->rowCount(); ++r)
        if (const JobRecord* rec = m_queueModel->recordAt(r);
            rec && !jobs::isSystemKind(rec->kind) && rec->isActive()) {
            running = rec;
            break;
        }
    if (running) {
        const QString pct = running->progress.indeterminate ? QString() : QStringLiteral(" · %1").arg(thinPercent(running->progress.overallFraction));
        const QString text = running->state == JobState::Paused       ? FW_TR("Paused: %1%2")
                             : running->state == JobState::Cancelling ? FW_TR("Cancelling: %1%2")
                                                                      : FW_TR("Running: %1%2");
        m_status->setStatus(text.arg(running->title, pct),
                            running->state == JobState::Running ? Tone::Info : Tone::Neutral);
    } else if (backportBusy()) {
        // Not "Ready" while the PS5 Backport engine works on a game (V-01);
        // the Backport page's own line ("game 2 of 3") is its status context.
        m_status->setStatus(FW_TR("Backport running"), Tone::Info);
    } else if (const int n = m_settingsPage ? m_settingsPage->attentionCount() : 0; n > 0) {
        m_status->setStatus(n == 1 ? FW_TR("%1 setting needs attention").arg(n) : FW_TR("%1 settings need attention").arg(n), Tone::Warn);
    } else if (m_ctx.queue().isHeld() && queuedUser > 0 && m_ctx.queueSchedule().isArmed()) {
        // The Queue page's "Start later" is set: the list starts by itself.
        m_status->setStatus(FW_TR("%1 waiting · starts at %2")
                                .arg(queuedUser)
                                .arg(QLocale().toString(m_ctx.queueSchedule().time().time(), QLocale::ShortFormat)),
                            Tone::Info);
    } else if (m_ctx.queue().isHeld() && queuedUser > 0) {
        // Nothing runs here: the waiting jobs start with "Start queue".
        m_status->setStatus(FW_TR("%1 waiting · press Start queue").arg(queuedUser), Tone::Neutral);
    } else {
        m_status->setStatus(FW_TR("Ready"), Tone::Ok);
    }
    if (auto* p = currentPageWidget())
        m_status->setContext(p->statusContext());
}

void MainWindow::refreshFreeSpace()
{
    QString folder = m_ctx.settings().value(general::keys::kDefaultOutputDir).toString();
    if (folder.isEmpty())
        folder = QDir::homePath();
    // Off the UI thread: a network or unplugged drive answers slowly. One
    // probe at a time: while one has not answered, a refresh asks again only
    // once it has (a drive that does not answer would block a thread per tick).
    if (m_freeSpaceInFlight) {
        m_freeSpaceAgain = true;
        return;
    }
    m_freeSpaceInFlight = true;
    const quint64 gen = ++m_freeSpaceGen;
    pages::probeFreeSpace(this, folder, [this, gen](bool ready, qint64 available, const QString& label) {
        m_freeSpaceInFlight = false;
        if (gen == m_freeSpaceGen)
            m_status->setFreeSpace(ready ? FW_TR("%1 %2 free").arg(label, formatBytes(available)) : QString());
        if (m_freeSpaceAgain) {
            m_freeSpaceAgain = false;
            refreshFreeSpace(); // the folder may have changed meanwhile
        }
    });
}

// ---- jobs ------------------------------------------------------------------------------

void MainWindow::onJobFinished(const QString& id)
{
    auto rec = m_ctx.queue().record(id);
    if (!rec)
        return;
    if (id == m_updateCheckId) {
        onUpdateCheckFinished(*rec);
        return;
    }
    if (id == m_updateDownloadId) {
        onUpdateDownloadFinished(*rec);
        return;
    }
    if (jobs::isSystemKind(rec->kind))
        return;
    // A finished dump check gets the Library's own toast with "Show details" (GitHub #26); a failed one keeps this one.
    if (rec->kind == QLatin1String("tools.dump.check") && rec->state == JobState::Succeeded)
        return;
    const QString kindName = i18n::translate(m_ctx.jobFactory().displayName(rec->kind));
    QList<ToastHost::Action> actions;
    if (rec->state == JobState::Succeeded) {
        const QString out = rec->outcome && !rec->outcome->outputs.isEmpty() ? rec->outcome->outputs.first() : QString();
        if (!out.isEmpty())
            actions << ToastHost::Action{FW_TR("Show in folder"), [out] { openInFileManager(out); }};
        actions << ToastHost::Action{FW_TR("Open queue"), [this, id] { navigate(QStringLiteral("queue"), {{QStringLiteral("jobId"), id}}); }};
        if (rec->kind == QLatin1String("tools.report") && id == m_reportJobId) {
            m_reportJobId.clear();
            // After this signal returns: the queue schedules its next job only
            // once jobFinished has been delivered, and a sheet blocks here.
            const QString issueUrl = rec->outcome ? rec->outcome->details.value(QStringLiteral("issueUrl")).toString(tools::kNewIssueUrl) : tools::kNewIssueUrl;
            QTimer::singleShot(0, this, [this, out, issueUrl] {
                auto* s = new Sheet(this, FW_TR("Problem report ready"), Sheet::Icon::Info);
                s->addText(FW_TR("The report was saved as %1. Attach it to a new GitHub issue and describe what happened.").arg(Sheet::monoSpan(nativePath(out))));
                s->addButton(FW_TR("Close"), Sheet::Role::Safe);
                s->addButton(FW_TR("Show in folder"), Sheet::Role::Safe); // one primary action per sheet
                s->addButton(FW_TR("Open GitHub issue"), Sheet::Role::Primary);
                const int r = s->exec();
                if (r == 1)
                    openInFileManager(out);
                else if (r == 2)
                    QDesktopServices::openUrl(QUrl(issueUrl));
            });
            return;
        }
        const bool warnings = rec->outcome && !rec->outcome->warnings.isEmpty();
        const bool verified = rec->outcome && rec->outcome->verification == Verification::Passed;
        QString title = warnings ? (rec->outcome->warnings.size() == 1 ? FW_TR("%1 done with %2 warning") : FW_TR("%1 done with %2 warnings"))
                                       .arg(kindName)
                                       .arg(rec->outcome->warnings.size())
                                 : verified ? FW_TR("%1 done and verified").arg(kindName) : FW_TR("%1 done").arg(kindName);
        QString body = rec->title;
        if (rec->outcome && !rec->outcome->summary.isEmpty())
            body += QStringLiteral(" · ") + i18n::translate(rec->outcome->summary);
        if (warnings)
            actions.prepend(ToastHost::Action{FW_TR("Show warnings"), [this, id] { navigate(QStringLiteral("logs"), {{QStringLiteral("jobId"), id}, {QStringLiteral("level"), QStringLiteral("warning")}}); }});
        toast(warnings ? Tone::Warn : Tone::Ok, title, body, actions);
        if (m_openFolderWhenDone.remove(id) && !out.isEmpty())
            openInFileManager(out);
    } else if (rec->state == JobState::Failed || rec->state == JobState::Interrupted) {
        actions << ToastHost::Action{FW_TR("Retry"), [this, id] {
                                         if (auto r = m_ctx.queue().retry(id); r.ok())
                                             m_ctx.queue().startNow(r.value());
                                     }};
        actions << ToastHost::Action{FW_TR("Open log"), [this, id] { navigate(QStringLiteral("logs"), {{QStringLiteral("jobId"), id}, {QStringLiteral("level"), QStringLiteral("error")}}); }};
        toast(Tone::Err, FW_TR("%1 failed").arg(kindName), QStringLiteral("%1 · %2").arg(rec->title, rec->error ? rec->error->message : FW_TR("See the log.")), actions);
        m_openFolderWhenDone.remove(id);
    } else {
        m_openFolderWhenDone.remove(id);
    }
    if (m_home)
        m_home->refresh();
}

void MainWindow::onQueueFinished(int succeeded, int failed, int cancelled)
{
    Q_UNUSED(cancelled);
    if (!m_ctx.settings().value(general::keys::kNotifyOnFinish).toBool())
        return;
    if (isActiveWindow())
        return;
    const QString title = failed > 1    ? FW_TR("Queue finished with %1 failures").arg(failed)
                          : failed == 1 ? FW_TR("Queue finished with %1 failure").arg(failed)
                                        : FW_TR("Queue finished");
    const QString body = jobsDoneText(succeeded, failed);
    QApplication::beep();
    if (m_tray) {
        if (!m_tray->isVisible())
            m_tray->show();
        m_tray->showMessage(title, body, failed > 0 ? QSystemTrayIcon::Warning : QSystemTrayIcon::Information, 8000);
    }
}

// Work of the app that is not a job of the queue, and that sleep or a shut
// down would cut off half-way: a Backport run or restore rewrites a game
// folder, a PS5 connect tool writes files on the console or beside the app.
// What the toast says about it (English, for the log), or "" when none runs.
QString MainWindow::workOutsideTheQueue() const
{
    if (backportBusy())
        return FW_TR_NOOP("A backport run or restore is in progress.");
    const auto tools = findChildren<pages::ConsoleToolTab*>();
    if (std::any_of(tools.begin(), tools.end(), [](const pages::ConsoleToolTab* t) { return t->isBusy(); }))
        return FW_TR_NOOP("PS5 connect is still at work.");
    return {};
}

bool MainWindow::workBlocksSessionEnd() const
{
    return m_ctx.queue().isBusy() || !workOutsideTheQueue().isEmpty();
}

bool MainWindow::sessionEndMustWait()
{
    const bool busy = workBlocksSessionEnd();
    if (busy) {
        launcher::setShutdownBlockReason(this, FW_TR("exFAT Image Builder is still at work (a job, a backport run or a PS5 tool). "
                                                     "Ending now can leave its output half written."));
        if (!m_shutdownBlocked)
            Log(QStringLiteral("app")).warn(QStringLiteral("Windows is ending the session while the app is at work: refused. %1")
                                                .arg(m_ctx.queue().isBusy() ? QStringLiteral("Jobs are running.") : workOutsideTheQueue()));
    } else if (m_shutdownBlocked) {
        launcher::setShutdownBlockReason(this, {});
    }
    m_shutdownBlocked = busy;
    return busy;
}

// The countdown does not block: it is shown and answered through
// Sheet::finished(), so the queue's signal that led here returns at once and
// nothing waits in a nested event loop. One countdown at a time: a newer run
// replaces it (the old one ends as cancelled, its timer with it). It stays
// above every other sheet and toast, Esc cancels it wherever the keyboard
// focus is, and Cancel (not the action) is its default button.
void MainWindow::onActionDue(power::Action action, int delaySeconds, int succeeded, int failed)
{
    if (action == power::Action::None)
        return;
    if (m_countdown)
        m_countdown->close(0);
    const PowerTexts texts = powerTexts(action);
    // Not under work outside the queue: no countdown for an action that
    // could not run when it ends.
    if (const QString busy = workOutsideTheQueue(); !busy.isEmpty()) {
        Log(QStringLiteral("power")).info(QStringLiteral("After-queue action not run (%1): %2").arg(power::actionLabel(action), busy));
        toast(Tone::Info, texts.failed, i18n::translate(busy));
        return;
    }
    auto* s = new Sheet(this, texts.countdown.arg(delaySeconds), Sheet::Icon::Warning);
    s->setObjectName(QStringLiteral("power-countdown"));
    s->setKeepOnTop(true);
    const QString finished = failed > 0 ? (succeeded == 1 ? FW_TR("The queue finished: %1 job done, %2 failed.") : FW_TR("The queue finished: %1 jobs done, %2 failed."))
                                              .arg(succeeded)
                                              .arg(failed)
                                        : (succeeded == 1 ? FW_TR("The queue finished: %1 job done.") : FW_TR("The queue finished: %1 jobs done.")).arg(succeeded);
    s->addText(finished + u' ' + texts.warning);
    s->addText(FW_TR("You can choose what happens after each run on the Queue page, under When the queue finishes."));
    s->addButton(FW_TR("Cancel"), Sheet::Role::Safe);
    s->addButton(texts.now, Sheet::Role::Destructive); // the default (Enter) stays Cancel
    auto* esc = new QShortcut(QKeySequence(Qt::Key_Escape), s);
    esc->setContext(Qt::WindowShortcut); // also with the focus on a field under the sheet
    connect(esc, &QShortcut::activated, s, [s] { s->close(0); });
    auto* timer = new QTimer(s);
    auto remaining = std::make_shared<int>(delaySeconds);
    auto held = std::make_shared<bool>(false);
    connect(timer, &QTimer::timeout, s, [s, timer, remaining, held, delaySeconds, texts] {
        // A window that takes the input from this one (a Browse… dialog, a
        // message box) leaves Cancel and Esc out of reach, while timers still
        // run: the countdown waits for it, and once it can be answered again
        // it gives at least the time of the shortest countdown there is.
        // (A native dialog is in Qt's list of modal windows too.)
        if (QWindow* modal = QGuiApplication::modalWindow(); modal && modal != s->window()->windowHandle()) {
            *held = true;
            return;
        }
        if (*held) {
            *held = false;
            *remaining = std::max(*remaining, std::min(delaySeconds, kShortestCountdown));
            s->setTitle(texts.countdown.arg(*remaining));
            return;
        }
        if (--*remaining <= 0) {
            timer->stop();
            s->close(1);
            return;
        }
        s->setTitle(texts.countdown.arg(*remaining));
    });
    connect(s, &Sheet::finished, this, [this, s, timer, esc, action, texts](int r) {
        timer->stop();
        esc->setEnabled(false); // a sheet that fades away keeps no Esc of its own
        if (m_countdown == s)
            m_countdown = nullptr;
        if (r != 1) {
            Log(QStringLiteral("power")).info(QStringLiteral("After-queue action cancelled: %1").arg(power::actionLabel(action)));
            return;
        }
        // After the sheet has gone: Windows may suspend the computer inside perform().
        QTimer::singleShot(0, this, [this, action, texts] {
            // Changed meanwhile, or the queue is at work again: not now.
            // (dueAction(): with "Only after this run" the setting already
            // reads "Do nothing" while this run's countdown is still due.)
            if (m_watcher->dueAction() != action) {
                Log(QStringLiteral("power")).info(QStringLiteral("After-queue action not run: the setting changed during the countdown"));
                return;
            }
            const auto records = m_ctx.queue().records();
            if (std::any_of(records.begin(), records.end(), [](const JobRecord& r) { return r.isActive() && !r.runsWhileHeld; })) {
                toast(Tone::Info, texts.failed, FW_TR("A job is running again."));
                return;
            }
            // Started during the countdown.
            if (const QString busy = workOutsideTheQueue(); !busy.isEmpty()) {
                Log(QStringLiteral("power")).info(QStringLiteral("After-queue action not run (%1): %2").arg(power::actionLabel(action), busy));
                toast(Tone::Info, texts.failed, i18n::translate(busy));
                return;
            }
            auto st = power::perform(action);
            if (!st.ok())
                toast(Tone::Err, texts.failed, st.error().message);
        });
    });
    m_countdown = s;
    // In front, so it is seen and can be answered with one click: an open
    // menu closes, a minimised window comes back.
    for (int guard = 0; guard < 16 && QApplication::activePopupWidget(); ++guard)
        QApplication::activePopupWidget()->close();
    if (isMinimized())
        setWindowState((windowState() & ~Qt::WindowMinimized) | Qt::WindowActive);
    if (!isActiveWindow()) {
        raise();
        activateWindow();
        QApplication::alert(this); // Windows may keep another program in front: the taskbar button flashes
    }
    s->open();
    timer->start(1000);
}

// ---- updates --------------------------------------------------------------------------
//
// A release is the program file itself. The app finds it, can download and
// check it, and then tells the user where it is: it never runs the downloaded
// file, never closes for it and never replaces the running program.

namespace {

// The release page as the check reported it: a web address or nothing.
QUrl releasePageOf(const QJsonObject& release)
{
    const QUrl url(release.value(QStringLiteral("pageUrl")).toString(), QUrl::StrictMode);
    return url.isValid() && url.scheme() == QLatin1String("https") && !url.host().isEmpty() ? url : QUrl();
}

} // namespace

void MainWindow::checkForUpdates(bool silent, const QString& apiUrl)
{
    // Automated tests and CI runs set FW_OFFLINE so nothing contacts GitHub.
    if (silent && qEnvironmentVariableIsSet("FW_OFFLINE"))
        return;
    // One check at a time, and never over a download.
    if (m_updateState == UpdateState::Checking || m_updateState == UpdateState::Downloading)
        return;
    auto r = jobs::submitUpdateCheck(m_ctx, apiUrl);
    if (!r.ok()) {
        if (!silent)
            toast(Tone::Warn, FW_TR("Update check not available"), r.error().message);
        return;
    }
    m_updateCheckId = r.value(); // runs even while the queue is paused (Job::runsWhileHeld)
    m_updateState = UpdateState::Checking;
    if (!silent)
        m_aboutPage->setUpdateStatus(FW_TR("Checking…"), Tone::Info);
}

void MainWindow::onUpdateCheckFinished(const JobRecord& rec)
{
    m_updateCheckId.clear();
    if (rec.state != JobState::Succeeded || !rec.outcome) {
        // What the last good answer said still holds: its banner stays usable.
        m_updateState = !m_downloadedUpdate.isEmpty()                         ? UpdateState::Downloaded
                        : m_release.value(QStringLiteral("newer")).toBool() ? UpdateState::Available
                                                                              : UpdateState::Idle;
        m_aboutPage->setUpdateStatus(FW_TR("Check failed"), Tone::Warn);
        return;
    }
    const QString downloadedVersion = m_downloadedUpdate.isEmpty() ? QString() : m_release.value(QStringLiteral("version")).toString();
    m_release = rec.outcome->details;
    if (!m_release.value(QStringLiteral("newer")).toBool()) {
        m_updateState = UpdateState::UpToDate;
        m_downloadedUpdate.clear();
        setUpdateBanner(nullptr);
        m_aboutPage->setUpdateStatus(FW_TR("Up to date"), Tone::Ok);
        m_aboutPage->setUpdateAction({}, {});
        return;
    }
    // The same release as the file that is already here: nothing to fetch again.
    if (downloadedVersion == m_release.value(QStringLiteral("version")).toString() && QFileInfo(m_downloadedUpdate).isFile()) {
        m_updateState = UpdateState::Downloaded;
        showUpdateDownloaded();
        return;
    }
    // Downloaded and verified in an earlier session, and unchanged since.
    if (const QString kept = rememberedDownloadedUpdate(m_release.value(QStringLiteral("version")).toString()); !kept.isEmpty()) {
        m_downloadedUpdate = kept;
        m_updateState = UpdateState::Downloaded;
        showUpdateDownloaded();
        return;
    }
    m_downloadedUpdate.clear();
    m_updateState = UpdateState::Available;
    showUpdateAvailable();
}

// One update banner at a time: `bar` takes the place of the one shown (null: none).
void MainWindow::setUpdateBanner(InfoBar* bar)
{
    if (m_updateBanner) {
        m_updateBanner->hide();
        emit m_updateBanner->dismissed(); // the banner area closes when nothing else is in it
        m_updateBanner->deleteLater();
    }
    m_updateBanner = bar;
    if (!bar)
        return;
    bar->setObjectName(QStringLiteral("update-banner"));
    bar->setDismissable(true);
    showBanner(bar);
}

// State Available: the banner and the About page offer the one thing that can
// be done with this release (download it, or open its page).
void MainWindow::showUpdateAvailable()
{
    const QString version = m_release.value(QStringLiteral("version")).toString();
    const bool canDownload = m_release.value(QStringLiteral("canDownload")).toBool();
    const QUrl page = releasePageOf(m_release);
    m_aboutPage->setUpdateStatus(FW_TR("Version %1 available").arg(version), Tone::Info);
    auto* bar = new InfoBar(Tone::Info, this);
    bar->setTitle(FW_TR("Version %1 is available").arg(version));
    if (canDownload) {
        bar->setMessage(FW_TR("The download is checked against its SHA-256. Nothing is installed: you replace the program file yourself."));
        if (page.isValid()) {
            auto* notes = bar->addLink(FW_TR("What's new"));
            connect(notes, &Link::activated, this, [page] { QDesktopServices::openUrl(page); });
        }
        auto* get = bar->addLink(FW_TR("Download"));
        connect(get, &Link::activated, this, &MainWindow::runUpdateAction);
        m_aboutPage->setUpdateAction(FW_TR("Download"), FW_TR("Downloads version %1 and checks it against its SHA-256").arg(version));
    } else {
        const QString note = m_release.value(QStringLiteral("note")).toString();
        // The note is English data from connect/update: translated where shown.
        bar->setMessage(note.isEmpty() ? FW_TR("This release has no download the app can check itself. Get it from the release page.") : i18n::translate(note));
        if (page.isValid()) {
            auto* open = bar->addLink(FW_TR("Open the release page"));
            connect(open, &Link::activated, this, &MainWindow::runUpdateAction);
            m_aboutPage->setUpdateAction(FW_TR("Open the release page"), page.toString());
        } else {
            m_aboutPage->setUpdateAction({}, {});
        }
    }
    setUpdateBanner(bar);
}

// State Downloaded: where the verified file is and what to do with it.
void MainWindow::showUpdateDownloaded()
{
    const QString version = m_release.value(QStringLiteral("version")).toString();
    m_aboutPage->setUpdateStatus(FW_TR("Version %1 downloaded").arg(version), Tone::Ok);
    m_aboutPage->setUpdateAction(FW_TR("Show in folder"), nativePath(m_downloadedUpdate));
    auto* bar = new InfoBar(Tone::Ok, this);
    bar->setTitle(FW_TR("Version %1 downloaded and verified").arg(version));
#if defined(Q_OS_WIN)
    bar->setMessage(FW_TR("To update, close the app and replace your exFAT Image Builder.exe with the downloaded file (%1).")
                        .arg(QFileInfo(m_downloadedUpdate).fileName()));
#elif defined(Q_OS_MACOS)
    if (m_downloadedUpdate.endsWith(QStringLiteral(".zip"), Qt::CaseInsensitive))
        bar->setMessage(FW_TR("To update, close the app, unzip the downloaded file (%1) and replace your exFAT Image Builder folder with the one inside, keeping the app and its tools folder together.")
                            .arg(QFileInfo(m_downloadedUpdate).fileName()));
    else
        bar->setMessage(FW_TR("To update, close the app, open the downloaded disk image (%1) and drag exFAT Image Builder into Applications, replacing the old copy.")
                            .arg(QFileInfo(m_downloadedUpdate).fileName()));
#else
    bar->setMessage(FW_TR("To update, close the app and replace your exFAT Image Builder AppImage with the downloaded file (%1). Keep it executable (chmod +x).")
                        .arg(QFileInfo(m_downloadedUpdate).fileName()));
#endif
    bar->setToolTip(plainTip(nativePath(m_downloadedUpdate)));
    auto* show = bar->addLink(FW_TR("Show in folder"));
    connect(show, &Link::activated, this, &MainWindow::runUpdateAction);
    setUpdateBanner(bar);
}

// The one action the current state offers (the banner's link and the About
// page's button both end here).
void MainWindow::runUpdateAction()
{
    switch (m_updateState) {
    case UpdateState::Available: {
        if (!m_release.value(QStringLiteral("canDownload")).toBool()) {
            if (const QUrl page = releasePageOf(m_release); page.isValid())
                QDesktopServices::openUrl(page);
            return;
        }
        auto r = jobs::submitUpdateDownload(m_ctx, m_release);
        if (!r.ok()) {
            // Refused (not newer, not a GitHub release address, …): still Available.
            toast(Tone::Err, FW_TR("Download not started"), r.error().message);
            return;
        }
        m_updateDownloadId = r.value();
        m_updateState = UpdateState::Downloading;
        m_aboutPage->setUpdateStatus(FW_TR("Downloading version %1…").arg(m_release.value(QStringLiteral("version")).toString()), Tone::Info);
        toast(Tone::Info, FW_TR("Downloading the update"),
              FW_TR("You can keep working. The file is checked when the download ends; nothing is started or replaced."));
        return;
    }
    case UpdateState::Downloading:
        toast(Tone::Info, FW_TR("Already downloading"), FW_TR("The file is checked when the download ends."));
        return;
    case UpdateState::Downloaded:
        if (!openInFileManager(m_downloadedUpdate))
            toast(Tone::Warn, FW_TR("The downloaded file is gone"), nativePath(m_downloadedUpdate));
        return;
    case UpdateState::Idle:
    case UpdateState::Checking:
    case UpdateState::UpToDate:
        return;
    }
}

void MainWindow::onUpdateDownloadFinished(const JobRecord& rec)
{
    m_updateDownloadId.clear();
    if (rec.state != JobState::Succeeded || !rec.outcome || rec.outcome->outputs.isEmpty()) {
        m_updateState = UpdateState::Available; // Download can be tried again
        m_aboutPage->setUpdateStatus(FW_TR("Version %1 available").arg(m_release.value(QStringLiteral("version")).toString()), Tone::Info);
        if (rec.state == JobState::Cancelled)
            toast(Tone::Info, FW_TR("Update download cancelled"), FW_TR("Nothing was kept."));
        else
            toast(Tone::Err, FW_TR("Update download failed"), rec.error ? rec.error->message : FW_TR("The downloaded file could not be verified."));
        return;
    }
    m_downloadedUpdate = rec.outcome->outputs.first();
    m_updateState = UpdateState::Downloaded;
    rememberDownloadedUpdate(m_release.value(QStringLiteral("version")).toString(), m_downloadedUpdate);
    showUpdateDownloaded();
}

// The verified download is remembered across restarts (version, path, size
// and time of the file as it was verified): the next check for the same
// release offers it again instead of downloading it once more. A file that
// changed since (other size or time) is not taken for the verified one.
void MainWindow::rememberDownloadedUpdate(const QString& version, const QString& path)
{
    QSettings qs;
    const QFileInfo fi(path);
    qs.setValue(QStringLiteral("update/downloadedVersion"), version);
    qs.setValue(QStringLiteral("update/downloadedPath"), fi.absoluteFilePath());
    qs.setValue(QStringLiteral("update/downloadedSize"), fi.size());
    qs.setValue(QStringLiteral("update/downloadedTime"), fi.lastModified().toMSecsSinceEpoch());
}

QString MainWindow::rememberedDownloadedUpdate(const QString& version) const
{
    QSettings qs;
    if (version.isEmpty() || qs.value(QStringLiteral("update/downloadedVersion")).toString() != version)
        return {};
    const QFileInfo fi(qs.value(QStringLiteral("update/downloadedPath")).toString());
    if (!fi.isFile() || fi.size() != qs.value(QStringLiteral("update/downloadedSize")).toLongLong()
        || fi.lastModified().toMSecsSinceEpoch() != qs.value(QStringLiteral("update/downloadedTime")).toLongLong())
        return {};
    return fi.absoluteFilePath();
}

// ---- crash files and problem reports -------------------------------------------------------

void MainWindow::checkCrashFiles()
{
    const QString dir = QDir(Paths::logsDir()).filePath(QStringLiteral("crashes"));
    const QStringList files = crash::previousCrashFiles(dir);
    if (files.isEmpty())
        return;
    QSettings qs;
    const QString newest = files.first();
    if (qs.value(QStringLiteral("crash/lastAcknowledged")).toString() == newest)
        return;
    auto* bar = new InfoBar(Tone::Warn, this);
    bar->setDismissable(true);
    bar->setTitle(FW_TR("The app closed unexpectedly last time"));
    bar->setMessage(FW_TR("A crash report was saved. Sending a problem report helps fix it; it contains logs and the crash report (text), never your games."));
    auto* report = bar->addLink(FW_TR("Create a problem report"));
    connect(report, &Link::activated, this, [this, bar = QPointer<InfoBar>(bar)] {
        // The banner goes when the report is on its way; Cancel in the sheet leaves it.
        if (reportProblem() && bar) {
            bar->hide();
            emit bar->dismissed(); // records the crash as acknowledged
        }
    });
    connect(bar, &InfoBar::dismissed, this, [newest] { QSettings().setValue(QStringLiteral("crash/lastAcknowledged"), newest); });
    showBanner(bar);
}

bool MainWindow::reportProblem()
{
    // The newest crash reports go in as text. The memory dump of a crash never
    // does: it can hold passcodes and paths that cannot be masked.
    const QStringList crashFiles = crash::previousCrashFiles(QDir(Paths::logsDir()).filePath(QStringLiteral("crashes")));
    const bool crashed = !crashFiles.isEmpty();
    auto* s = new Sheet(this, FW_TR("Report a problem"), Sheet::Icon::Info, size::dialogWide);
    s->addText(crashed ? FW_TR("A ZIP is written to your Desktop with: the app's log files, the settings, queue and history files, the dependency statuses and a system summary, "
                               "and the newest crash reports (text). It never contains game files. Attach it to a GitHub issue afterwards.")
                       : FW_TR("A ZIP is written to your Desktop with: the app's log files, the settings, queue and history files, the dependency statuses and a system summary. "
                               "It never contains game files. Attach it to a GitHub issue afterwards."));
    auto* redact = s->addCheckbox(FW_TR("Hide my user name in paths"));
    redact->setChecked(m_ctx.settings().value(tools::keys::kRedactReports).toBool());
    const bool available = jobs::isAvailable(m_ctx, QStringLiteral("tools.report"));
    if (!available)
        s->body()->addWidget(new UnavailableState(FW_TR("The problem report"), QStringLiteral("tools.report"), s));
    s->addButton(FW_TR("Cancel"), Sheet::Role::Safe);
    auto* create = s->addButton(FW_TR("Create report"), Sheet::Role::Primary);
    create->setEnabled(available);
    if (s->exec() != 1)
        return false;
    (void)m_ctx.settings().setValue(tools::keys::kRedactReports, redact->isChecked());
    QJsonArray deps;
    for (const auto& d : m_ctx.dependencies().lastAll())
        deps.append(d.toJson());
    QJsonObject diagnostics{{QStringLiteral("version"), QString::fromLatin1(build::kVersion)},
                            {QStringLiteral("dependencies"), deps},
                            {QStringLiteral("jobKinds"), QJsonArray::fromStringList(m_ctx.jobFactory().kinds())},
                            {QStringLiteral("settingsCount"), int(m_ctx.schema().all().size())}};
    const QString desktop = QStandardPaths::writableLocation(QStandardPaths::DesktopLocation);
    auto r = jobs::submitProblemReport(m_ctx, desktop.isEmpty() ? QDir::homePath() : desktop, diagnostics, jobs::newestCrashFiles(crashFiles));
    if (!r.ok()) {
        toast(Tone::Err, FW_TR("Report not created"), r.error().message);
        return false;
    }
    m_reportJobId = r.value();
    toast(Tone::Info, FW_TR("Creating the problem report"), FW_TR("It appears on the Desktop in a moment."));
    return true;
}

void MainWindow::showShortcuts()
{
    auto* s = new Sheet(this, FW_TR("Keyboard shortcuts"), Sheet::Icon::None, size::dialogWide);
    auto* grid = new QGridLayout;
    grid->setHorizontalSpacing(space::lg);
    grid->setVerticalSpacing(space::sm);
    int row = 0;
    for (const auto& sc : pages::shortcutTable()) {
        grid->addWidget(label(sc.keys, TextStyle::Mono, color::fg_0, s), row, 0, Qt::AlignTop);
        auto* a = label(i18n::translate(sc.action), TextStyle::Body, color::fg_2, s);
        a->setWordWrap(true);
        grid->addWidget(a, row, 1);
        ++row;
    }
    grid->setColumnStretch(1, 1);
    s->body()->addLayout(grid);
    s->addButton(FW_TR("Close"), Sheet::Role::Close); // an information sheet: no primary action
    s->exec();
}

// ---- window state ------------------------------------------------------------------------

void MainWindow::restoreWindowState()
{
    QSettings qs;
    const QByteArray geo = qs.value(QStringLiteral("window/geometry")).toByteArray();
    if (!geo.isEmpty()) {
        restoreGeometry(geo);
    } else {
        // First run: the designed size, or what the screen has room for (a 1366 × 768 display has less).
        QSize first(1440, 920);
        if (const QScreen* s = screen() ? screen() : QGuiApplication::primaryScreen()) {
            const QSize room = s->availableGeometry().size() - QSize(16, 40); // the frame and title bar
            first = first.boundedTo(room).expandedTo(minimumSize());
        }
        resize(first);
    }
    m_userCompact = qs.value(QStringLiteral("window/sidebarCompact"), false).toBool();
    setSidebarCompact(m_userCompact);
    const QString last = qs.value(QStringLiteral("window/lastPage"), QStringLiteral("home")).toString();
    navigate(m_pages.contains(last) ? last : QStringLiteral("home"));
}

void MainWindow::saveWindowState()
{
    QSettings qs;
    qs.setValue(QStringLiteral("window/geometry"), saveGeometry());
    qs.setValue(QStringLiteral("window/sidebarCompact"), m_userCompact);
    qs.setValue(QStringLiteral("window/lastPage"), currentPage());
}

void MainWindow::keyPressEvent(QKeyEvent* event)
{
    if (event->key() == Qt::Key_Escape && Sheet::openCount() == 0) {
        // The user's own running job (never an update check or a problem report).
        for (int r = 0; r < m_queueModel->rowCount(); ++r)
            if (const JobRecord* rec = m_queueModel->recordAt(r);
                rec && !jobs::isSystemKind(rec->kind) && (rec->state == JobState::Running || rec->state == JobState::Paused)) {
                m_queuePage->cancelWithConfirm(rec->id); // a Cancelling job is already on its way out
                return;
            }
    }
    QMainWindow::keyPressEvent(event);
}

void MainWindow::resizeEvent(QResizeEvent* event)
{
    QMainWindow::resizeEvent(event);
    // In a narrow window the 244 px sidebar takes what the page needs (the
    // caption wraps, the dock folds under the form): it shows its rail until
    // the window is wide again, then what the user chose.
    const bool narrow = width() < size::sidebarFoldBelow;
    if (narrow == m_narrow)
        return;
    m_narrow = narrow;
    setSidebarCompact(narrow || m_userCompact);
}

void MainWindow::closeEvent(QCloseEvent* event)
{
    // Closing the window during the end-of-queue countdown is an answer too:
    // the action is cancelled and the window closes as it would otherwise.
    if (m_countdown && !m_closeInProgress)
        m_countdown->close(0);
    // A question is still open (answer it first), or this function is already
    // waiting for the backport engine below: a second close request starts nothing.
    if (m_closeInProgress || Sheet::openCount() > 0) {
        event->ignore();
        return;
    }
    m_backportCutOff = false; // asked again on each close
    // Edits that exist only in this window.
    for (const QString& key : m_order) {
        pages::Page* page = m_pages.value(key);
        const QString unsaved = page ? page->unsavedChanges() : QString();
        if (unsaved.isEmpty())
            continue;
        const bool discard = Sheet::confirm(this, FW_TR("Close without saving?"),
                                            FW_TR("On %1, %2. Closing the app discards this.").arg(page->title(), unsaved),
                                            FW_TR("Keep editing"), FW_TR("Close anyway"), true, Sheet::Icon::Warning);
        if (!discard) {
            event->ignore();
            navigate(key);
            return;
        }
    }
    if (!stopBackportForClose()) {
        event->ignore();
        return;
    }
    if (!finishPs5ToolsForClose()) {
        event->ignore();
        return;
    }
    if (m_ctx.queue().isBusy() && m_ctx.settings().value(general::keys::kConfirmOnClose).toBool()) {
        // Stopped jobs are listed again at the next start only when the queue is restored.
        const bool restored = m_ctx.settings().value(general::keys::kRestoreQueue).toBool();
        const bool stop = Sheet::confirm(this, FW_TR("Stop the running jobs?"),
                                         restored ? FW_TR("Jobs are still running. Closing stops them; partial output is removed and they come back as Interrupted so you can retry.")
                                                  : FW_TR("Jobs are still running. Closing stops them and removes their partial output; start them again afterwards."),
                                         FW_TR("Keep running"), FW_TR("Close and stop"), true, Sheet::Icon::Warning);
        if (!stop) {
            event->ignore();
            return;
        }
    } else if (m_ctx.settings().value(general::keys::kConfirmOnClose).toBool()) {
        if (const QString waiting = waitingWorkLostByClosing(); !waiting.isEmpty()
            && !Sheet::confirm(this, FW_TR("Close with jobs waiting?"), waiting, FW_TR("Keep open"), FW_TR("Close anyway"), false, Sheet::Icon::Warning)) {
            event->ignore();
            return;
        }
    }
    // The questions above run nested event loops: a backport run can have
    // started meanwhile (its destination checks ended while a sheet was open).
    if (!stopBackportForClose()) {
        event->ignore();
        return;
    }
    saveWindowState();
    m_closeAccepted = true;
    event->accept();
}

// Nothing runs, but something was going to: what closing the app now undoes. "" = nothing.
QString MainWindow::waitingWorkLostByClosing() const
{
    int waiting = 0, retries = 0;
    for (const JobRecord& r : m_ctx.queue().records())
        if (r.state == JobState::Queued && !jobs::isSystemKind(r.kind)) {
            ++waiting;
            retries += r.isWaitingToRetry() ? 1 : 0;
        }
    if (waiting == 0)
        return {};
    if (!m_ctx.settings().value(general::keys::kRestoreQueue).toBool())
        return waiting == 1 ? FW_TR("%1 job is waiting. The queue is not kept when the app closes (Settings › General), so it would be gone.").arg(waiting)
                            : FW_TR("%1 jobs are waiting. The queue is not kept when the app closes (Settings › General), so they would be gone.").arg(waiting);
    if (m_ctx.queueSchedule().isArmed())
        return FW_TR("The waiting jobs are set to start at %1. The app must stay open for that; closed, they wait for Start queue the next time you open it.")
            .arg(QLocale().toString(m_ctx.queueSchedule().time().time(), QLocale::ShortFormat));
    if (retries > 0)
        return FW_TR("A job that failed is about to be tried again. The app must stay open for that; closed, it waits for Start queue the next time you open it.");
    return {};
}

// ---- closing: work outside the queue ---------------------------------------------------------

bool MainWindow::backportBusy() const
{
    if (m_backportHooks.busy)
        return m_backportHooks.busy();
    auto* bp = qobject_cast<pages::BackportPage*>(m_pages.value(QStringLiteral("backport")));
    return bp && bp->isBusy();
}

bool MainWindow::backportRestoring() const
{
    if (m_backportHooks.restoring)
        return m_backportHooks.restoring();
    auto* bp = qobject_cast<pages::BackportPage*>(m_pages.value(QStringLiteral("backport")));
    return bp && bp->isRestoring();
}

void MainWindow::backportCancelAndWait(int ms)
{
    if (m_backportHooks.cancelAndWait) {
        m_backportHooks.cancelAndWait(ms);
        return;
    }
    if (auto* bp = qobject_cast<pages::BackportPage*>(m_pages.value(QStringLiteral("backport"))))
        bp->cancelAndWait(ms);
}

void MainWindow::setBackportHooksForTests(BackportHooks hooks, int closeWaitMs)
{
    m_backportHooks = std::move(hooks);
    if (closeWaitMs > 0)
        m_backportCloseWaitMs = closeWaitMs;
}

// A backport run or restore in progress (the PS5 Backport engine runs it).
// A run is cancelled at its next safe point (an apply in progress is rolled
// back from the verified backup first); a restore cannot be cancelled and is
// waited for, however long it takes. A run that has not stopped when the wait
// is over is not taken for stopped: the user keeps waiting or closes anyway.
// False: the window stays open.
bool MainWindow::stopBackportForClose()
{
    // The user chose "Close anyway" in this close: not asked a second time.
    if (m_backportCutOff || !backportBusy())
        return true;
    const bool restoring = backportRestoring();
    const bool go = restoring
        ? Sheet::confirm(this, FW_TR("A restore is finishing"),
                         FW_TR("The game's original files are being put back. This cannot be stopped half-way; the app closes when it is done."),
                         FW_TR("Keep the app open"), FW_TR("Close when done"), false, Sheet::Icon::Info)
        : Sheet::confirm(this, FW_TR("Cancel the backport run?"),
                         FW_TR("A backport run is in progress. Cancel it and close?\n\nAn apply in progress is rolled back from the verified backup first."),
                         FW_TR("Keep running"), FW_TR("Cancel and close"), true, Sheet::Icon::Warning);
    if (!go)
        return false;
    for (;;) {
        // The wait runs the event loop: nothing in the window may be used meanwhile.
        m_closeInProgress = true;
        centralWidget()->setEnabled(false);
        m_status->setContext(restoring ? FW_TR("A restore is finishing; the app closes when it is done…")
                                       : FW_TR("Stopping the backport run…"));
        backportCancelAndWait(restoring ? std::numeric_limits<int>::max() : m_backportCloseWaitMs);
        centralWidget()->setEnabled(true);
        m_closeInProgress = false;
        if (!backportBusy())
            return true;
        const bool cutOff = Sheet::confirm(this, FW_TR("The backport run has not stopped yet"),
                                           FW_TR("The engine is still rolling back or finishing its current step. Closing now cuts it off "
                                                 "and can leave the game folder half restored."),
                                           FW_TR("Keep waiting"), FW_TR("Close anyway"), true, Sheet::Icon::Warning);
        if (cutOff) {
            Log(QStringLiteral("backport")).warn(QStringLiteral("Closed while the backport run had not stopped yet (the user chose Close anyway)."));
            m_backportCutOff = true;
            return true;
        }
    }
}

// A PS5 connect tool writing to the console or to this PC (a multi-file
// change, a rename, a package install): closing stops it between two steps.
// The user keeps the app open, or the app closes once the work is done
// (cancelled after m_ps5CloseWaitMs). False: the window stays open.
bool MainWindow::finishPs5ToolsForClose()
{
    const auto busyTools = [this] {
        QList<pages::ConsoleToolTab*> busy;
        for (auto* t : findChildren<pages::ConsoleToolTab*>())
            if (t->isBusy())
                busy << t;
        return busy;
    };
    if (busyTools().isEmpty())
        return true;
    auto* s = new Sheet(this, FW_TR("PS5 connect is still at work"), Sheet::Icon::Warning);
    s->setObjectName(QStringLiteral("close-ps5-busy"));
    s->addText(FW_TR("A PS5 tool is still writing to the console or to this PC. Closing now stops it between two steps and can leave "
                     "the change half made."));
    s->addButton(FW_TR("Keep the app open"), Sheet::Role::Safe);
    s->addButton(FW_TR("Close when it is done"), Sheet::Role::Primary);
    if (s->exec() != 1)
        return false;
    m_closeInProgress = true;
    centralWidget()->setEnabled(false);
    m_status->setContext(FW_TR("Waiting for PS5 connect to finish…"));
    QElapsedTimer waited;
    waited.start();
    while (!busyTools().isEmpty() && waited.elapsed() < m_ps5CloseWaitMs)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
    const auto still = busyTools();
    for (auto* t : still)
        t->cancelWork();
    if (!still.isEmpty())
        Log(QStringLiteral("ps5")).warn(QStringLiteral("Closed while a PS5 connect tool was still at work: it was stopped after %1 s.")
                                            .arg(m_ps5CloseWaitMs / 1000));
    centralWidget()->setEnabled(true);
    m_closeInProgress = false;
    return true;
}

// ---- drag and drop -------------------------------------------------------------------------

namespace {

// The page that opens what the page in front does not take itself: "build",
// "extract" (Image tools) or "" (nothing to do with it).
QString dropPageFor(const QList<QUrl>& urls)
{
    if (urls.isEmpty())
        return {};
    const QFileInfo fi(urls.first().toLocalFile());
    if (fi.isDir() || archive::isArchiveSource(fi.absoluteFilePath())) // a game folder, or an archived dump: Build takes both
        return QStringLiteral("build");
    if (!jobs::imageKindForFile(fi.absoluteFilePath(), QStringLiteral("verify")).isEmpty())
        return QStringLiteral("extract");
    return {};
}

// While a drag is over the window, the sidebar item of the page a drop would
// open is marked ("" clears the mark).
void markDropTarget(ui::Sidebar* sidebar, const QString& page)
{
    const QString key = page == QLatin1String("extract") ? QStringLiteral("imagetools") : page; // navigate()'s own alias
    for (const QString& k : sidebar->keys())
        if (ui::NavItem* item = sidebar->item(k))
            item->setDropTarget(!key.isEmpty() && k == key);
}

} // namespace

void MainWindow::dragEnterEvent(QDragEnterEvent* event)
{
    if (!event->mimeData()->hasUrls() || Sheet::openCount() > 0)
        return;
    event->acceptProposedAction();
    const auto urls = event->mimeData()->urls();
    pages::Page* p = currentPageWidget();
    const bool here = p && p->acceptsDrop(urls);
    if (p)
        p->setDragHighlight(here);
    // The page in front shows its own drop zone; otherwise the sidebar shows where the drop goes.
    markDropTarget(m_sidebar, here ? QString() : dropPageFor(urls));
}

void MainWindow::dragMoveEvent(QDragMoveEvent* event)
{
    if (event->mimeData()->hasUrls())
        event->acceptProposedAction();
}

void MainWindow::dragLeaveEvent(QDragLeaveEvent*)
{
    if (auto* p = currentPageWidget())
        p->setDragHighlight(false);
    markDropTarget(m_sidebar, {});
}

void MainWindow::dropEvent(QDropEvent* event)
{
    const auto urls = event->mimeData()->urls();
    if (auto* p = currentPageWidget())
        p->setDragHighlight(false);
    markDropTarget(m_sidebar, {});
    if (urls.isEmpty() || Sheet::openCount() > 0)
        return;
    pages::Page* p = currentPageWidget();
    if (p && p->acceptsDrop(urls)) {
        p->dropUrls(urls);
    } else {
        const QString page = dropPageFor(urls);
        if (page.isEmpty())
            toast(Tone::Warn, FW_TR("Nothing to do with that file"), FW_TR("Drop a game folder, an image or a package."));
        else
            navigate(page, {{QStringLiteral("source"), QFileInfo(urls.first().toLocalFile()).absoluteFilePath()}});
    }
    event->acceptProposedAction();
}

// ---- screenshots ---------------------------------------------------------------------------

namespace {

// Screenshot mode: a path under this account's home folder is shown under a
// specimen account, so no real user name ends up in pictures meant for the
// README, release notes or CI ("C:\Users\you\…", as on Settings › Storage).
QString specimenText(QString text)
{
    const QString home = QDir::cleanPath(QDir::homePath()); // "C:/Users/<name>"
    const qsizetype cut = home.lastIndexOf(u'/');
    if (cut <= 0 || cut + 1 >= home.size())
        return text;
    const QString specimen = home.left(cut + 1) + QStringLiteral("you");
    text.replace(home, specimen, Qt::CaseInsensitive);
    text.replace(QDir::toNativeSeparators(home), QDir::toNativeSeparators(specimen), Qt::CaseInsensitive);
    return text;
}

// Every text in the window that names a path under the home folder, as specimenText() says.
// No signal goes out: nothing reacts to these texts as to an edit.
void showSpecimenPaths(QWidget* root)
{
    const QString home = QDir::cleanPath(QDir::homePath());
    auto mentions = [&home](const QString& t) {
        return t.contains(home, Qt::CaseInsensitive) || t.contains(QDir::toNativeSeparators(home), Qt::CaseInsensitive);
    };
    for (QLabel* l : root->findChildren<QLabel*>()) {
        const QSignalBlocker block(l);
        if (auto* e = qobject_cast<ui::ElideLabel*>(l)) {
            if (mentions(e->fullText()))
                e->setFullText(specimenText(e->fullText()));
        } else if (mentions(l->text())) {
            l->setText(specimenText(l->text()));
        }
    }
    for (QLineEdit* e : root->findChildren<QLineEdit*>()) {
        const QSignalBlocker block(e);
        if (mentions(e->text())) {
            e->setText(specimenText(e->text()));
            e->setCursorPosition(0);
        }
        if (mentions(e->placeholderText()))
            e->setPlaceholderText(specimenText(e->placeholderText()));
    }
}

// A demo state with a problem below the fold (the space error under "Save
// to"): scrolled into view, as the page does when the user meets it.
void revealProblem(pages::Page* page)
{
    QWidget* content = page->scrollArea()->widget();
    if (!content)
        return;
    for (auto* field : content->findChildren<ui::PathField*>())
        if (field->isVisibleTo(content) && !field->error().isEmpty()) {
            page->scrollArea()->ensureWidgetVisible(field, 0, 220); // with the message under it
            return;
        }
}

} // namespace

// The shell as it is while a page's made-up job runs (screenshots): the
// header chip, the sidebar count and the status bar say what the page shows.
void MainWindow::showDemoShell(const QString& key, const QString& state)
{
    const bool running = (key == QLatin1String("build") && state == QLatin1String("building"))
                      || (key == QLatin1String("queue") && (state == QLatin1String("job-running") || state == QLatin1String("cancel-dialog")));
    if (running) {
        QStringList lines;
        const JobRecord rec = ui::JobMonitor::demoRecord(QStringLiteral("running"), &lines);
        m_sidebar->setCount(QStringLiteral("queue"), 1);
        m_header->setQueueChip(FW_TR("%1 running · %2 queued").arg(1).arg(0), Tone::Info, true);
        m_status->setStatus(FW_TR("Running: %1%2").arg(rec.title, QStringLiteral(" · %1").arg(thinPercent(rec.progress.overallFraction))), Tone::Info);
    }
    // The Queue page's own count (its status context) of the job it shows.
    if (key == QLatin1String("queue") && (running || state == QLatin1String("job-done")))
        m_status->setContext(FW_TR("Queue: %1 running · %2 queued · %3 done · %4 failed").arg(running ? 1 : 0).arg(0).arg(running ? 0 : 1).arg(0));
    // PS5 connect's example console: connected everywhere it is shown so.
    if (key == QLatin1String("ps5")) {
        auto* hero = m_pages.value(key)->findChild<pages::ConsoleHero*>();
        if (hero && hero->state() == pages::ConsoleHero::State::Connected) {
            const QString host = QStringLiteral("192.168.1.40");
            m_header->setConsoleChip(FW_TR("PS5 connected · %1").arg(host), Tone::Ok, true);
            m_status->setContext(FW_TR("Connected to %1 · FTP %2").arg(host).arg(2121));
        }
    }
}

int MainWindow::screenshotAllPages(const QString& dir)
{
    qApp->setProperty("fwScreenshotMode", true); // pages: demo data only, no user files touched
    QDir().mkpath(dir);
    int written = 0, index = 0;
    auto settle = [] {
        for (int i = 0; i < 6; ++i)
            QApplication::processEvents(QEventLoop::AllEvents, 50);
    };
    auto snap = [&](const QString& name) {
        settle();
        showSpecimenPaths(this);
        const QString file = QDir(dir).filePath(QStringLiteral("%1-%2.png").arg(index++, 2, 10, QLatin1Char('0')).arg(name));
        if (grab().save(file))
            ++written;
    };
    if (!isVisible())
        show();
    resize(1440, 920);
    setSidebarCompact(false);
    m_toasts->clear();
    m_focusRing->reset();
    for (const QString& key : m_order) {
        navigate(key);
        snap(key);
        pages::Page* p = m_pages.value(key);
        for (const QString& state : p->demoStates()) {
            const QString consoleChip = m_header->consoleChip()->text();
            const Tone consoleTone = m_header->consoleChip()->tone();
            p->applyDemoState(state);
            settle();
            if (state.contains(QLatin1String("error")))
                revealProblem(p);
            showDemoShell(key, state);
            snap(key + u'-' + state);
            p->clearDemoState();
            p->scrollArea()->verticalScrollBar()->setValue(0);
            m_focusRing->reset();
            settle();
            // The shell as the real queue and console have it again.
            m_header->setConsoleChip(consoleChip, consoleTone, true);
            updateChips();
            updateStatus();
        }
    }
    navigate(QStringLiteral("build"));
    // The toasts a finished and a failed job leave, in the words the live ones use.
    const QString built = i18n::translate(m_ctx.jobFactory().displayName(QStringLiteral("image.exfat.build")));
    const QString packaged = i18n::translate(m_ctx.jobFactory().displayName(QStringLiteral("fpkg.build")));
    m_toasts->show(Tone::Ok, FW_TR("%1 done and verified").arg(built),
                   QStringLiteral("%1 · %2").arg(QStringLiteral("Demon's Souls (PPSA01342)"), formatBytes(33930000000LL)),
                   {{FW_TR("Show in folder"), {}}, {FW_TR("Open queue"), {}}}, 0);
    m_toasts->show(Tone::Err, FW_TR("%1 failed").arg(packaged),
                   QStringLiteral("%1 · %2").arg(QStringLiteral("Returnal (PPSA01476)"), FW_TR("Not enough space on %1.").arg(QStringLiteral("D:"))),
                   {{FW_TR("Retry"), {}}, {FW_TR("Open log"), {}}}, 0);
    snap(QStringLiteral("toasts"));
    m_toasts->clear();
    setSidebarCompact(true);
    snap(QStringLiteral("sidebar-compact"));
    setSidebarCompact(m_userCompact);
    // Keyboard focus ring: Tab into the page.
    navigate(QStringLiteral("settings"));
    m_sidebar->focusCurrent();
    snap(QStringLiteral("focus-ring"));
    m_focusRing->reset();
    resize(1100, 760);
    navigate(QStringLiteral("build"));
    snap(QStringLiteral("narrow-1100"));
    // Every page in the smallest window the app allows: nothing may be cut
    // off or pushed out of reach there.
    resize(size::windowMinW, size::windowMinH);
    for (const QString& key : m_order) {
        navigate(key);
        snap(QStringLiteral("min-") + key);
    }
    resize(1440, 920);
    navigate(QStringLiteral("home"));
    return written;
}

} // namespace fw
