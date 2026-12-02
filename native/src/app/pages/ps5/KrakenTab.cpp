#include "app/pages/ps5/KrakenTab.h"

#include "app/AppContext.h"
#include "app/ui/Sheet.h"
#include "connect/ps5/ConsoleBackup.h"
#include "connect/ps5/KrakenMount.h"
#include "connect/ps5/SmpApi.h"
#include "core/FileUtil.h"
#include "core/Tr.h"
#include "engines/ampr/Runtime.h"

#include <QDesktopServices>
#include <QPlainTextEdit>
#include <QUrl>

#include <algorithm>

namespace fw::pages {

using namespace ui;
using namespace theme;
namespace kr = ps5::kraken;

namespace {

QString problemsText(const kr::ParsedConfig& parsed)
{
    QStringList lines;
    for (const kr::ConfigProblem& p : parsed.problems)
        lines << p.message;
    return lines.join(u'\n');
}

} // namespace

KrakenTab::KrakenTab(AppContext& ctx, EndpointFn endpointFn, QWidget* parent)
    : ConsoleToolTab(ctx, std::move(endpointFn), QStringLiteral("kraken"), parent)
{
    auto* l = vbox(this, space::lg);
    auto* info = new InfoBar(Tone::Info, this);
    info->setMessage(FW_TR("Kraken Mount is a game mounter like ShadowMount+: it mounts debug .pkg files, game folders (plain or in "
                           "zstd or LZ4 packs) and, from 0.4.2, .exfat, .ffpkg, .ffpfs and .ffpfsc images. Run one of the two: "
                           "Kraken Mount waits until ShadowMount+ has stopped."));
    l->addWidget(info);

    m_detected = new InfoBar(Tone::Neutral, this);
    m_web = m_detected->addLink(FW_TR("Open its web page"));
    connect(m_web, &Link::activated, this, [this] {
        const ps5::ConsoleEndpoint ep = endpoint();
        if (!ep.host.isEmpty() && m_port != 0)
            QDesktopServices::openUrl(QUrl(QStringLiteral("http://%1:%2/").arg(ep.host).arg(m_port)));
    });
    l->addWidget(m_detected);

    // ---- the runtime slot
    auto* rt = new Card(this);
    m_check = button(FW_TR("Check"), ButtonVariant::Secondary, QStringLiteral("refresh"), rt);
    rt->setTitle(FW_TR("Runtime for packed games"), m_check);
    rt->body()->addWidget(monoLabel(kr::kSlotRuntimePath, rt, color::fg_3));
    rt->body()->addWidget(caption(FW_TR("Kraken Mount lays the files of this folder over every game's fakelib, so games in zstd "
                                         "packs run with this libSceAmpr.sprx. Packs made by this app need ampr-emu-ng %1 or newer.")
                                      .arg(QString::fromLatin1(ampr::kBundledRuntimeVersion)),
                                  rt));
    auto* rrow = new QWidget(rt);
    auto* rh = hbox(rrow, space::sm);
    m_runtimeState = new MessageRow(rrow);
    rh->addWidget(m_runtimeState, 1, Qt::AlignVCenter);
    m_install = button(FW_TR("Install this app's runtime…"), ButtonVariant::Secondary, QStringLiteral("upload"), rrow);
    rh->addWidget(m_install);
    rt->body()->addWidget(rrow);
    l->addWidget(rt);

    // ---- config.toml
    auto* cfg = new Card(this, Card::Variant::Table);
    auto* h = cfg->header();
    h->addWidget(heading(QStringLiteral("config.toml"), TextStyle::Subtitle, cfg));
    h->addWidget(monoLabel(kr::kConfigPath, cfg, color::fg_3));
    h->addStretch(1);
    m_load = button(FW_TR("Load"), ButtonVariant::Secondary, QStringLiteral("download"), cfg);
    m_save = button(FW_TR("Save to the PS5…"), ButtonVariant::Primary, QStringLiteral("save"), cfg);
    setToolPrimary(m_save); // the tab's one gradient button
    h->addWidget(m_load);
    h->addWidget(m_save);
    m_editor = new QPlainTextEdit(cfg);
    keepLeftToRight(m_editor); // a settings file: left to right in any language
    m_editor->setFont(font::mono());
    m_editor->setLineWrapMode(QPlainTextEdit::NoWrap);
    m_editor->setTabChangesFocus(true);
    m_editor->setMinimumHeight(12 * font::lineMono + 2 * space::md);
    m_editor->setAccessibleName(QStringLiteral("config.toml"));
    m_editor->setPlaceholderText(FW_TR("Load reads Kraken Mount's settings from the console."));
    cfg->body()->addWidget(m_editor);
    auto* f = cfg->footer();
    m_validation = new MessageRow(cfg);
    f->addWidget(m_validation, 1);
    m_saved = caption({}, cfg);
    f->addWidget(m_saved);
    l->addWidget(cfg);
    l->addWidget(caption(FW_TR("key = value per line: text in quotes, true or false, whole numbers, lists of texts in [ ]; # starts a "
                               "comment. Kraken Mount's web page changes the same file. Save keeps a copy of the old file on this PC "
                               "and reads the new one back."),
                         this));
    l->addStretch(1);

    connect(m_check, &QPushButton::clicked, this, [this] { (void)checkRuntime(); });
    connect(m_install, &QPushButton::clicked, this, &KrakenTab::askInstall);
    connect(m_load, &QPushButton::clicked, this, [this] {
        if (m_loaded && m_editor->toPlainText() != *m_loaded
            && !Sheet::confirm(window(), FW_TR("Discard the unsaved changes?"), FW_TR("config.toml was edited and not saved."),
                               FW_TR("Keep editing"), FW_TR("Discard"), true, Sheet::Icon::Warning))
            return;
        (void)loadConfig();
    });
    connect(m_save, &QPushButton::clicked, this, &KrakenTab::askSave);
    connect(m_editor, &QPlainTextEdit::textChanged, this, &KrakenTab::revalidate);
    connect(this, &ConsoleToolTab::busyChanged, this, [this](bool) { updateActions(); });
    setDetected({}, 0);
    updateActions();
}

void KrakenTab::setDetected(const QString& version, quint16 port)
{
    m_version = version;
    m_port = port;
    if (port != 0) {
        m_detected->setTone(Tone::Ok);
        m_detected->setMessage(version.isEmpty() ? FW_TR("Kraken Mount answers on port %1.").arg(port)
                                                 : FW_TR("Kraken Mount %1 answers on port %2.").arg(version).arg(port));
    } else {
        m_detected->setTone(Tone::Neutral);
        m_detected->setMessage(FW_TR("Kraken Mount has not answered. Send kraken-mount.elf to the ELF loader (Payloads), then "
                                     "check the services again on the console card. The tools below work over FTP either way."));
    }
    m_web->setVisible(port != 0);
}

QString KrakenTab::detectionText() const
{
    return m_port != 0 ? (m_version.isEmpty() ? FW_TR("Kraken Mount answers on port %1.").arg(m_port)
                                              : FW_TR("Kraken Mount %1 answers on port %2.").arg(m_version).arg(m_port))
                       : QString();
}

QString KrakenTab::runtimeText() const
{
    return m_runtimeState->text();
}

QString KrakenTab::validationText() const
{
    return m_validation->text();
}

void KrakenTab::updateActions()
{
    const bool idle = !isBusy();
    m_check->setEnabled(idle);
    m_install->setEnabled(idle && !ampr::bundledRuntimePath().isEmpty());
    m_load->setEnabled(idle);
    m_save->setEnabled(idle && m_loaded.has_value());
}

void KrakenTab::showRuntime(const integration::SlotRuntime& r)
{
    m_runtime = r;
    using V = integration::SlotRuntime::Verdict;
    const Tone tone = r.verdict == V::Bundled || r.verdict == V::SameVersion || r.verdict == V::Newer ? Tone::Ok
                    : r.verdict == V::UnknownVersion                                                 ? Tone::Info
                                                                                                     : Tone::Warn;
    m_runtimeState->set(r.describe(), tone);
    m_install->setText(r.installAdvised() ? FW_TR("Install this app's runtime…") : FW_TR("Reinstall this app's runtime…"));
}

bool KrakenTab::checkRuntime()
{
    const bool started = runOnConsole<integration::SlotRuntime>(
        [](ps5::FtpClient& c, const CancellationToken& t) { return integration::checkKrakenRuntime(c, t); },
        [this](const Result<integration::SlotRuntime>& r) {
            if (!r.ok()) {
                m_runtimeState->set(FW_TR("Could not read the runtime folder: %1").arg(r.error().message), Tone::Err);
                return;
            }
            showRuntime(r.value());
        });
    if (started)
        m_runtimeState->set(FW_TR("Reading %1…").arg(kr::kSlotRuntimePath), Tone::Info);
    return started;
}

void KrakenTab::askInstall()
{
    if (const QString problem = ampr::bundledRuntimeProblemShown(); !problem.isEmpty()) {
        Sheet::message(window(), FW_TR("No runtime to install"), problem, Sheet::Icon::Warning);
        return;
    }
    if (!Sheet::confirm(window(), FW_TR("Install ampr-emu-ng %1 for Kraken Mount?").arg(QString::fromLatin1(ampr::kBundledRuntimeVersion)),
                        FW_TR("This app's libSceAmpr.sprx replaces %1 on the PS5. The file there now is copied to this PC first. "
                              "Kraken Mount then runs every game with it, also games that are not packed.")
                            .arg(Sheet::monoSpan(kr::kSlotRuntimePath)),
                        FW_TR("Cancel"), FW_TR("Install"), false, Sheet::Icon::Warning))
        return;
    (void)installRuntime();
}

bool KrakenTab::installRuntime()
{
    const QString backupDir = ps5::newConsoleBackupDir();
    const bool started = runOnConsole<integration::SlotInstall>(
        [backupDir](ps5::FtpClient& c, const CancellationToken& t) { return integration::installKrakenRuntime(c, backupDir, t); },
        [this](const Result<integration::SlotInstall>& r) {
            if (!r.ok()) {
                m_runtimeState->set(FW_TR("Not installed: %1").arg(r.error().message), Tone::Err);
                emit toastRequested(Tone::Err, FW_TR("Runtime not installed"), r.error().message);
                return;
            }
            showRuntime(r->after);
            const QString was = r->before.verdict == integration::SlotRuntime::Verdict::Missing ? FW_TR("The folder was empty.")
                                                                                                : FW_TR("Old file kept at %1").arg(nativePath(r->backupPath));
            emit toastRequested(Tone::Ok, FW_TR("Runtime installed"), was);
        });
    if (started)
        m_runtimeState->set(FW_TR("Installing ampr-emu-ng %1…").arg(QString::fromLatin1(ampr::kBundledRuntimeVersion)), Tone::Info);
    return started;
}

bool KrakenTab::loadConfig()
{
    const bool started = runOnConsole<kr::ConfigFile>(
        [](ps5::FtpClient& c, const CancellationToken& t) { return kr::loadConfig(c, t); },
        [this](const Result<kr::ConfigFile>& r) {
            if (!r.ok()) {
                m_saved->setText(FW_TR("Not loaded: %1").arg(r.error().message));
                setTextColor(m_saved, color::danger_hi);
                emit toastRequested(Tone::Err, FW_TR("config.toml not loaded"), r.error().message);
                updateActions();
                return;
            }
            m_loaded = r->text;
            m_editor->setPlainText(r->text);
            m_saved->setText(r->exists ? FW_TR("Loaded from the PS5") : FW_TR("Not on the PS5 yet: Kraken Mount writes it at its first start"));
            setTextColor(m_saved, color::fg_3);
            revalidate();
            updateActions();
        });
    if (started) {
        m_saved->setText(FW_TR("Loading…"));
        setTextColor(m_saved, color::fg_3);
    }
    return started;
}

void KrakenTab::revalidate()
{
    if (!m_loaded && m_editor->toPlainText().isEmpty()) {
        m_validation->clear();
        return;
    }
    const kr::ParsedConfig parsed = kr::parseConfig(m_editor->toPlainText());
    const int errors = int(parsed.problems.size()) - parsed.warningCount();
    if (errors > 0) {
        const auto first = std::find_if(parsed.problems.begin(), parsed.problems.end(), [](const kr::ConfigProblem& p) { return p.error; });
        m_validation->set(errors == 1 ? FW_TR("1 error: %1").arg(first->message) : FW_TR("%1 errors, first: %2").arg(errors).arg(first->message),
                          Tone::Err);
    }
    else if (parsed.warningCount() > 0)
        m_validation->set(parsed.warningCount() == 1 ? FW_TR("1 warning: %1").arg(parsed.problems.front().message)
                                                     : FW_TR("%1 warnings, first: %2").arg(parsed.warningCount()).arg(parsed.problems.front().message),
                          Tone::Warn);
    else
        m_validation->set(parsed.entries.size() == 1 ? FW_TR("1 setting, no problems") : FW_TR("%1 settings, no problems").arg(parsed.entries.size()),
                          Tone::Ok);
    m_validation->setToolTip(problemsText(parsed));
}

void KrakenTab::askSave()
{
    if (!m_loaded)
        return;
    const QString text = m_editor->toPlainText();
    const kr::ParsedConfig parsed = kr::parseConfig(text);
    if (parsed.hasErrors()) {
        Sheet::message(window(), FW_TR("config.toml has errors"),
                       FW_TR("Kraken Mount could not read it. Correct these lines first:") + QStringLiteral("<br><br>")
                           + Sheet::monoLines(problemsText(parsed).split(u'\n')),
                       Sheet::Icon::Warning);
        return;
    }
    QString body = FW_TR("The file on the console is replaced; the one there now is copied to this PC first. Kraken Mount reads "
                         "config.toml when it starts: if a change does not show on its web page, restart Kraken Mount.");
    if (parsed.warningCount() > 0)
        body += QStringLiteral("<br><br>") + Sheet::monoLines(problemsText(parsed).split(u'\n'));
    if (!Sheet::confirm(window(), FW_TR("Save config.toml to the PS5?"), body, FW_TR("Cancel"), FW_TR("Save"), false,
                        parsed.warningCount() > 0 ? Sheet::Icon::Warning : Sheet::Icon::Info))
        return;
    (void)saveConfig();
}

bool KrakenTab::saveConfig()
{
    if (!m_loaded)
        return false;
    const QString text = m_editor->toPlainText();
    const QString expected = *m_loaded;
    const QString backupDir = ps5::newConsoleBackupDir();
    const bool started = runOnConsole<QString>(
        [text, expected, backupDir](ps5::FtpClient& c, const CancellationToken& t) { return kr::saveConfig(c, text, backupDir, expected, t); },
        [this, text](const Result<QString>& r) {
            if (!r.ok()) {
                m_saved->setText(FW_TR("Not saved: %1").arg(r.error().message));
                setTextColor(m_saved, color::danger_hi);
                emit toastRequested(Tone::Err, FW_TR("config.toml not saved"), r.error().message);
                return;
            }
            m_loaded = text;
            m_saved->setText(FW_TR("Saved and read back"));
            setTextColor(m_saved, color::success_hi);
            emit toastRequested(Tone::Ok, FW_TR("config.toml saved"),
                                r->isEmpty() ? FW_TR("There was no file before.") : FW_TR("Old file kept at %1").arg(nativePath(r.value())));
        });
    if (started) {
        m_saved->setText(FW_TR("Saving…"));
        setTextColor(m_saved, color::fg_3);
    }
    return started;
}

void KrakenTab::applyDemo()
{
    setDetected(QStringLiteral("0.4.3"), ps5::smp::kKrakenWebPort);
    integration::SlotRuntime r;
    r.verdict = integration::SlotRuntime::Verdict::Bundled;
    r.info.kind = ampr::RuntimeKind::AmprEmuNg;
    r.info.version = QString::fromLatin1(ampr::kBundledRuntimeVersion);
    r.info.bundled = true;
    showRuntime(r);
    m_loaded = QStringLiteral("# Kraken Mount settings (example)\n"
                              "scanpath = [\"/data/homebrew\", \"/data/etaHEN/games\", \"/mnt/ext0/homebrew\"]\n"
                              "inject_ampr = true\n"
                              "ampr_installed = false\n"
                              "add_emulators = true\n"
                              "scan_interval_seconds = 10\n"
                              "auto_remove_missing = true\n"
                              "fan_target = 75\n");
    m_editor->setPlainText(*m_loaded);
    m_saved->setText(FW_TR("Loaded from the PS5"));
    updateActions();
}

void KrakenTab::clearDemo()
{
    m_runtime.reset();
    m_runtimeState->clear();
    m_loaded.reset();
    m_editor->clear();
    m_validation->clear();
    m_saved->clear();
    setDetected({}, 0);
    updateActions();
}

} // namespace fw::pages
