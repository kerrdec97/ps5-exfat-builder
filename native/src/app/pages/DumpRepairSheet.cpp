#include "app/pages/DumpRepairSheet.h"

#include "app/services/DumpRepair.h"
#include "core/FileUtil.h"
#include "core/Tr.h"

#include <QComboBox>
#include <QHash>
#include <QJsonArray>
#include <QLabel>
#include <QVBoxLayout>

namespace fw::pages {

using namespace ui;
using namespace theme;

namespace {

constexpr int kShownPaths = 8;   // junk paths listed by name
constexpr int kShownIssues = 10; // files to replace, names to change

// The Backport tab's options that reach the backport, in words.
QString optionsLine(const QJsonObject& o)
{
    QStringList parts;
    if (o.value(QStringLiteral("proFix")).toBool())
        parts << FW_TR("PS5 Pro GPU fix");
    if (o.value(QStringLiteral("proBuild")).toBool())
        parts << FW_TR("PS5 Pro console");
    if (o.value(QStringLiteral("offline")).toBool())
        parts << FW_TR("Offline mode");
    return parts.join(QStringLiteral(", "));
}

} // namespace

DumpRepairSheet::DumpRepairSheet(QWidget* host, Planner planner, int firmware, const QJsonObject& options)
    : Sheet(host, FW_TR("Repair the dump"), Icon::None, size::dialogWide), m_planner(std::move(planner)), m_options(options)
{
    m_plan = m_planner(firmware, true);
    setTitle(FW_TR("Repair %1").arg(m_plan.title));
    addText(FW_TR("These steps run one after the other. Nothing in the dump changes before you click Repair; afterwards the "
                  "dump is checked again and the new result opens."));

    // The firmware the backport is for, and the switch that leaves it out.
    auto* choose = new QWidget(this);
    auto* ch = vbox(choose, space::sm); // one above the other: a long translation is never cut
    m_firmware = new QComboBox(choose);
    for (int fw = tools::kRepairMinSdk; fw <= tools::kRepairMaxSdk; ++fw)
        m_firmware->addItem(FW_TR("%1.xx").arg(fw), fw);
    m_firmware->setCurrentIndex(std::max(0, m_firmware->findData(m_plan.firmware)));
    m_firmware->setAccessibleName(FW_TR("Your console's firmware"));
    m_firmware->setToolTip(FW_TR("The backport is built for this firmware: the highest Target SDK that loads on it and that the "
                                 "game allows. A game that already runs on it is not backported."));
    ch->addWidget(field(FW_TR("Your console's firmware"), m_firmware, {}, choose));
    m_backportRow = new QWidget(choose);
    auto* bh = hbox(m_backportRow, space::md);
    auto* bl = label(FW_TR("Backport for this firmware"), TextStyle::Body, color::fg_1, m_backportRow);
    bl->setWordWrap(true);
    m_backport = new Switch(m_backportRow);
    m_backport->setChecked(true);
    m_backport->setAccessibleName(FW_TR("Backport for this firmware"));
    bh->addWidget(bl, 1);
    bh->addWidget(m_backport, 0, Qt::AlignVCenter);
    ch->addWidget(m_backportRow);
    body()->addWidget(choose);
    choose->setVisible(m_plan.ps5 && !m_plan.severalGames);

    m_view = new QWidget(this);
    vbox(m_view, space::sm);
    body()->addWidget(m_view);

    addButton(FW_TR("Cancel"), Role::Safe);
    m_repair = addButton(FW_TR("Repair"), Role::Primary);
    m_repair->setObjectName(QStringLiteral("dump-repair-start"));
    connect(m_firmware, &QComboBox::currentIndexChanged, this, [this](int) { refresh(); });
    connect(m_backport, &QAbstractButton::toggled, this, [this](bool) { refresh(); });
    refresh();
}

int DumpRepairSheet::firmware() const { return m_firmware->currentData().toInt(); }

bool DumpRepairSheet::backportWanted() const { return m_backport->isChecked(); }

void DumpRepairSheet::refresh()
{
    m_plan = m_planner(firmware(), backportWanted());
    const tools::DumpRepairPlan& p = m_plan;
    auto* lay = qobject_cast<QVBoxLayout*>(m_view->layout());
    while (QLayoutItem* item = lay->takeAt(0)) {
        delete item->widget(); // not a sender: the combo box and the switch live outside the view
        delete item;
    }
    const auto heading = [&](const QString& text) {
        auto* h = label(text, TextStyle::BodyStrong, color::fg_0, m_view);
        h->setObjectName(QStringLiteral("repair-text"));
        lay->addWidget(h);
    };
    const auto line = [&](const QString& text, const QColor& c = color::fg_1) {
        auto* l = label(text, TextStyle::Body, c, m_view);
        l->setWordWrap(true);
        l->setObjectName(QStringLiteral("repair-text"));
        lay->addWidget(l);
    };
    const auto note = [&](const QString& text) {
        auto* l = caption(text, m_view);
        l->setWordWrap(true);
        l->setObjectName(QStringLiteral("repair-text"));
        lay->addWidget(l);
    };
    // Paths come from the dump: shown literally, in the mono font.
    const auto paths = [&](const QStringList& list, qint64 total) {
        QStringList shown = list.mid(0, kShownPaths);
        if (total > shown.size())
            shown << FW_TR("… and %1 more").arg(formatCount(total - shown.size()));
        auto* l = monoLabel(shown.join(u'\n'), m_view, color::fg_2);
        l->setObjectName(QStringLiteral("repair-text"));
        keepLeftToRight(l);
        lay->addWidget(l);
    };

    if (p.severalGames) {
        line(FW_TR("This folder holds several games: check and repair each game by itself."), color::warn_hi);
        m_repair->setEnabled(false);
        refit();
        return;
    }

    // 1. Junk and leftovers.
    heading(FW_TR("1 · Junk and leftovers"));
    if (p.junk.isEmpty()) {
        note(FW_TR("None found."));
    } else {
        line(p.junk.size() == 1 ? FW_TR("1 item goes to the %1:").arg(repair::trashName())
                                : FW_TR("%1 items go to the %2:").arg(formatCount(p.junk.size()), repair::trashName()));
        paths(p.junk, p.junk.size());
        note(FW_TR("Nothing is deleted. Where the drive has no %1 (some network and USB drives), they stay where they are and are "
                   "listed afterwards.")
                 .arg(repair::trashName()));
        if (!p.junkComplete)
            note(FW_TR("The check counted %1; these are the ones it listed. Check the dump again for the rest.").arg(formatCount(p.junkCount)));
    }

    // 2. Backport state.
    heading(FW_TR("2 · Backport"));
    const QString backupDir = m_options.value(QStringLiteral("backupDir")).toString();
    if (p.restore)
        line(FW_TR("Restore the original files from the app's backup in %1, as the Backport tab does. Files the backport added are "
                   "removed only if they are unchanged. A restore cannot be stopped once it has started.")
                 .arg(nativePath(p.backupRun)));
    if (p.backport) {
        line((p.restore ? FW_TR("Then backport for firmware %1.xx with the bundled engine: an SDK %2 build, applied to the game folder. "
                                "The originals of the files it replaces are first backed up in %3.")
                        : FW_TR("Backport for firmware %1.xx with the bundled engine: an SDK %2 build, applied to the game folder. The "
                                "originals of the files it replaces are first backed up in %3."))
                 .arg(p.firmware)
                 .arg(p.targetSdk)
                 .arg(backupDir.isEmpty() ? FW_TR("the Backport tab's backup folder") : nativePath(backupDir)));
        if (const QString o = optionsLine(m_options); !o.isEmpty())
            note(FW_TR("Options from the Backport tab: %1.").arg(o));
        if (p.targetSdk < p.firmware)
            note(FW_TR("SDK %1 is the game's own; a build is never made for an SDK above it.").arg(p.targetSdk));
        note(FW_TR("The Backport tab shows the progress; Cancel there stops the backport."));
        if (backupDir.isEmpty() || m_options.value(QStringLiteral("outputDir")).toString().isEmpty())
            line(FW_TR("The Backport tab has no folders for its ZIPs and backups yet: choose them there (Save to) first, or the backport "
                       "cannot start."),
                 color::warn_hi);
    } else if (!p.ps5) {
        note(FW_TR("Only PS5 games are backported."));
    } else if (p.blocked()) {
        line(FW_TR("Not backported: the dump needs new copies of the files listed below first. A backport of a broken dump only "
                   "wastes your time."),
             color::warn_hi);
    } else if (!backportWanted()) {
        note(FW_TR("Backport left out."));
    } else if (tools::runsOnFirmware(p.requiredFirmware, p.firmware)) {
        note(FW_TR("No backport needed: the game needs firmware %1, which a console on %2.xx runs as it is.").arg(p.requiredFirmware).arg(p.firmware));
    }
    if (!p.restore && !p.backport && p.ps5 && !p.blocked())
        note(FW_TR("The executables stay as they are."));
    m_backportRow->setEnabled(p.ps5 && !p.blocked());

    // 3. What cannot be repaired here.
    std::vector<tools::RepairIssue> copy = p.needsCopy;
    if (!copy.empty() || !p.byHand.empty())
        heading(FW_TR("3 · Not repaired here"));
    const auto issues = [&](const std::vector<tools::RepairIssue>& list) {
        QStringList shown;
        qint64 total = 0;
        for (const tools::RepairIssue& i : list) {
            total += 1;
            if (shown.size() < kShownIssues)
                shown << (i.path.isEmpty() || i.message.contains(i.path) ? i.message : QStringLiteral("%1 · %2").arg(i.path, i.message)); // the message may name the file already
        }
        // A code the check counted more often than it listed.
        QHash<QString, qint64> listed, counted;
        for (const tools::RepairIssue& i : list) {
            ++listed[i.code];
            counted[i.code] = i.count;
        }
        for (auto it = counted.cbegin(); it != counted.cend(); ++it)
            total += std::max<qint64>(0, it.value() - listed.value(it.key()));
        if (total > shown.size())
            shown << FW_TR("… and %1 more").arg(formatCount(total - shown.size()));
        auto* l = label(shown.join(u'\n'), TextStyle::Caption, color::fg_2, m_view);
        l->setWordWrap(true);
        l->setObjectName(QStringLiteral("repair-text"));
        lay->addWidget(l);
    };
    if (!copy.empty()) {
        line(FW_TR("Needs a new copy of these files from the original dump:"));
        issues(copy);
    }
    if (!p.byHand.empty()) {
        line(FW_TR("Names and folders to put right by hand (renaming a game's files here could break it):"));
        issues(p.byHand);
    }

    m_repair->setEnabled(p.hasWork());
    m_repair->setToolTip(p.hasWork() ? QString() : FW_TR("Nothing in this dump can be repaired automatically."));
    if (!p.hasWork())
        note(FW_TR("Nothing in this dump can be repaired automatically."));
    if (isVisible())
        refit();
}

QStringList DumpRepairSheet::shownTexts() const
{
    QStringList out;
    for (auto* l : m_view->findChildren<QLabel*>(QStringLiteral("repair-text")))
        if (!l->text().isEmpty())
            out << l->text();
    return out;
}

QJsonObject DumpRepairSheet::demoDetails()
{
    const auto finding = [](const char* severity, const char* code, const char* path, const char* message) {
        QJsonObject f{{QStringLiteral("severity"), QString::fromLatin1(severity)},
                      {QStringLiteral("code"), QString::fromLatin1(code)},
                      {QStringLiteral("message"), QString::fromUtf8(message)}};
        if (*path)
            f.insert(QStringLiteral("path"), QString::fromLatin1(path));
        return f;
    };
    const QJsonArray findings{
        finding("warning", "icon-missing", "sce_sys/icon0.png", "sce_sys/icon0.png is missing: the game shows without its cover."),
        finding("warning", "fakelib-eboot-not-signed", "eboot.bin",
                "fakelib is present but eboot.bin is not fake-signed (it is a plain ELF): a half-finished or half-restored backport."),
        finding("info", "junk-files", "", "3 files the game does not need."),
    };
    const QJsonObject byCode{{QStringLiteral("icon-missing"), 1}, {QStringLiteral("fakelib-eboot-not-signed"), 1}, {QStringLiteral("junk-files"), 3}};
    const QJsonObject facts{{QStringLiteral("platform"), QStringLiteral("PS5")},
                            {QStringLiteral("titleId"), QStringLiteral("PPSA01325")},
                            {QStringLiteral("title"), QStringLiteral("Astro Bot")},
                            {QStringLiteral("paramSdk"), QStringLiteral("9.00")},
                            {QStringLiteral("requiredFirmware"), QStringLiteral("9.00")},
                            {QStringLiteral("backportState"), QStringLiteral("backported")},
                            {QStringLiteral("gameFolder"), QString()}};
    const QJsonObject repair{{QStringLiteral("junk"), QJsonArray{QStringLiteral("Thumbs.db"), QStringLiteral("__MACOSX"), QStringLiteral("data/._movie.bk2")}},
                             {QStringLiteral("junkComplete"), true}};
    return QJsonObject{{QStringLiteral("folder"), QStringLiteral("D:/Games/PPSA01325 Astro Bot (01.002.000)")},
                       {QStringLiteral("findings"), findings},
                       {QStringLiteral("counts"), QJsonObject{{QStringLiteral("byCode"), byCode}}},
                       {QStringLiteral("facts"), facts},
                       {QStringLiteral("repair"), repair}};
}

} // namespace fw::pages
