// The Backport page, second part: what PS5 Backport GUI 0.3.6 added to its
// window. Settings (Your console, Game packages, Troubleshooting), More tools,
// the checks before a run (dump, own SDK, the console's firmware), the import
// check with its question and its report, and this session's results as text.
// The rules and the words are that program's (gui.py, consolefw.py,
// importcheck.py, dumpcheck.py of 0.3.6-test9).

#include "app/AppContext.h"
#include "app/backport/BackportConsoleFw.h"
#include "app/backport/BackportImportCheck.h"
#include "app/pages/BackportPage.h"
#include "app/ui/Icons.h"
#include "app/ui/Sheet.h"
#include "core/Paths.h"
#include "core/Tr.h"
#include "engines/dlc/DlcSettings.h"
#include "engines/dlc/FpkgCli.h"

#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QLineEdit>
#include <QMenu>
#include <QPushButton>
#include <QTableView>
#include <QTextEdit>
#include <QTimer>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <cmath>
#include <exception>

namespace fw::pages {

using namespace ui;
using namespace theme;

namespace {

const QString kGpuFixTip =
    FW_TR_NOOP("PS5 Pro GPU fix: the two changes that fixed Assassin's Creed Black Flag on a PS5 Pro with firmware below 12 (a "
               "graphics driver hook and a fix for the game's shader checks). Use it only when a backport shows a black screen or "
               "GPU hang on such a console and a higher Target SDK did not help. Other games are untested with it. It is used from "
               "the next run.");
const QString kGpuFixText =
    FW_TR_NOOP("Only for a black screen or GPU hang on a PS5 Pro with firmware below 12, when a higher Target SDK did not help. "
               "Proved on one game (Assassin's Creed Black Flag). Off again at the next start.");
const QString kSdkRaiseText =
    FW_TR_NOOP("For an old-SDK game (for example SDK 2.00) whose FW 4xx build has problems. The build then needs the firmware of "
               "the Target SDK you choose. Its one console test did not start on FW 6.02. Off again at the next start.");
const QString kSdkRaiseTip =
    FW_TR_NOOP("Normally a game can only be built for its own SDK or lower (a game built with SDK 2.00 gets the FW 4xx build only). "
               "With this on, Start Backport and the SDK rebuild in a game's menu build it with the Target SDK you choose. The FW "
               "4xx build of such a game already labels it SDK 4.00; this only lets the label go higher. It is used from the next "
               "run.");
const QString kConsoleText =
    FW_TR_NOOP("Optional, for example 9.00. The app then says which Target SDK builds load on your console and reads the import "
               "check for your firmware. It changes nothing in a build.");
const QString kConsoleModelTip = FW_TR_NOOP("Your console's model, kept with its firmware. It changes no build.");
const QString kPackagesText =
    FW_TR_NOOP("A game package (.pkg, a fake package made from a dump) can be added like a game folder: the build takes out only "
               "the files it needs with fpkg-cli, the command-line program of PSVIETHOA FPKG Builder. Choose your own copy. Retail "
               "(encrypted) packages cannot be read.");
const QString kUpdatePkgTip =
    FW_TR_NOOP("The backport as a small update package made against the game's own package: install it over the game; it goes when "
               "the game is uninstalled.");
const QString kUpdatePkgText =
    FW_TR_NOOP("Needs Sony's Publishing Tools in fpkg-cli's sony-sdk folder (not included), and free space on the output drive for "
               "the game unpacked. Not tested on a console: keep the ZIP.");
const QString kDumpWhat =
    FW_TR_NOOP("Reads the first part of every executable file in the game folder (no build, nothing is written): files that are cut "
               "off, empty or not readable (most likely still encrypted), game modules that are missing, and signs that another "
               "tool already backported the dump.");
const QString kImportWhat =
    FW_TR_NOOP("The check decrypts the game's executables in memory and compares every function they import with the firmware this "
               "engine knows. It builds and changes nothing, and takes about as long as the first part of a backport.");
const QString kImportAbout =
    FW_TR_NOOP("What the game asks the console for, and what each firmware has. Worked out offline from the engine's firmware "
               "tables; it is not a console test.");
const QString kRiskWhy =
    FW_TR_NOOP("A missing function only stops the game if the game calls it, so this build may still work. Nothing has been changed "
               "or written yet. Skip leaves this game out of the run; you can build it later, or with a higher Target SDK.");
const QString kUnsureWhy =
    FW_TR_NOOP("The check was not made in full, so it is not known whether every function the game imports exists on the firmware "
               "this build is for. The build itself is made as usual. Nothing has been changed or written yet. Skip leaves this "
               "game out of the run.");

QString tip(const QString& t)
{
    return QStringLiteral("<p style='white-space:normal'>%1</p>").arg(i18n::translate(t).toHtmlEscaped());
}

QString nameAndId(const BackportRow& r)
{
    const QString name = r.game.title.isEmpty() ? QFileInfo(r.game.path).fileName() : r.game.title;
    return QStringLiteral("%1 (%2)").arg(name, r.game.titleId.isEmpty() ? QStringLiteral("no PPSA") : r.game.titleId);
}

QString shownName(const BackportRow& r)
{
    return r.game.title.isEmpty() ? QFileInfo(r.game.path).fileName() : r.game.title;
}

QString sessionZip(const BackportRow& r)
{
    const QString zip = r.result.value(QStringLiteral("zip")).toObject().value(QStringLiteral("path")).toString();
    return !zip.isEmpty() && QFileInfo(zip).isFile() ? zip : QString();
}

BackportPage::DumpCheckFn& dumpCheckForTests()
{
    static BackportPage::DumpCheckFn fn;
    return fn;
}

const QString kRule = QString(40, QChar(0x2014)); // between two games' reports

QString clockText(double seconds)
{
    if (!(seconds >= 0))
        return {};
    const qint64 s = qint64(std::llround(seconds));
    return s >= 3600 ? QStringLiteral("%1:%2:%3").arg(s / 3600).arg(s / 60 % 60, 2, 10, QLatin1Char('0')).arg(s % 60, 2, 10, QLatin1Char('0'))
                     : QStringLiteral("%1:%2").arg(s / 60).arg(s % 60, 2, 10, QLatin1Char('0'));
}

} // namespace

void BackportPage::setDumpCheckForTests(DumpCheckFn fn) { dumpCheckForTests() = std::move(fn); }

bool BackportPage::engineHasImportCheck()
{
    // The import check's question and job, console_fw and game packages came
    // with 0.3.6; every pin before it is a 0.3.4 or a 0.3.5.
    const QLatin1String v(bp::kEngineVersion);
    return !v.startsWith(QLatin1String("0.3.4")) && !v.startsWith(QLatin1String("0.3.5"));
}

bool BackportPage::skippedByUser(const QJsonObject& r)
{
    return r.value(QStringLiteral("status")).toString() == QLatin1String("CANCELLED")
        && r.value(QStringLiteral("import_risk")).toObject().value(QStringLiteral("answer")).toString() == QLatin1String("skip");
}

QString BackportPage::batchLeft(const QList<qint64>& tookMs, int remaining)
{
    qint64 sum = 0, n = 0;
    for (qint64 ms : tookMs)
        if (ms > 0) {
            sum += ms;
            ++n;
        }
    if (n == 0 || remaining <= 0)
        return {};
    const double secs = double(sum) / double(n) / 1000.0 * remaining;
    if (secs < 60)
        return FW_TR("under a minute left");
    const int mins = int(std::ceil(secs / 60));
    return mins < 90 ? FW_TR("about %1 min left").arg(mins)
                     : FW_TR("about %1 h %2 min left").arg(mins / 60).arg(mins % 60, 2, 10, QLatin1Char('0'));
}

bool BackportPage::ownBackport(const BackportRow& r)
{
    return !sessionZip(r).isEmpty() || r.game.alreadyBackported
        || QFileInfo(QDir(r.game.path).filePath(QStringLiteral("fakelib/libSceAgc.sprx"))).isFile();
}

// ---- Settings: Your console, Game packages, Troubleshooting -----------------------------------

void BackportPage::buildSettingsCard(QVBoxLayout* into)
{
    auto* card = new Card(this);
    card->setObjectName(QStringLiteral("backport-settings"));
    card->setTitle(FW_TR("Backport settings"));
    m_settingsCard = card;
    auto note = [](const QString& text, QWidget* parent) {
        auto* l = label(i18n::translate(text), TextStyle::Caption, color::fg_3, parent);
        l->setWordWrap(true);
        keepWrappedHeight(l);
        return l;
    };

    // ---- Your console
    auto* console = new Disclosure(FW_TR("Your console"), FW_TR("Firmware and model (optional)"), card);
    console->setPlain(true);
    auto* row = new QWidget(console);
    auto* h = hbox(row, space::sm);
    m_consoleFw = new QLineEdit(row);
    m_consoleFw->setPlaceholderText(FW_TR("Firmware (9.00)"));
    m_consoleFw->setAccessibleName(FW_TR("Your console's firmware"));
    m_consoleFw->setToolTip(tip(kConsoleText));
    m_consoleModel = new QComboBox(row);
    for (const char* m : {"", "ps5", "slim", "pro"})
        m_consoleModel->addItem(bp::consoleModelText(QLatin1String(m)), QString::fromLatin1(m));
    m_consoleModel->setAccessibleName(FW_TR("Your console's model"));
    m_consoleModel->setToolTip(tip(kConsoleModelTip));
    h->addWidget(m_consoleFw, 1);
    h->addWidget(m_consoleModel, 1);
    console->body()->addWidget(row);
    auto* row2 = new QWidget(console);
    auto* h2 = hbox(row2, space::sm);
    m_consoleName = new QLineEdit(row2);
    m_consoleName->setPlaceholderText(FW_TR("Name (optional)"));
    m_consoleName->setAccessibleName(FW_TR("Your console's name"));
    m_consoleName->setMaxLength(40);
    m_consolesBtn = button(FW_TR("Saved consoles…"), ButtonVariant::Secondary, QString(), row2);
    m_consolesBtn->setToolTip(FW_TR("Keep more than one console (a name, its firmware, its model) and switch between them here."));
    h2->addWidget(m_consoleName, 1);
    h2->addWidget(m_consolesBtn);
    console->body()->addWidget(row2);
    m_consoleNote = new MessageRow(console);
    m_consoleNote->clear();
    console->body()->addWidget(m_consoleNote);
    console->body()->addWidget(note(kConsoleText, console));
    card->body()->addWidget(console);
    connect(m_consoleFw, &QLineEdit::editingFinished, this, &BackportPage::saveConsole);
    connect(m_consoleName, &QLineEdit::editingFinished, this, &BackportPage::saveConsole);
    connect(m_consoleModel, &QComboBox::activated, this, [this](int) { saveConsole(); });
    connect(m_consolesBtn, &QPushButton::clicked, this, &BackportPage::savedConsolesMenu);

    // ---- Game packages (.pkg): only an engine that reads them
    auto* packages = new Disclosure(FW_TR("Game packages (.pkg)"), FW_TR("Read with your own fpkg-cli"), card);
    packages->setPlain(true);
    m_packagesBox = packages;
    m_fpkgCli = new PathField(PathField::Mode::OpenFile, packages);
    m_fpkgCli->setDialogTitle(FW_TR("Choose fpkg-cli (PSVIETHOA FPKG Builder)"));
    m_fpkgCli->setPlaceholder(FW_TR("fpkg-cli: not set"));
    m_fpkgCli->edit()->setAccessibleName(QStringLiteral("fpkg-cli"));
    packages->body()->addWidget(m_fpkgCli);
    auto* check = button(FW_TR("Check"), ButtonVariant::Subtle, QStringLiteral("check"), packages);
    packages->body()->addWidget(check, 0, Qt::AlignLeft);
    packages->body()->addWidget(note(kPackagesText, packages));
    auto addSwitch = [note](Disclosure* in, const QString& text, const QString& desc, const QString& tooltip, Switch*& sw) {
        auto* r = new QWidget(in);
        auto* rh = hbox(r, space::md);
        auto* col = new QVBoxLayout;
        col->setSpacing(1);
        auto* t = label(text, TextStyle::Body, color::fg_1, r);
        t->setWordWrap(true);
        keepWrappedHeight(t);
        t->setToolTip(tip(tooltip));
        col->addWidget(t);
        col->addWidget(note(desc, r));
        rh->addLayout(col, 1);
        sw = new Switch(r);
        sw->setAccessibleName(text);
        sw->setToolTip(tip(tooltip));
        rh->addWidget(sw, 0, Qt::AlignVCenter);
        in->body()->addWidget(r);
        return r;
    };
    addSwitch(packages, FW_TR("Also make an installable update package (.pkg) for game packages"), kUpdatePkgText, kUpdatePkgTip, m_updatePkg);
    card->body()->addWidget(packages);
    packages->setVisible(engineHasImportCheck());
    connect(m_fpkgCli, &PathField::pathChanged, this, [this](const QString& p) {
        const QString cli = p.trimmed();
        if (m_suppressSave || m_demo || cli == m_settings.fpkgCli)
            return;
        reloadSettings(bp::PackagesKey);
        m_settings.fpkgCli = cli;
        persistSettings(bp::PackagesKey);
    });
    connect(check, &QPushButton::clicked, this, [this] {
        QString why;
        const QString cli = bp::locateFpkgCli(fpkgCliToUse(m_fpkgCli->path().trimmed()), &why);
        Sheet::message(window(), QStringLiteral("fpkg-cli"), cli.isEmpty() ? why : FW_TR("Found %1.").arg(QDir::toNativeSeparators(cli)),
                       cli.isEmpty() ? Sheet::Icon::Warning : Sheet::Icon::Info);
    });
    connect(m_updatePkg, &QAbstractButton::toggled, this, [this](bool on) {
        if (m_suppressSave || m_demo || on == m_settings.updatePkg)
            return;
        reloadSettings(bp::PackagesKey);
        m_settings.updatePkg = on;
        persistSettings(bp::PackagesKey);
    });

    // ---- Troubleshooting: off at every start, never saved
    auto* trouble = new Disclosure(FW_TR("Troubleshooting"), FW_TR("Only when a normal build does not work"), card);
    trouble->setObjectName(QStringLiteral("backport-troubleshooting"));
    trouble->setPlain(true);
    addSwitch(trouble, FW_TR("PS5 Pro GPU fix (Pro firmware below 12)"), kGpuFixText, kGpuFixTip, m_proFix);
    m_sdkRaiseRow = addSwitch(trouble, FW_TR("Allow a Target SDK above a game's own SDK (experimental)"), kSdkRaiseText, kSdkRaiseTip, m_sdkRaise);
    m_sdkRaiseRow->setVisible(engineHasSdkRaise());
    card->body()->addWidget(trouble);
    connect(m_proFix, &QAbstractButton::toggled, this, [this](bool) { updateModeLine(); });
    connect(m_sdkRaise, &QAbstractButton::toggled, this, [this](bool on) {
        if (!engineHasSdkRaise())
            return;
        updateModeLine();
        log(on ? QStringLiteral("WARN") : QStringLiteral("INFO"),
            on ? QStringLiteral("Target SDK above a game's own SDK: allowed until the program is closed (its one console test did not start)")
               : QStringLiteral("Target SDK above a game's own SDK: not allowed"));
        markSdkLimits(); // "Needs SDK ≤ N" rows are Ready while it is on
    });
    into->addWidget(card);
    showConsole();
}

QString BackportPage::fpkgCliToUse(const QString& own) const
{
    if (!own.isEmpty())
        return own;
    const auto cli = dlc::locateFpkgCli(m_ctx.settings().value(dlc::keys::kFpkgCliPath).toString());
    return cli.ok() ? QDir::toNativeSeparators(cli.exe) : QString();
}

void BackportPage::showConsole()
{
    const bool was = m_suppressSave;
    m_suppressSave = true;
    m_consoleFw->setText(m_settings.consoleFw);
    m_consoleModel->setCurrentIndex(std::max(0, m_consoleModel->findData(m_settings.consoleModel)));
    m_consoleName->setText(m_settings.consoleName);
    m_consoleNote->clear();
    m_fpkgCli->setPath(m_settings.fpkgCli);
    m_updatePkg->setChecked(m_settings.updatePkg);
    m_suppressSave = was;
    updateSdkLine();
}

void BackportPage::saveConsole()
{
    if (m_suppressSave)
        return;
    const QString typed = m_consoleFw->text().trimmed();
    const auto read = bp::consolefw::readFw(typed);
    if (!typed.isEmpty() && read.ambiguous) { // "4.3" can be 4.03 or 4.30: asked, never guessed
        m_consoleNote->set(read.note, Tone::Warn);
        return;
    }
    const QString fw = bp::consolefw::norm(typed);
    if (!typed.isEmpty() && fw.isEmpty()) {
        m_consoleNote->set(FW_TR("Your console's firmware must be a number such as 9.00 or 13.60, or empty."), Tone::Warn);
        return;
    }
    m_consoleNote->clear();
    const QString model = fw.isEmpty() ? QString() : m_consoleModel->currentData().toString();
    const QString name = fw.isEmpty() ? QString() : m_consoleName->text().simplified();
    if (fw == m_settings.consoleFw && model == m_settings.consoleModel && name == m_settings.consoleName) {
        if (typed != fw)
            m_consoleFw->setText(fw); // "9" is shown as it is used: 9.00
        return;
    }
    if (!m_demo)
        reloadSettings(bp::ConsoleKey);
    if (fw != m_settings.consoleFw)
        log(QStringLiteral("INFO"), fw.isEmpty() ? QStringLiteral("Your console's firmware: not set") : QStringLiteral("Your console's firmware: FW %1").arg(fw));
    m_settings.consoleFw = fw;
    m_settings.consoleModel = model;
    m_settings.consoleName = name;
    if (!m_demo)
        persistSettings(bp::ConsoleKey);
    showConsole();
    if (const QString both = bp::consolefw::proNote(fw, m_proBuild->isChecked()); !both.isEmpty())
        m_consoleNote->set(both, Tone::Warn);
}

void BackportPage::savedConsolesMenu()
{
    QMenu menu(this);
    auto store = [this](const QList<bp::Console>& list) {
        if (!m_demo)
            reloadSettings(bp::ConsoleKey);
        m_settings.consoles = list;
        if (!m_demo)
            persistSettings(bp::ConsoleKey);
    };
    auto same = [](const bp::Console& a, const bp::Console& b) { return a.name == b.name && a.firmware == b.firmware && a.model == b.model; };
    const QList<bp::Console> saved = m_settings.consoles;
    for (const bp::Console& c : saved)
        menu.addAction(FW_TR("Use %1").arg(bp::consoleLabel(c)), this, [this, c] {
            m_consoleFw->setText(c.firmware);
            m_consoleModel->setCurrentIndex(std::max(0, m_consoleModel->findData(c.model)));
            m_consoleName->setText(c.name);
            saveConsole();
        });
    if (!saved.isEmpty())
        menu.addSeparator();
    const bp::Console now{m_settings.consoleName, m_settings.consoleFw, m_settings.consoleModel};
    const bool known = std::any_of(saved.begin(), saved.end(), [&](const bp::Console& c) { return same(c, now); });
    auto* add = menu.addAction(FW_TR("Add the console above to the list"), this, [store, saved, now] { store(saved + QList<bp::Console>{now}); });
    add->setEnabled(!now.firmware.isEmpty() && !known && saved.size() < bp::kMaxConsoles);
    for (const bp::Console& c : saved)
        menu.addAction(FW_TR("Remove %1").arg(bp::consoleLabel(c)), this, [store, saved, c, same] {
            QList<bp::Console> left = saved;
            left.erase(std::remove_if(left.begin(), left.end(), [&](const bp::Console& x) { return same(x, c); }), left.end());
            store(left);
        });
    menu.exec(m_consolesBtn->mapToGlobal(QPoint(0, m_consolesBtn->height())));
}

// Under Target SDK: which SDK a console is, or, with the console's firmware
// set, whether this build loads on it.
void BackportPage::updateSdkLine()
{
    if (!m_sdkCaption || !m_sdk)
        return;
    const auto line = bp::consolefw::targetLine(targetSdk(), m_settings.consoleFw);
    // What firmware means here (#92): only a game that needs a newer firmware
    // than the console has needs a backport at all.
    const QString which = FW_TR("Only games whose Required FW is higher than your console's firmware need a backport.");
    m_sdkCaption->setText((line.text.isEmpty() ? FW_TR("FW 10.01 = SDK 10. If SDK 4 fails on FW 5+, go higher.") : line.text) + u' ' + which);
    setTextColor(m_sdkCaption, line.text.isEmpty() || line.loads ? color::fg_3 : color::warn_hi);
}

// ---- More tools --------------------------------------------------------------------------------

void BackportPage::explainSdkRebuild()
{
    Sheet::message(window(), QStringLiteral("Backport"),
                   FW_TR("Choose a Target SDK from 5 to 13 under Options first, then use this entry again.\n\nThe rebuild makes a second "
                         "ZIP from a FW 4xx backport ZIP. It loads on the firmware of that SDK and later; the FW 4xx ZIP stays as it "
                         "is."));
}

void BackportPage::showToolsMenu()
{
    if (!idleForNewWork())
        return;
    QMenu menu(this);
    menu.setObjectName(QStringLiteral("backport-tools-menu"));
    const int n = targetSdk();
    auto ic = [](const char* name) { return icon(QString::fromLatin1(name), color::fg_3); };
    if (n > 4)
        menu.addAction(ic("layers"), FW_TR("Rebuild a FW 4xx backport ZIP with SDK %1…").arg(n), this, [this] { rebuildWithSdk({}); });
    else
        menu.addAction(ic("layers"), FW_TR("Rebuild a FW 4xx backport ZIP with another SDK…"), this, [this] { explainSdkRebuild(); });
    menu.addAction(ic("zap"), FW_TR("Make a PS5 Pro build from a backport ZIP or folder…"), this, [this] { makeProBuild({}); });
    menu.addAction(ic("replace"), FW_TR("Switch AMPR / PlayGo in a backport ZIP or folder…"), this, [this] { switchFakelib({}); });
    if (engineHasDlc())
        menu.addAction(ic("package_plus"), FW_TR("Add DLC to a backport ZIP or folder…"), this, [this] { addDlc({}); });
    if (engineHasTest8Tools()) {
        menu.addAction(ic("folder_in"), FW_TR("Make a ShadowMountPlus 1.7 package of a backport ZIP…"), this, [this] { makeSmplus({}); });
        menu.addAction(ic("microscope"), FW_TR("Explain a console crash…"), this, [this] { explainCrash({}); });
    }
    menu.addSeparator();
    menu.addAction(ic("shield"), FW_TR("Check the ticked games' folders (no build)…"), this, [this] { checkDumps(checkedKeys()); });
    if (engineHasImportCheck())
        menu.addAction(ic("search"), FW_TR("Check the ticked games' imports for Target SDK %1 (no build)…").arg(n), this,
                       [this] { checkImports(checkedKeys()); });
    menu.addSeparator();
    menu.addAction(ic("copy"), FW_TR("Copy this session's results (text)"), this, &BackportPage::copySessionResults);
    menu.exec(m_toolsBtn->mapToGlobal(QPoint(0, m_toolsBtn->height())));
}

QString BackportPage::sessionResultsText(const std::vector<BackportRow>& rows)
{
    QStringList out{QStringLiteral("exFAT Image Builder (PS5 Backport engine %1): results of this session").arg(QLatin1String(bp::kEngineVersion)), QString()};
    int n = 0;
    for (const BackportRow& r : rows) {
        const QJsonObject res = r.result;
        if (res.value(QStringLiteral("status")).toString().isEmpty())
            continue;
        ++n;
        out << nameAndId(r) + (r.game.version.isEmpty() ? QString() : u' ' + r.game.version)
                + (r.game.sdk.isEmpty() ? QString() : QStringLiteral(", SDK ") + r.game.sdk);
        const QString took = res.value(QStringLiteral("duration_s")).isDouble() ? clockText(res.value(QStringLiteral("duration_s")).toDouble()) : QString();
        out << QStringLiteral("    %1: %2").arg(r.status, res.value(QStringLiteral("headline")).toString().left(400))
                + (took.isEmpty() ? QString() : QStringLiteral(" (took %1)").arg(took));
        const QJsonObject eng = res.value(QStringLiteral("engine")).toObject();
        QString rev = eng.value(QStringLiteral("revision")).toString();
        if (rev.isEmpty())
            rev = res.value(QStringLiteral("backend_revision")).toString();
        if (!rev.isEmpty())
            out << QStringLiteral("    Engine: %1").arg(rev);
        const QJsonObject sc = res.value(QStringLiteral("sdk_change")).toObject();
        if (sc.value(QStringLiteral("applied")).toBool())
            out << QStringLiteral("    Target SDK %1 (needs FW %1.00 or later)").arg(sc.value(QStringLiteral("target")).toInt());
        if (const QString s = eng.value(QStringLiteral("import_check")).toObject().value(QStringLiteral("summary")).toString(); !s.isEmpty())
            out << QStringLiteral("    ") + s;
        if (const QString zip = res.value(QStringLiteral("zip")).toObject().value(QStringLiteral("path")).toString(); !zip.isEmpty())
            out << QStringLiteral("    ZIP: %1").arg(QFileInfo(QDir::fromNativeSeparators(zip)).fileName());
        for (const QJsonValue& v : res.value(QStringLiteral("extra_builds")).toArray()) {
            const QJsonObject e = v.toObject();
            const QString h = e.value(QStringLiteral("headline")).toString();
            out << QStringLiteral("    Extra build %1: %2")
                       .arg(e.value(QStringLiteral("what")).toString(), h.isEmpty() ? e.value(QStringLiteral("status")).toString() : h)
                       .left(400);
        }
        if (const QString dlc = res.value(QStringLiteral("dlc")).toObject().value(QStringLiteral("output")).toString(); !dlc.isEmpty())
            out << QStringLiteral("    DLC: %1").arg(QFileInfo(QDir::fromNativeSeparators(dlc)).fileName());
        out << QString();
    }
    return n ? out.join(u'\n').trimmed() + u'\n' : QString();
}

void BackportPage::copySessionResults()
{
    const QString text = sessionResultsText(m_model->rows());
    if (text.isEmpty()) {
        Sheet::message(window(), QStringLiteral("Backport"), FW_TR("No game has a result yet in this session. Run a backport first."));
        return;
    }
    if (auto* cb = QApplication::clipboard())
        cb->setText(text);
    log(QStringLiteral("OK"), QStringLiteral("Copied this session's results to the clipboard"));
    emit toastRequested(Tone::Ok, FW_TR("Copied"), FW_TR("This session's results are on the clipboard, without folder paths."));
}

void BackportPage::restoreRow(const QString& key)
{
    const BackportRow* r = m_model->rowByKey(key);
    if (!r || !idleForNewWork())
        return;
    const QString journal = r->game.appliedRecord.value(QStringLiteral("journal")).toString();
    const QString path = r->game.path;
    if (journal.isEmpty() || !QFileInfo(journal).isFile()) {
        const QString dir = QDir::toNativeSeparators(r->game.appliedRecord.value(QStringLiteral("backup_dir")).toString());
        Sheet::message(window(), FW_TR("Restore"),
                       (dir.isEmpty() ? FW_TR("The backup of this game's original files cannot be found.")
                                      : FW_TR("The backup of this game's original files cannot be found:\n%1").arg(dir))
                           + QStringLiteral("\n\n")
                           + FW_TR("If it is on a drive that is not connected, connect that drive and open this menu again. If the "
                                   "backup was moved, use Restore originals from a backup… (Backups & support) and choose its folder."),
                       Sheet::Icon::Info);
        return;
    }
    const QString run = QDir::toNativeSeparators(QFileInfo(journal).absolutePath());
    QPointer<BackportPage> self(this);
    if (!Sheet::confirm(window(), FW_TR("Restore original files?"),
                        FW_TR("Restore the original files of\n%1\nfrom\n%2?\n\nFiles the backport added are removed only if they are unchanged.")
                            .arg(path, run),
                        FW_TR("Cancel"), FW_TR("Restore"), true, Sheet::Icon::Warning))
        return;
    if (self)
        runRestore(run);
}

// ---- the checks before a run --------------------------------------------------------------------

QStringList BackportPage::shownOrAll(const QStringList& keys)
{
    if (m_search->text().trimmed().isEmpty())
        return keys;
    QSet<QString> visible;
    for (int i = 0; i < m_proxy->rowCount(); ++i)
        visible.insert(m_model->rows()[size_t(m_proxy->mapToSource(m_proxy->index(i, 0)).row())].game.key);
    QStringList shown;
    for (const QString& k : keys)
        if (visible.contains(k))
            shown << k;
    const int hidden = int(keys.size() - shown.size());
    if (hidden == 0)
        return keys;
    if (shown.isEmpty()) {
        return Sheet::confirm(window(), QStringLiteral("Backport"),
                              keys.size() == 1 ? FW_TR("The search hides the ticked game.") + QStringLiteral("\n\n") + FW_TR("Build it anyway?")
                                               : FW_TR("The search hides all %1 ticked games.").arg(keys.size()) + QStringLiteral("\n\n")
                                      + FW_TR("Build them anyway?"),
                              FW_TR("No"), FW_TR("Build"), false, Sheet::Icon::Info)
            ? keys
            : QStringList();
    }
    auto* s = new Sheet(window(), QStringLiteral("Backport"), Sheet::Icon::Info);
    s->addText(FW_TR("The search hides %1 of the %2 ticked games.").arg(hidden).arg(keys.size()));
    s->addButton(FW_TR("Cancel"), Sheet::Role::Safe);
    s->addButton(FW_TR("Build all %1").arg(keys.size()), Sheet::Role::Safe);
    s->addButton(FW_TR("Build only the %1 shown").arg(shown.size()), Sheet::Role::Primary);
    const int answer = s->exec();
    if (answer == 2) {
        log(QStringLiteral("INFO"), QStringLiteral("Building only the %1 game(s) the search shows; %2 ticked game(s) it hides are left out").arg(shown.size()).arg(hidden));
        return shown;
    }
    return answer == 1 ? keys : QStringList();
}

void BackportPage::stopBeforeRun(const QString& why)
{
    setRunState(RunState::Idle);
    showEngineState();
    if (!why.isEmpty())
        log(QStringLiteral("INFO"), why);
    if (m_repairStage == RepairStage::Backporting)
        endRepair(QStringLiteral("backport"), QStringLiteral("failed"), FW_TR_NOOP("The backport did not start: see the Backport tab."));
}

void BackportPage::startChecks(const QStringList& keys)
{
    struct In {
        bp::Game game;
        bool dump = false;
    };
    QList<In> games;
    QStringList dirs;
    for (const QString& k : keys) {
        const BackportRow* r = m_model->rowByKey(k);
        if (!r)
            continue;
        games.append({r->game, !r->game.isPackage && !m_dumpsSeen.contains(k)});
        m_dumpsSeen.insert(k);
        dirs << r->game.path;
    }
    const int target = targetSdk();
    const bool raise = sdkRaiseAllowed();
    const QString out = m_settings.outputDir, bak = m_settings.backupDir, cli = fpkgCliToUse(m_settings.fpkgCli);
    QPointer<BackportPage> self(this);
    (void)QtConcurrent::run([self, games, dirs, keys, target, raise, out, bak, cli, pre = preflightHook(), dumpFn = dumpCheckForTests()] {
        StartChecks c;
        bool stop = false;
        // First: a dump no build can be made from is named in seconds, not
        // minutes into its build. A folder without eboot.bin is left to the
        // destination check, which names it.
        for (const In& in : games) {
            if (!in.dump || !QFileInfo(QDir(in.game.path).filePath(QStringLiteral("eboot.bin"))).isFile())
                continue;
            try {
                auto rep = dumpFn ? dumpFn(in.game.path, in.game.sdk) : bp::dumpcheck::check(in.game.path, in.game.sdk, in.game.alreadyBackported);
                stop = stop || bp::dumpcheck::stops(rep);
                c.dumps.append({in.game.key, std::move(rep)});
            } catch (const std::exception& e) { // a drive that went away: the build's own checks still follow
                c.dumpErrors.append({in.game.key, QString::fromLocal8Bit(e.what())});
            }
        }
        if (!stop) {
            for (const In& in : games) {
                if (!bp::sdkCeiling(in.game.sdk, target, raise))
                    continue;
                // param.json's SDK can be lower than the one eboot.bin is built for.
                bp::Game g = in.game;
                bp::liftSdkFromEboot(g);
                c.read.insert(g.key, g);
                if (bp::sdkCeiling(g.sdk, target, raise))
                    c.aboveOwnSdk << g.key;
            }
            if (c.aboveOwnSdk.isEmpty()) {
                c.destinations = true;
                c.pf = pre ? pre(out, bak, dirs) : bp::preflight(out, bak, dirs, nullptr, cli);
            }
        }
        QMetaObject::invokeMethod(qApp, [self, c, keys] {
            if (self)
                self->startChecksDone(c, keys);
        });
    });
}

void BackportPage::startChecksDone(const StartChecks& c, const QStringList& keys)
{
    if (!isPreflight())
        return;
    for (const auto& [key, why] : c.dumpErrors)
        if (const BackportRow* r = m_model->rowByKey(key))
            log(QStringLiteral("WARN"), QStringLiteral("%1: the dump check could not be made (%2)").arg(nameAndId(*r), why));
    showDumpReports(c.dumps);
    if (m_abortPreflight) { // the app is closing: no question, no run
        m_abortPreflight = false;
        stopBeforeRun(QStringLiteral("Run not started: the app is closing"));
        return;
    }
    QPointer<BackportPage> self(this);
    // `bad` cannot be built: the others may, when the user says so.
    auto goOnWithout = [&](const QStringList& bad, const QString& text, const QString& noneText) {
        QStringList rest;
        for (const QString& k : keys)
            if (!bad.contains(k))
                rest << k;
        if (rest.isEmpty()) {
            // A dump repair says it in its own report; nobody waits at this tab.
            if (m_repairStage == RepairStage::Backporting) {
                const BackportRow* r = m_model->rowByKey(m_repairKey);
                setRunState(RunState::Idle);
                showEngineState();
                endRepair(QStringLiteral("backport"), QStringLiteral("failed"), FW_TR_NOOP("The backport did not complete (%1): %2"),
                          {r ? r->status : QString(), r && !r->detail.isEmpty() ? r->detail : noneText});
                return QStringList();
            }
            stopBeforeRun({});
            Sheet::message(window(), QStringLiteral("Backport"), noneText, Sheet::Icon::Warning);
            return QStringList();
        }
        const bool go = Sheet::confirm(window(), QStringLiteral("Backport"), text + QStringLiteral("\n\n") + FW_TR("Build the others?"),
                                       FW_TR("No"), FW_TR("Build the others"), false, Sheet::Icon::Warning);
        if (!self || !isPreflight())
            return QStringList();
        if (!go || m_abortPreflight) {
            m_abortPreflight = false;
            stopBeforeRun(QStringLiteral("Run not started"));
            return QStringList();
        }
        return rest;
    };

    QStringList broken, lines;
    for (const auto& [key, rep] : c.dumps)
        if (bp::dumpcheck::stops(rep)) {
            broken << key;
            if (const BackportRow* r = m_model->rowByKey(key); r && broken.size() <= 4)
                lines << QStringLiteral("• %1: %2").arg(shownName(*r), bp::dumpcheck::stopText(rep).left(300));
        }
    if (!broken.isEmpty()) {
        if (broken.size() > 4)
            lines << QStringLiteral("• ") + FW_TR("… and %1 more (see Activity)").arg(broken.size() - 4);
        const QString names = lines.join(QStringLiteral("\n\n"));
        const QStringList rest = goOnWithout(broken, FW_TR("%1 of %2 ticked games cannot be built as they are:").arg(broken.size()).arg(keys.size())
                                                         + QStringLiteral("\n\n") + names,
                                             (broken.size() == 1 ? FW_TR("This game cannot be built as it is:")
                                                                 : FW_TR("None of the %1 ticked games can be built as they are:").arg(broken.size()))
                                                 + QStringLiteral("\n\n") + names);
        if (self && !rest.isEmpty())
            startChecks(rest);
        return;
    }

    // What eboot.bin says about each game's own SDK.
    for (auto it = c.read.begin(); it != c.read.end(); ++it)
        if (BackportRow* r = m_model->rowByKey(it.key())) {
            if (r->game.sdk != it.value().sdk)
                log(QStringLiteral("INFO"), QStringLiteral("%1: eboot.bin is built for SDK %2 (param.json says %3)")
                                                .arg(nameAndId(*r), it.value().sdk, r->game.sdk.isEmpty() ? QStringLiteral("nothing") : r->game.sdk));
            const QJsonObject applied = r->game.appliedRecord;
            r->game = it.value();
            r->game.appliedRecord = applied;
        }
    if (!c.read.isEmpty())
        markSdkLimits();
    if (!c.aboveOwnSdk.isEmpty()) {
        const int target = targetSdk();
        QStringList names;
        for (const QString& k : c.aboveOwnSdk)
            if (const BackportRow* r = m_model->rowByKey(k)) {
                log(QStringLiteral("WARN"), QStringLiteral("%1: Target SDK %2 is higher than this game's own SDK %3").arg(nameAndId(*r)).arg(target).arg(r->game.sdk));
                if (names.size() < 10)
                    names << QStringLiteral("• %1 (SDK %2)").arg(shownName(*r), r->game.sdk);
            }
        if (c.aboveOwnSdk.size() > names.size())
            names << QStringLiteral("• ") + FW_TR("… and %1 more").arg(c.aboveOwnSdk.size() - names.size());
        log(QStringLiteral("WARN"), QStringLiteral("%1 of %2 ticked games cannot be built with Target SDK %3 (above their own SDK)")
                                        .arg(c.aboveOwnSdk.size())
                                        .arg(keys.size())
                                        .arg(target));
        const QString why = FW_TR("%1 of %2 ticked games cannot be built with Target SDK %3, because a build cannot be made for an SDK "
                                  "above the game's own.")
                                .arg(c.aboveOwnSdk.size())
                                .arg(keys.size())
                                .arg(target)
            + QStringLiteral("\n\n") + names.join(u'\n');
        const QStringList rest = goOnWithout(c.aboveOwnSdk, why, why + QStringLiteral("\n\n") + FW_TR("Choose a lower Target SDK, then start again."));
        if (self && !rest.isEmpty())
            startChecks(rest);
        return;
    }
    QStringList dirs;
    for (const QString& k : keys)
        if (const BackportRow* r = m_model->rowByKey(k))
            dirs << r->game.path;
    preflightDone(c.pf, keys, dirs);
}

// The list and the log say what a dump check found: a stop as the row's state,
// a warning as a log line. A clean dump says nothing.
void BackportPage::showDumpReports(const QList<QPair<QString, bp::dumpcheck::Report>>& reports)
{
    for (const auto& [key, rep] : reports) {
        BackportRow* r = m_model->rowByKey(key);
        if (!r)
            continue;
        const QString name = nameAndId(*r);
        if (bp::dumpcheck::stops(rep)) {
            if (r->dumpStop || r->status == QLatin1String("Ready") || r->status.startsWith(QLatin1String("Needs SDK"))) {
                r->dumpStop = true;
                r->status = bp::dumpcheck::pill(rep);
                r->statusArg = 0;
                r->tone = QStringLiteral("warn");
                r->detail = bp::dumpcheck::stopText(rep);
            }
            log(QStringLiteral("WARN"), QStringLiteral("%1: %2").arg(name, rep.summary));
            for (const auto& f : rep.findings)
                if (f.level == QLatin1String("STOP"))
                    log(QStringLiteral("WARN"), QStringLiteral("    ") + f.text);
            continue;
        }
        if (r->dumpStop) {
            r->dumpStop = false;
            r->status = QStringLiteral("Ready");
            r->tone = QStringLiteral("idle");
            r->detail.clear();
        }
        for (const auto& f : rep.findings)
            if (f.level == QLatin1String("WARN"))
                log(QStringLiteral("WARN"), QStringLiteral("%1: %2").arg(name, f.text));
            else if (f.code == QLatin1String("KNOWN_PACKAGE_FILES")) // cut-off files a proven package is made from
                log(QStringLiteral("INFO"), QStringLiteral("%1: %2").arg(name, f.text));
    }
    if (!reports.isEmpty())
        m_model->allChanged();
}

// ---- the dump check on its own (no build, no engine) ----------------------------------------------

void BackportPage::checkDumps(const QStringList& keys)
{
    if (!idleForNewWork())
        return;
    QList<bp::Game> games;
    for (const QString& k : keys)
        if (const BackportRow* r = m_model->rowByKey(k); r && !r->game.isPackage)
            games << r->game;
    if (games.isEmpty()) {
        Sheet::message(window(), QStringLiteral("Backport"), FW_TR("Select at least one game in the Game library."));
        return;
    }
    if (!enterRunning(Kind::DumpCheck))
        return;
    setState(FW_TR("Checking game folders…"), Tone::Info);
    m_current->setFullText(FW_TR("Checking game folders…"));
    m_stage->setFullText({});
    m_bar->setFraction(0);
    m_percent->setText(QStringLiteral("0%"));
    log(QStringLiteral("INFO"), QStringLiteral("Dump check: %1 game folder(s)").arg(games.size()));
    auto cancel = std::make_shared<std::atomic_bool>(false);
    m_dumpCancel = cancel;
    QPointer<BackportPage> self(this);
    (void)QtConcurrent::run([self, games, cancel, dumpFn = dumpCheckForTests()] {
        QList<QPair<QString, bp::dumpcheck::Report>> done;
        QList<QPair<QString, QString>> errors;
        for (int i = 0; i < games.size() && !cancel->load(); ++i) {
            const bp::Game& g = games[i];
            try {
                auto rep = dumpFn ? dumpFn(g.path, g.sdk) : bp::dumpcheck::check(g.path, g.sdk, g.alreadyBackported, cancel.get());
                if (!cancel->load())
                    done.append({g.key, std::move(rep)});
            } catch (const std::exception& e) {
                errors.append({g.key, QString::fromLocal8Bit(e.what())});
            }
            QMetaObject::invokeMethod(qApp, [self, f = double(i + 1) / double(games.size())] {
                if (self && self->isRunning() && self->m_kind == Kind::DumpCheck) {
                    self->m_bar->setFraction(f);
                    self->m_percent->setText(QStringLiteral("%1%").arg(int(f * 100)));
                }
            });
        }
        QMetaObject::invokeMethod(qApp, [self, done, errors] {
            if (self)
                self->dumpChecksDone(done, errors);
        });
    });
}

void BackportPage::dumpChecksDone(const QList<QPair<QString, bp::dumpcheck::Report>>& reports, const QList<QPair<QString, QString>>& errors)
{
    const bool cancelled = isCancelling();
    m_dumpCancel.reset();
    setRunState(RunState::Idle);
    m_kind = Kind::Backport;
    updateButtons();
    showEngineState();
    m_current->setFullText(cancelled ? FW_TR("Dump check cancelled") : FW_TR("Dump check finished"));
    if (cancelled)
        log(QStringLiteral("WARN"), QStringLiteral("Dump check cancelled"));
    QStringList lines;
    for (const auto& [key, why] : errors)
        if (const BackportRow* r = m_model->rowByKey(key)) {
            log(QStringLiteral("WARN"), QStringLiteral("%1: the dump check could not be made (%2)").arg(nameAndId(*r), why));
            lines << QStringLiteral("Dump check: %1").arg(nameAndId(*r)) << QStringLiteral("The check could not be made (%1).").arg(why) << QString() << kRule << QString();
        }
    for (const auto& [key, rep] : reports)
        if (const BackportRow* r = m_model->rowByKey(key)) {
            if (rep.verdict == QLatin1String("OK"))
                log(QStringLiteral("OK"), QStringLiteral("%1: %2").arg(nameAndId(*r), rep.summary));
            else if (rep.verdict == QLatin1String("INCOMPLETE")) // part of the folder could not be read
                log(QStringLiteral("WARN"), QStringLiteral("%1: %2").arg(nameAndId(*r), rep.summary));
            lines << bp::dumpcheck::reportLines(rep, nameAndId(*r)) << QString() << kRule << QString();
        }
    showDumpReports(reports);
    updateStats();
    if (!lines.isEmpty())
        reportSheet(FW_TR("Game folder check"), i18n::translate(kDumpWhat), lines.mid(0, lines.size() - 3), QStringLiteral("Dump report copied."))->exec();
}

// ---- the import check ------------------------------------------------------------------------------

void BackportPage::checkImports(const QStringList& keys)
{
    if (!engineHasImportCheck() || !idleForNewWork() || !engineUsable() || !standaloneEngineIdle())
        return;
    const int sdk = targetSdk();
    std::vector<Item> items;
    for (const QString& k : keys) {
        const BackportRow* r = m_model->rowByKey(k);
        if (!r || r->game.isPackage || ownBackport(*r))
            continue;
        items.push_back({{{QStringLiteral("cmd"), QStringLiteral("check")},
                          {QStringLiteral("game"), QJsonObject{{QStringLiteral("path"), r->game.path},
                                                               {QStringLiteral("title_id"), r->game.titleId},
                                                               {QStringLiteral("title"), r->game.title},
                                                               {QStringLiteral("version"), r->game.version},
                                                               {QStringLiteral("sdk"), r->game.sdk},
                                                               {QStringLiteral("fw"), r->game.fw}}},
                          {QStringLiteral("options"), QJsonObject{{QStringLiteral("target_sdk"), sdk}}}},
                         k,
                         shownName(*r)});
    }
    if (items.empty()) {
        Sheet::message(window(), QStringLiteral("Backport"),
                       FW_TR("Tick the games to check first. They must be unmodified game folders: a game that is already backported has "
                             "its report in its menu after a build."));
        return;
    }
    QPointer<BackportPage> self(this);
    const bool go = Sheet::confirm(window(), FW_TR("Import check"),
                                   (items.size() == 1 ? FW_TR("Check the imports of 1 game for Target SDK %1?").arg(sdk)
                                                      : FW_TR("Check the imports of %1 games for Target SDK %2?").arg(items.size()).arg(sdk))
                                       + QStringLiteral("\n\n") + i18n::translate(kImportWhat),
                                   FW_TR("Cancel"), FW_TR("Check imports"), false, Sheet::Icon::Info);
    if (!self || !go || !isIdle())
        return;
    log(QStringLiteral("INFO"), QStringLiteral("Import check: %1 game(s), Target SDK %2").arg(items.size()).arg(sdk));
    startBatch(Kind::Check, std::move(items));
}

void BackportPage::importChecksDone(bool cancelled)
{
    if (cancelled)
        log(QStringLiteral("WARN"), QStringLiteral("Import check cancelled"));
    m_current->setFullText(cancelled ? FW_TR("Import check cancelled") : FW_TR("Import check finished"));
    QStringList lines;
    for (const auto& [item, res] : m_batchResults) {
        BackportRow* r = m_model->rowByKey(item.rowKey);
        const bool done = res.value(QStringLiteral("status")).toString() == QLatin1String("DONE");
        if (!r || (cancelled && !done))
            continue; // the reports that were finished before Cancel are still shown
        const QString name = nameAndId(*r);
        const QJsonObject rep = res.value(QStringLiteral("import_check")).toObject();
        if (done && !rep.isEmpty()) {
            r->importCheck = rep;
            const auto seen = bp::importcheck::badge(rep, m_settings.consoleFw);
            const QString summary = rep.value(QStringLiteral("summary")).toString();
            const bool more = !seen.text.isEmpty() && seen.verdict != QLatin1String(bp::importcheck::kAtRisk) && !summary.contains(seen.text);
            log(seen.level == QLatin1String("ok") ? QStringLiteral("OK") : QStringLiteral("WARN"),
                QStringLiteral("%1: %2").arg(name, summary) + (more ? QStringLiteral(" (%1)").arg(seen.text) : QString()));
            lines << bp::importcheck::reportLines(rep, name, m_settings.consoleFw);
            QStringList fixes;
            for (const QJsonValue& v : res.value(QStringLiteral("fixes")).toArray())
                if (!v.toString().isEmpty())
                    fixes << v.toString();
            if (!fixes.isEmpty())
                lines << QString() << QStringLiteral("Fixes the build would apply: %1").arg(fixes.join(QStringLiteral(", ")));
            for (const QJsonValue& v : res.value(QStringLiteral("notes")).toArray())
                if (!v.toString().isEmpty())
                    lines << v.toString();
            // What the game has for a PS5 Pro: facts, not a promise.
            r->proInfo = res.value(QStringLiteral("pro")).toObject().value(QStringLiteral("text")).toString();
            if (!r->proInfo.isEmpty()) {
                lines << QString() << r->proInfo;
                log(QStringLiteral("INFO"), QStringLiteral("    ") + r->proInfo);
            }
        } else {
            const QString headline = res.value(QStringLiteral("headline")).toString();
            log(QStringLiteral("WARN"), QStringLiteral("%1: %2").arg(name, headline));
            lines << QStringLiteral("Import check: %1").arg(name) << (headline.isEmpty() ? QStringLiteral("The check did not finish.") : headline);
        }
        lines << QString() << kRule << QString();
    }
    if (!lines.isEmpty())
        reportSheet(FW_TR("Import check"), i18n::translate(kImportAbout), lines.mid(0, lines.size() - 3), QStringLiteral("Import report copied."))->exec();
}

void BackportPage::showImportReport(const QString& key)
{
    const BackportRow* r = m_model->rowByKey(key);
    if (!r)
        return;
    QJsonObject rep = r->result.value(QStringLiteral("engine")).toObject().value(QStringLiteral("import_check")).toObject();
    if (rep.isEmpty())
        rep = r->importCheck;
    if (rep.isEmpty())
        return;
    QStringList lines = bp::importcheck::reportLines(rep, nameAndId(*r), m_settings.consoleFw);
    if (!r->proInfo.isEmpty())
        lines << QString() << r->proInfo;
    reportSheet(FW_TR("Import check"), i18n::translate(kImportAbout), lines, QStringLiteral("Import report copied."))->exec();
}

Sheet* BackportPage::reportSheet(const QString& title, const QString& about, const QStringList& lines, const QString& copiedLine)
{
    auto* s = new Sheet(window(), title, Sheet::Icon::None, size::dialogWide);
    s->addPlainText(about);
    auto* text = new QTextEdit(s);
    text->setReadOnly(true);
    text->setAccessibleName(title);
    text->setMinimumHeight(340);
    text->setPlainText(lines.join(u'\n'));
    text->setStyleSheet(QStringLiteral("QTextEdit{background:%1;border:1px solid %2;border-radius:10px;}").arg(hex(color::field_bg), hex(color::border_2)));
    keepLeftToRight(text); // English report text in any language
    s->body()->addWidget(text);
    const QString copied = lines.join(u'\n')
        + QStringLiteral("\n\n(Checked by exFAT Image Builder with the PS5 Backport engine %1)").arg(QLatin1String(bp::kEngineVersion));
    auto* copy = s->addButton(FW_TR("Copy text"), Sheet::Role::Aside);
    connect(copy, &QPushButton::clicked, s, [this, copy, copied, copiedLine] {
        if (auto* cb = QApplication::clipboard())
            cb->setText(copied);
        copy->setText(FW_TR("Copied"));
        QTimer::singleShot(1500, copy, [copy] { copy->setText(FW_TR("Copy text")); });
        log(QStringLiteral("OK"), copiedLine);
    });
    s->addButton(FW_TR("Close"), Sheet::Role::Close);
    return s;
}

// The import check's question before an at-risk game is patched. Buttons: 0
// Skip this game (also Esc), 1 Build all (only when another game follows), last
// Build anyway.
Sheet* BackportPage::importQuestionSheet(const QString& name, const QJsonObject& ev, bool moreFollow)
{
    auto* s = new Sheet(window(), FW_TR("Import check · %1").arg(name), Sheet::Icon::Warning, size::dialogWide);
    s->setObjectName(QStringLiteral("import-question"));
    QString said = ev.value(QStringLiteral("summary")).toString();
    if (said.isEmpty())
        said = FW_TR("The game imports a function that some firmware in the chosen range does not have.");
    if (const QString head = QStringLiteral("Import check: "); said.startsWith(head)) { // the title says it
        said = said.mid(head.size());
        said[0] = said[0].toUpper();
    }
    s->addPlainText(said);
    if (const QString hint = bp::importcheck::questionSdkHint(ev.value(QStringLiteral("sdk_hint")).toObject()); !hint.isEmpty())
        s->addPlainText(hint);
    if (const QString console = ev.value(QStringLiteral("console")).toString(); !console.isEmpty())
        s->addPlainText(console); // what holds for the user's own firmware
    const QString verdict = ev.value(QStringLiteral("verdict")).toString();
    const bool unsure = verdict == QLatin1String(bp::importcheck::kIncomplete) || verdict == QLatin1String(bp::importcheck::kUnknown)
        || verdict == QLatin1String(bp::importcheck::kNotChecked);
    s->addPlainText(i18n::translate(unsure ? kUnsureWhy : kRiskWhy));
    s->addButton(FW_TR("Skip this game"), Sheet::Role::Close); // the default and Esc: a stray key builds nothing
    if (moreFollow)
        s->addButton(FW_TR("Build all, don't ask again in this run"), Sheet::Role::Safe);
    s->addButton(FW_TR("Build anyway"), Sheet::Role::Safe);
    return s;
}

void BackportPage::onQuestion(bp::Worker* worker, const QJsonObject& ev)
{
    // The one question there is. Anything else, or a run that is being
    // cancelled, is answered so that nothing is built.
    if (ev.value(QStringLiteral("kind")).toString() != QLatin1String("import_risk") || m_runState != RunState::Running
        || m_kind != Kind::Backport) {
        worker->answer(QStringLiteral("cancel"));
        return;
    }
    if (m_buildAtRisk) {
        worker->answer(QStringLiteral("build"));
        return;
    }
    const BackportRow* r = m_model->rowByKey(m_runRowKey);
    QString name = r ? shownName(*r) : ev.value(QStringLiteral("title")).toString();
    if (name.isEmpty())
        name = FW_TR("this game");
    const bool more = m_runIndex + 1 < int(m_runKeys.size());
    auto* s = importQuestionSheet(name, ev, more);
    m_question = s;
    m_questionClock.start();
    setState(FW_TR("Waiting for your answer"), Tone::Warn);
    log(QStringLiteral("INFO"), QStringLiteral("%1: waiting for your answer (import check)").arg(name));
    // Shown without a nested event loop: the worker's output goes on being read.
    connect(s, &Sheet::finished, this, [this, w = QPointer<bp::Worker>(worker), more](int choice) {
        m_question.clear();
        m_questionMs += m_questionClock.elapsed();
        const bool cancelled = m_runState != RunState::Running;
        const bool all = more && choice == 1;
        const bool build = all || choice == (more ? 2 : 1);
        if (all)
            m_buildAtRisk = true;
        if (w)
            w->answer(cancelled ? QStringLiteral("cancel") : build ? QStringLiteral("build") : QStringLiteral("skip"));
        if (!cancelled)
            setState(FW_TR("Running"), Tone::Info);
    });
    s->open();
    QApplication::alert(window()); // the run stands still until it is answered
}

void BackportPage::closeQuestion()
{
    if (m_question)
        m_question->close(-1);
}

} // namespace fw::pages
