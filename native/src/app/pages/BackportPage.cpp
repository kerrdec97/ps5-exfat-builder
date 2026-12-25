#include "app/pages/BackportPage.h"

#include "app/AppContext.h"
#include "app/backport/BackportConsoleFw.h"
#include "app/backport/BackportDlc.h"
#include "app/backport/BackportImportCheck.h"
#include "app/backport/EngineLock.h"
#include "app/services/DumpRepair.h"
#include "app/services/LiveKlog.h"
#include "app/ui/Icons.h"
#include "app/ui/Sheet.h"
#include "core/FileUtil.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Tr.h"
#include "engines/dlc/DlcSettings.h"

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDesktopServices>
#include <QDir>
#include <QElapsedTimer>
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLineEdit>
#include <QListWidget>
#include <QLocale>
#include <QShortcut>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QProcess>
#include <QRegularExpression>
#include <QScrollArea>
#include <QScopeGuard>
#include <QScrollBar>
#include <QSpinBox>
#include <QStyledItemDelegate>
#include <QTableView>
#include <QTextEdit>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <optional>
#include <utility>

namespace fw::pages {

using namespace ui;
using namespace theme;

namespace {

// The page's names for the engine lock (app/backport/EngineLock.h): its runs
// (from the destination check to Idle again) and the engine's selftest.
const QString kLockOwner = QStringLiteral("page");
const QString kSelftestLockOwner = QStringLiteral("page-selftest");

// ---- texts (PS5 Backport GUI 0.3.4, gui.py / pssr2_text.py) ------------------------------

const QString kSdkTip =
    FW_TR_NOOP("The SDK version written into the game's executables. SDK 4 loads on firmware 4.00 and later and is always "
               "available; an SDK N build only loads on firmware N.00 and later. Targets 5 to 13 cannot be higher than the game's "
               "own SDK. An SDK N build is planned for firmware N.00+: FW4-only fixes that the native firmware no longer needs are "
               "left out, so the game keeps its native behaviour there. Of the two FW4 save-data fixes, one is left out from SDK 6 "
               "and the other from SDK 7; an SDK 5 build still has both.");
const QString kSdkHelp =
    FW_TR_NOOP("Your console's SDK is the first number of its firmware: FW 9.60 is SDK 9, FW 10.01 is SDK 10, FW 13.60 is SDK 13. "
               "The firmware is in the console's Settings > System > System Software. An SDK N build loads on firmware N.00 and "
               "later only, so never choose a Target SDK above your console's.\n\n"
               "SDK 4 loads on every firmware from 4.00, so one SDK 4 package can do for several consoles, and for most games that "
               "works. Not for every game: some stop on firmware 5.00 and later with SDK 4 (for example a GPU fault in Phantom "
               "Blade Zero and Star Wars Galactic Racer) and run once they are built with a higher Target SDK.\n\n"
               "If a game fails with SDK 4 on a console with firmware 5.00 or later, build it again with a higher Target SDK, up to "
               "your console's own SDK, before you report it. Set your console's firmware under Backport settings and the line under Target "
               "SDK says which builds load on it.");
const QString kApplyTip =
    FW_TR_NOOP("After the backport is built and verified and the originals are backed up and verified, copy only the backport files "
               "into the selected game folders. You will be asked to confirm first.");
const QString kFakelibTip =
    FW_TR_NOOP("Replace the AMPR / PlayGo libraries in the ticked games' backports (or in a backport ZIP / folder you choose) with "
               "known-good ones. For dumps whose own libraries stop the game right after launch (0xa0020104) or leave it without "
               "content or audio. The executables are not touched.");
const QString kBlackScreenNotice =
    FW_TR_NOOP("Set Target SDK to 5 (or higher) and backport the unmodified game again. This has fixed some games. Keep the FW 4xx "
               "ZIP for FW 4.xx consoles. A rebuild of an old FW 4xx ZIP (More tools) keeps its FW 4.xx save fixes.");
const QString kSdkRebuildCaveat =
    FW_TR_NOOP("Rebuilt from an existing FW 4xx ZIP, so every FW 4.xx fix in it is kept, including save fixes that can break saving "
               "on newer firmware. If saving fails, backport the unmodified game again with Target SDK set.");
const QString kPssr2Tip =
    FW_TR_NOOP("PS5 Pro build. For a game that declares PS5 Pro support, the backport ZIP is built as a Pro-only ZIP named '... PS5 "
               "Pro backport files.zip': the game's own Pro checks (IsTrinityMode, GetOperationMode, sceAgcGetIsTrinityMode) answer "
               "Pro on every Pro firmware from 9.00, and a game that uses PSSR gets the Pro libScePsml.sprx with the model the game "
               "declares. A game without PSSR gets only the eboot.bin change. A game that declares no PS5 Pro support keeps the "
               "normal ZIP with a note: a PS5 Pro runs it in base mode, so there is nothing to force. Install only on a PS5 Pro with "
               "firmware 9.00 or later; base PS5 consoles use the normal FW 4xx ZIP. The same changes are confirmed working on Black "
               "Flag, UFC 6, F1 25 and Ghost of Yotei (Pro 13.20); every other game needs a console test. In every test so far the "
               "game kept its original PSSR model and testers saw no image change from the PSSR part.");

QString tip(const QString& t)
{
    return QStringLiteral("<p style='white-space:normal'>%1</p>").arg(i18n::translate(t).toHtmlEscaped());
}

QString nameOr(const BackportRow& r)
{
    return r.game.title.isEmpty() ? r.game.path : r.game.title;
}
// "1 game" / "3 games".
QString counted(qsizetype n, const QString& one, const QString& many)
{
    return QStringLiteral("%1 %2").arg(n).arg(n == 1 ? one : many);
}

QString idOr(const BackportRow& r, const QString& fallback = QStringLiteral("no PPSA"))
{
    return r.game.titleId.isEmpty() ? fallback : r.game.titleId;
}

BackportPage::PreflightFn& preflightForTests()
{
    static BackportPage::PreflightFn fn;
    return fn;
}

// Row states that are decided by the folder and the options, not by a run.
const QString kNeedsSdk = FW_TR_NOOP("Needs SDK ≤ %1");
const QString kRestoreNeeded = FW_TR_NOOP("Restore needed");
// The words of PS5 Backport GUI 0.3.5-test4 (gui.py OFFLINE_TIP).
const QString kOfflineTip =
    FW_TR_NOOP("Offline mode: the game is told that the network is down, so it should skip the PSN sign-in and start on its "
               "offline path. It works only where the engine finds the game's own network check; the result of each game "
               "says whether it was applied, or why not. Proved on one game so far for a PSN-only sign-in (You Suck At Parking); "
               "the same change also runs in the working backports of Rogue PoP and MONOPOLY. Online features (multiplayer, "
               "account sign-in) stay off on every firmware, also with a working connection. It is off again at every start.");
// PS5 Backport GUI 0.3.6 (gui.py TOOLS_BTN_TIP, PKG_SDK_REBUILD, NEXT_COPY, NEXT_APPLIED).
const QString kToolsTip =
    FW_TR_NOOP("Work on a backport ZIP or an already backported game folder that you choose: rebuild a FW 4xx ZIP with the Target "
               "SDK, make a PS5 Pro build, or switch the AMPR / PlayGo libraries; and check the ticked games without building them. "
               "For a game in the list that already has its backport, right-click the game.");
QString pkgSdkRebuild(int n)
{
    return QStringLiteral("a game package has no game folder to take the unchanged executables from: choose Target SDK %1 and start "
                          "the backport again (it builds every executable for SDK %1 from the package)")
        .arg(n);
}
const QString kNextCopy =
    QStringLiteral("Next: copy everything inside each backport ZIP over the game's folder on the console (or its USB drive), replacing "
                   "files with the same name. Keep the folder's other files: do not delete its fakelib folder first.");
const QString kNextApplied =
    QStringLiteral("The applied game folders on this PC now hold the backport: copy them to the console as usual.");

// A step of a run by its name in the window (gui.py STEP_NAMES).
QString stepName(const QString& key)
{
    static const QHash<QString, QString> names = {
        {QStringLiteral("generate"), FW_TR_NOOP("Build")},
        {QStringLiteral("verify"), FW_TR_NOOP("Checks")},
        {QStringLiteral("export"), FW_TR_NOOP("Backport files")},
        {QStringLiteral("backup"), FW_TR_NOOP("Backup of originals")},
        {QStringLiteral("zip"), FW_TR_NOOP("Backport ZIP")},
        {QStringLiteral("originals_zip"), FW_TR_NOOP("Originals ZIP")},
        {QStringLiteral("apply"), FW_TR_NOOP("Apply to the game folder")},
        {QStringLiteral("update_pkg"), FW_TR_NOOP("Update package (.pkg)")}};
    return names.value(key, key);
}

// "m:ss", or "h:mm:ss" from an hour; "" for anything that is not a number of seconds.
QString clockText(const QJsonValue& seconds)
{
    if (!seconds.isDouble() || !(seconds.toDouble() >= 0))
        return {};
    const qint64 t = qRound64(seconds.toDouble());
    const QString tail = QStringLiteral("%1").arg(t % 60, 2, 10, QLatin1Char('0'));
    return t >= 3600 ? QStringLiteral("%1:%2:%3").arg(t / 3600).arg(t / 60 % 60, 2, 10, QLatin1Char('0')).arg(tail)
                     : QStringLiteral("%1:%2").arg(t / 60).arg(tail);
}

// The folder to open for a game: its folder, or the one that holds its package.
QString gamePlace(const bp::Game& g) { return g.isPackage ? QFileInfo(g.path).absolutePath() : g.path; }

// A backport ZIP that is an SDK 5 or higher build ("FW 9xx+ ..."): the engine
// rebuilds FW 4xx ZIPs only.
bool isSdkBuildZip(const QString& path)
{
    static const QRegularExpression re(QStringLiteral("^FW (\\d+)(?:xx)?\\s*\\+"), QRegularExpression::CaseInsensitiveOption);
    return re.match(QFileInfo(path).fileName()).hasMatch();
}

// The words of PS5 Backport GUI 0.3.5-test5 (gui.py DLC_BTN_TIP, DLC_WHEN,
// DLC_MANUAL, the fakelib dialog's AppContent box; pssr2_text OPTION_*, TIP).
const QString kDlcTip =
    FW_TR_NOOP("Add your DLC to the ticked games' backports (or to a backport ZIP / folder you choose). The program finds the game's "
               "DLC for you, from the game's files, the PlayStation Store and ProsperoPatches, and adds the dlc_emu libraries with "
               "that list. The executables are not touched, so a game that also needs a patch to its eboot.bin (Street Fighter 6, "
               "Invincible VS) still needs that fix by hand.");
const QString kDlcWhen =
    FW_TR_NOOP("A backup keeps the game but not your DLC licences, so the game shows its DLC as not owned. This adds the dlc_emu "
               "libraries and a list of the game's DLC to the backport. The list is found for you, from the game's own files, the "
               "PlayStation Store and ProsperoPatches: everything that is DLC is ticked, editions, season passes and currency are "
               "not. Untick anything you don't want. The game's executables stay as they are.");
const QString kDlcManual =
    FW_TR_NOOP("Some games check their DLC in their own code and also need a patch to their eboot.bin (Street Fighter 6 and "
               "Invincible VS did). This tool cannot make that patch: for those games the DLC stays locked until a fix for that "
               "game is made by hand.");
const QString kDlcKeys =
    FW_TR_NOOP("A game can also compare each DLC's entitlement key with its own list. For such a game, put the real keys in a "
               "dlc_emu.ini (entitlement_key= under each DLC) and read it in with \"Read a dlc_emu.ini…\". Settings a dlc_emu.ini "
               "already gives a DLC are kept when the list is written again.");
const QString kDlcAfter =
    FW_TR_NOOP("Test the result on the console. If the DLC still shows as not owned, the game checks its DLC in its own code and "
               "needs a patch to its eboot.bin, which this tool cannot make: that fix has to be made by hand for the game. If the "
               "game hangs, try again with libSceAppContent.sprx left out.");
const QString kNoAppContentTip =
    FW_TR_NOOP("Only for a game that hangs or stops at launch with the DLC libraries. Games that list their DLC through AppContent "
               "then see none. Default off.");
const QString kOmitAppContentTip =
    FW_TR_NOOP("Only for a game that stops at launch with the dump's own DLC library (DAVE THE DIVER, GitHub #17). Default off.");
const QString kProConsoleText =
    FW_TR_NOOP("Turns on the game's own Pro mode on every Pro firmware from 9.00. Leave off for a base PS5.");
const QString kProConsoleTip =
    FW_TR_NOOP("For a game that declares PS5 Pro support, the backport is made as a PS5 Pro build: a Pro-only ZIP ('... PS5 Pro "
               "backport files.zip') with the game's own Pro mode turned on. Install it only on a PS5 Pro with firmware 9.00 or "
               "later. A game that declares no Pro support keeps the normal ZIP, because a PS5 Pro runs it in base mode. Not yet "
               "confirmed on a Pro: each game needs a console test. The same eboot changes worked in Black Flag and UFC 6 backports. "
               "Testers saw no image change from PSSR.");
// The engine's proven title packages (0.3.6-test9 title_recipes).
const QString kProConsoleGta =
    FW_TR_NOOP("A few games are built from a proven package instead: GTA VI (PPSA38500, 01.002.001 and 01.003.001), Phantom Blade "
               "Zero (01.304.642), Pure Pool Pro (01.011.000) and Call of Duty (01.113.000). The result of the game says which "
               "package was used.");

// PS5 Backport GUI 0.3.5-test8 (gui.py EXTRA_*, SMPLUS_WHAT; smplus.py
// BACKPORTS_DIR, BACKPORK_NOTE), in this window's words.
const QString kExtraLabel = FW_TR_NOOP("Extra builds (other SDKs, PS5 Pro)");
const QString kExtraTip =
    FW_TR_NOOP("After each game's backport, also make the builds you choose here from it: an SDK N build for each Target SDK "
               "ticked (it loads on FW N.00 and later; only from a Target SDK 4 run, whose FW 4xx ZIP they are made from) and a "
               "PS5 Pro build for a PS5 Pro on FW 9.00 and later. Each is the same job as the game's menu offers, so one run "
               "gives a ZIP for a low firmware and for the newer ones. An SDK above the game's own SDK is skipped unless \"Allow a "
               "Target SDK above a game's own SDK\" is on. Off again at every start.");
const QString kSmplusWhat =
    FW_TR_NOOP("The same backport files in ShadowMountPlus 1.7's layout: one folder named after the title ID, to copy to %1 on "
               "the console, so the game folder stays unmodified. Not yet tested on a console.");
const QString kBackporkNote =
    FW_TR_NOOP("With ShadowMountPlus 1.7's fakelib integration on, turn the standalone BackPork payload off: ShadowMountPlus says "
               "running both is unsupported because their fakelib mounts conflict.");
const QString kBackportsDir = QStringLiteral("/data/homebrew/backports/");
// Backups & support's engine line once the engine is ready. A testing build
// (the owner's published 0.3.5-test4) says so.
QString engineLine(const QString& revision)
{
    return bp::kEngineIsTestingBuild
        ? FW_TR("PS5 Backport engine %1 by Deckerr97 (testing build)  ·  backend %2").arg(QLatin1String(bp::kEngineVersion), revision)
        : FW_TR("PS5 Backport engine %1 by Deckerr97  ·  backend %2").arg(QLatin1String(bp::kEngineVersion), revision);
}

// The row's state as shown (the %1 of "Needs SDK ≤ %1" filled in).
QString shownStatus(const BackportRow& row)
{
    const QString s = i18n::translate(row.status);
    return row.status == kNeedsSdk ? s.arg(row.statusArg) : s;
}

// The backport ZIP a finished run made for the row (still on disk), or "".
QString backportZipOf(const BackportRow& row)
{
    const QString zip = row.result.value(QStringLiteral("zip")).toObject().value(QStringLiteral("path")).toString();
    return !zip.isEmpty() && QFileInfo(zip).isFile() ? zip : QString();
}

// The Progress card before anything has run: what it will show, not "Idle 0%".
QString progressPlaceholder() { return FW_TR("Each game's progress appears here once a run starts."); }

// `shown`: for the page (translated); otherwise for the activity log (English).
QString modeNote(const QJsonObject& pssr2, bool shown = false)
{
    const auto t = [shown](const QString& s) { return shown ? i18n::translate(s) : s; };
    const QString mode = pssr2.value(QStringLiteral("mode")).toString();
    if (mode == QLatin1String("identity_only"))
        return t(FW_TR_NOOP("no PSSR in this game: the Pro checks in the game's own files and its graphics library are changed"));
    const QString v = pssr2.value(QStringLiteral("mfsr_version")).toString();
    const QString model = pssr2.value(QStringLiteral("selected_model")).toString();
    const QString from = v.isEmpty() ? t(FW_TR_NOOP("not declared")) : v;
    const QString to = model.isEmpty() ? t(FW_TR_NOOP("default model")) : model;
    if (model.isEmpty() || model.startsWith(QLatin1String("r40")))
        return t(FW_TR_NOOP("mfsrVersion %1 -> %2 (the game's original PSSR model; this build cannot switch it to the newer PSSR 2 "
                            "models yet)"))
            .arg(from, to);
    return t(FW_TR_NOOP("mfsrVersion %1 -> %2")).arg(from, to);
}

// Covers drawn so far, by icon path (or title initials) and size. A rescan
// clears it (clearCoverCache), so paint never asks the file system for the
// icon's modification time.
QHash<QString, QPixmap>& coverCache()
{
    static QHash<QString, QPixmap> cache;
    return cache;
}

void clearCoverCache() { coverCache().clear(); }

QPixmap coverFor(const BackportRow& r, int px, qreal dpr)
{
    QHash<QString, QPixmap>& cache = coverCache();
    const QString title = r.game.title.isEmpty() ? QFileInfo(r.game.path).fileName() : r.game.title;
    QString key;
    if (!r.game.icon.isEmpty())
        key = r.game.icon + u'|' + QString::number(px);
    else
        key = QStringLiteral("initials|") + title + u'|' + r.game.titleId + u'|' + QString::number(px);
    auto it = cache.find(key);
    if (it != cache.end())
        return *it;
    const int dpx = int(px * dpr);
    QPixmap out(dpx, dpx);
    out.fill(Qt::transparent);
    {
        QPainter p(&out);
        p.setRenderHint(QPainter::Antialiasing);
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        QPainterPath clip;
        clip.addRoundedRect(QRectF(0, 0, dpx, dpx), std::max(3.0, dpx / 6.0), std::max(3.0, dpx / 6.0));
        p.setClipPath(clip);
        QPixmap src;
        if (!r.game.icon.isEmpty())
            src.load(r.game.icon);
        if (!src.isNull()) {
            p.drawPixmap(QRect(0, 0, dpx, dpx), src.scaled(dpx, dpx, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation));
        } else {
            // The same generated cover as in the Library (the clip above rounds it).
            paintCoverPlaceholder(p, QRectF(0, 0, dpx, dpx), title, r.game.titleId, 0);
        }
    }
    out.setDevicePixelRatio(dpr);
    cache.insert(key, out);
    return out;
}

// ---- delegate ---------------------------------------------------------------------------

constexpr int kStatusPadLeft = 8, kStatusPadRight = 10; // around the Status badge in its cell

class GameDelegate final : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    QSize sizeHint(const QStyleOptionViewItem& o, const QModelIndex& i) const override
    {
        return {QStyledItemDelegate::sizeHint(o, i).width(), 58};
    }

    void paint(QPainter* p, const QStyleOptionViewItem& opt, const QModelIndex& idx) const override
    {
        const auto* row = static_cast<const BackportRow*>(idx.data(BackportGameModel::RowRole).value<void*>());
        if (!row)
            return;
        p->save();
        p->setRenderHint(QPainter::Antialiasing);
        const QRect r = opt.rect;
        // Selection (with its accent bar) and hover are the style's, painted
        // before this; the row only adds its hairline.
        p->fillRect(QRect(r.left(), r.bottom(), r.width(), 1), color::border_1);
        const qreal dpr = p->device() ? p->device()->devicePixelRatioF() : 1.0;
        switch (idx.column()) {
        case BackportGameModel::SelectCol: {
            const QRectF b(r.center().x() - 9.5, r.center().y() - 9.5, 19, 19);
            if (row->checked) {
                p->setPen(Qt::NoPen);
                p->setBrush(accentFillGradient(b)); // white sits on it
                p->drawRoundedRect(b, 5, 5);
                p->drawPixmap(QRectF(b.center().x() - 7, b.center().y() - 7, 14, 14).toRect(),
                              iconPixmap(QStringLiteral("check"), 14, color::on_accent, dpr));
            } else {
                p->setPen(QPen(color::border_control, 1.3));
                p->setBrush(color::field_bg);
                p->drawRoundedRect(b.adjusted(0.5, 0.5, -0.5, -0.5), 5, 5);
            }
            break;
        }
        case BackportGameModel::CoverCol: {
            const int px = 40;
            p->drawPixmap(QRect(r.left() + (r.width() - px) / 2, r.top() + (r.height() - px) / 2, px, px), coverFor(*row, px, dpr));
            break;
        }
        case BackportGameModel::TitleCol: {
            const QRect tr = r.adjusted(4, 9, -8, -9);
            QFont tf = font::bodyStrong();
            p->setFont(tf);
            p->setPen(row->game.title.isEmpty() ? color::fg_4 : color::fg_0);
            const QString title = row->game.title.isEmpty() ? FW_TR("Unknown title") : row->game.title;
            // Read in the title's own direction: a cut Latin title ends in
            // "…" at its end also right to left, not in front of its start.
            const QString shownTitle = QFontMetrics(tf).elidedText(title, Qt::ElideRight, tr.width());
            p->drawText(QRect(tr.left(), tr.top(), tr.width(), 20), naturalText(opt.widget, Qt::AlignLeft | Qt::AlignVCenter, shownTitle), shownTitle);
            p->setFont(font::caption());
            p->setPen(color::fg_4);
            const QString sub = row->game.path;
            p->drawText(QRect(tr.left(), tr.top() + 21, tr.width(), 18), leftToRightText(opt.widget, Qt::AlignLeft | Qt::AlignVCenter),
                        QFontMetrics(font::caption()).elidedText(sub, Qt::ElideMiddle, tr.width()));
            break;
        }
        case BackportGameModel::PpsaCol: {
            const QRect tr = r.adjusted(8, 9, -6, -9);
            const QString id = row->game.titleId;
            p->setFont(id.isEmpty() ? font::caption() : font::mono());
            p->setPen(id.isEmpty() ? color::fg_5 : color::fg_1);
            p->drawText(QRect(tr.left(), tr.top(), tr.width(), 20), Qt::AlignLeft | Qt::AlignVCenter, id.isEmpty() ? FW_TR("Unknown") : id);
            p->setFont(font::caption());
            p->setPen(color::fg_4);
            p->drawText(QRect(tr.left(), tr.top() + 21, tr.width(), 18), Qt::AlignLeft | Qt::AlignVCenter,
                        row->game.version.isEmpty() ? FW_TR("version unknown") : QStringLiteral("v%1").arg(row->game.version));
            break;
        }
        case BackportGameModel::SdkCol:
        case BackportGameModel::FwCol: {
            const QString v = idx.data(Qt::DisplayRole).toString();
            p->setFont(v.isEmpty() ? font::caption() : font::mono());
            p->setPen(v.isEmpty() ? color::fg_5 : color::fg_1);
            p->drawText(r.adjusted(8, 0, -6, 0), Qt::AlignLeft | Qt::AlignVCenter, v.isEmpty() ? FW_TR("Unknown") : v);
            break;
        }
        case BackportGameModel::StatusCol: {
            // The library's badge. The column's width follows the table's
            // (fitStatusColumn), not the states; a state longer than the
            // column is cut here, and the row's tooltip always has it whole.
            const QRect sr = r.adjusted(kStatusPadLeft, 0, -kStatusPadRight, 0);
            const Tone tone = BackportGameModel::statusTone(*row);
            const QString icon = tone == Tone::Neutral ? QString() : defaultBadgeIcon(tone);
            const QString text = BackportGameModel::statusText(*row);
            const int full = badgeWidth(text, !icon.isEmpty());
            const int w = std::min(full, sr.width());
            QString shown = text;
            if (w < full) {
                // Cut the words, keep the percentage.
                const QFontMetrics fm(font::chip());
                const QString status = shownStatus(*row);
                const QString pct = text.mid(status.size());
                QString cut = fm.elidedText(status, Qt::ElideRight, w - (full - fm.horizontalAdvance(text)) - fm.horizontalAdvance(pct));
                // "Patching, signing…", not "Patching, signing …": the "…" joins the last word.
                if (cut.endsWith(u'…')) {
                    cut.chop(1);
                    while (!cut.isEmpty() && (cut.back().isSpace() || cut.back().isPunct()))
                        cut.chop(1);
                    cut += u'…';
                }
                shown = cut + pct;
            }
            paintBadge(*p, QRectF(sr.left(), r.center().y() - size::badge / 2.0, w, size::badge), shown, tone, icon);
            break;
        }
        default:
            break;
        }
        p->restore();
    }
};

} // namespace

// ---- model --------------------------------------------------------------------------------

BackportGameModel::BackportGameModel(QObject* parent) : QAbstractTableModel(parent) {}

QString BackportGameModel::statusText(const BackportRow& row)
{
    // The status is also the row's state (compared in English); it is shown translated.
    const QString status = shownStatus(row);
    return row.tone == QLatin1String("busy") && row.pct > 0 ? QStringLiteral("%1 %2%").arg(status).arg(row.pct) : status;
}

Tone BackportGameModel::statusTone(const BackportRow& row)
{
    if (row.tone == QLatin1String("idle") || row.tone == QLatin1String("good"))
        return Tone::Ok;
    if (row.tone == QLatin1String("warn"))
        return Tone::Warn;
    if (row.tone == QLatin1String("bad"))
        return Tone::Err;
    if (row.tone == QLatin1String("busy"))
        return Tone::Info;
    return Tone::Neutral; // info, muted
}

int BackportGameModel::statusWidth(const BackportRow& row)
{
    const bool icon = statusTone(row) != Tone::Neutral;
    // A running game: as if it were at 100 % already.
    const QString status = shownStatus(row);
    const QString text = row.tone == QLatin1String("busy") ? QStringLiteral("%1 100%").arg(status) : status;
    return kStatusPadLeft + badgeWidth(text, icon) + kStatusPadRight;
}

int BackportGameModel::rowCount(const QModelIndex& parent) const { return parent.isValid() ? 0 : int(m_rows.size()); }
int BackportGameModel::columnCount(const QModelIndex& parent) const { return parent.isValid() ? 0 : ColumnCount; }

QVariant BackportGameModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.row() >= int(m_rows.size()))
        return {};
    const BackportRow& r = m_rows[size_t(index.row())];
    if (role == RowRole)
        return QVariant::fromValue(static_cast<void*>(const_cast<BackportRow*>(&r)));
    if (role == FilterRole)
        return QStringList{r.game.title, r.game.titleId, r.game.path}.join(u'\n');
    if (role == SortRole) {
        switch (index.column()) {
        case TitleCol: return (r.game.title.isEmpty() ? r.game.path : r.game.title).toLower();
        case PpsaCol: return r.game.titleId;
        case SdkCol: return r.game.sdk.isEmpty() ? QStringLiteral("~") : r.game.sdk;
        case FwCol: return r.game.fw.isEmpty() ? QStringLiteral("~") : r.game.fw;
        case StatusCol: return r.status;
        default: return index.row();
        }
    }
    if (role == Qt::DisplayRole) {
        switch (index.column()) {
        case TitleCol: return r.game.title;
        case PpsaCol: return r.game.titleId;
        case SdkCol: return r.game.sdk;
        case FwCol: return r.game.fw;
        case StatusCol: return shownStatus(r);
        default: return {};
        }
    }
    if (role == Qt::CheckStateRole && index.column() == SelectCol)
        return r.checked ? Qt::Checked : Qt::Unchecked;
    if (role == Qt::ToolTipRole) {
        QStringList t;
        t << (r.game.title.isEmpty() ? FW_TR("Unknown title") : r.game.title);
        t << FW_TR("Source folder: %1").arg(r.game.path);
        t << FW_TR("PPSA: %1   Version: %2").arg(r.game.titleId.isEmpty() ? FW_TR("Unknown") : r.game.titleId,
                                                         r.game.version.isEmpty() ? FW_TR("Unknown") : r.game.version);
        t << FW_TR("Source SDK: %1   Required FW: %2").arg(r.game.sdk.isEmpty() ? FW_TR("Unknown") : r.game.sdk,
                                                                   r.game.fw.isEmpty() ? FW_TR("Unknown") : r.game.fw);
        for (const QString& n : r.game.notes)
            t << FW_TR("Note: %1").arg(n);
        if (!r.game.error.isEmpty())
            t << FW_TR("Metadata: %1").arg(r.game.error);
        // Always: the Status column may cut a long state.
        t << (r.detail.isEmpty() ? FW_TR("Status: %1").arg(statusText(r))
                                 : FW_TR("Status: %1 — %2").arg(statusText(r), r.detail));
        t << FW_TR("Double-click for details, right-click for actions.");
        // Titles and notes come from the dump: shown as text, never as markup.
        return QStringLiteral("<p style='white-space:pre-wrap'>%1</p>").arg(t.join(u'\n').toHtmlEscaped());
    }
    return {};
}

QVariant BackportGameModel::headerData(int section, Qt::Orientation o, int role) const
{
    if (o != Qt::Horizontal || role != Qt::DisplayRole)
        return {};
    switch (section) {
    case SelectCol: return QString();
    case CoverCol: return QString();
    case TitleCol: return FW_TR("Game title");
    case PpsaCol: return QStringLiteral("PPSA");
    case SdkCol: return QStringLiteral("SDK");
    case FwCol: return FW_TR("Required FW");
    case StatusCol: return FW_TR("Status");
    default: return {};
    }
}

Qt::ItemFlags BackportGameModel::flags(const QModelIndex& index) const
{
    if (!index.isValid())
        return Qt::NoItemFlags;
    return Qt::ItemIsEnabled | Qt::ItemIsSelectable;
}

int BackportGameModel::indexOfKey(const QString& key) const
{
    for (size_t i = 0; i < m_rows.size(); ++i)
        if (m_rows[i].game.key == key)
            return int(i);
    return -1;
}

BackportRow* BackportGameModel::rowByKey(const QString& key)
{
    const int i = indexOfKey(key);
    return i < 0 ? nullptr : &m_rows[size_t(i)];
}

void BackportGameModel::clear()
{
    beginResetModel();
    m_rows.clear();
    endResetModel();
    emit checkedChanged();
}

void BackportGameModel::append(BackportRow row)
{
    beginInsertRows({}, int(m_rows.size()), int(m_rows.size()));
    m_rows.push_back(std::move(row));
    endInsertRows();
    emit checkedChanged();
}

void BackportGameModel::removeKey(const QString& key)
{
    const int i = indexOfKey(key);
    if (i < 0)
        return;
    beginRemoveRows({}, i, i);
    m_rows.erase(m_rows.begin() + i);
    endRemoveRows();
    emit checkedChanged();
}

void BackportGameModel::rowChanged(const QString& key)
{
    const int i = indexOfKey(key);
    if (i >= 0)
        emit dataChanged(index(i, 0), index(i, ColumnCount - 1));
}

void BackportGameModel::allChanged()
{
    if (!m_rows.empty())
        emit dataChanged(index(0, 0), index(int(m_rows.size()) - 1, ColumnCount - 1));
    emit checkedChanged();
}

void BackportFilterModel::setSearch(const QString& text)
{
    beginFilterChange();
    m_search = text.trimmed();
    endFilterChange(QSortFilterProxyModel::Direction::Rows);
}

bool BackportFilterModel::filterAcceptsRow(int row, const QModelIndex& parent) const
{
    if (m_search.isEmpty())
        return true;
    const QString hay = sourceModel()->index(row, 0, parent).data(BackportGameModel::FilterRole).toString();
    return hay.contains(m_search, Qt::CaseInsensitive);
}

bool BackportFilterModel::lessThan(const QModelIndex& a, const QModelIndex& b) const
{
    const QVariant va = a.data(BackportGameModel::SortRole), vb = b.data(BackportGameModel::SortRole);
    if (va.typeId() == QMetaType::Int)
        return va.toInt() < vb.toInt();
    return va.toString() < vb.toString(); // string sorts, as the original
}

// ---- page ----------------------------------------------------------------------------------

BackportPage::BackportPage(AppContext& ctx, JobQueueModel&, LogModel&, LibraryStore& library, QWidget* parent)
    : Page(ctx, QStringLiteral("backport"), FW_TR("Backport"),
           FW_TR("Make games run on older PS5 firmware. The originals are always backed up first."),
           parent),
      m_library(library)
{
    bp::SettingsFile settingsState = bp::SettingsFile::Missing;
    QString settingsError;
    if (mayReadSharedFiles())
        m_settings = bp::loadSettings(&settingsState, &settingsError);
    // A damaged file is set aside by the next save, which writes a new one.
    m_settingsMissing = settingsState == bp::SettingsFile::Missing || settingsState == bp::SettingsFile::Damaged;
    // A queue job (One Shot) takes and gives back the engine: the selftest
    // that waited for it starts, and the badge says who has the engine.
    connect(bp::EngineLockNotifier::instance(), &bp::EngineLockNotifier::changed, this, [this] {
        const QString owner = bp::engineLockOwner();
        if (m_engineWaiting && owner.isEmpty())
            prepareEngine();
        if (!isIdle() || m_engine == Engine::Preparing || m_engineWaiting)
            return;
        if (!owner.isEmpty() && owner != kLockOwner && owner != kSelftestLockOwner)
            setState(FW_TR("Engine in use by the queue"), Tone::Info);
        else
            showEngineState();
    });
    m_model = new BackportGameModel(this);
    m_proxy = new BackportFilterModel(this);
    m_proxy->setSourceModel(m_model);
    m_proxy->setDynamicSortFilter(false);

    m_switchBtn = button(FW_TR("Switch AMPR / PlayGo…"), ButtonVariant::Secondary, QStringLiteral("replace"), this);
    m_switchBtn->setToolTip(tip(kFakelibTip));
    m_start = button(FW_TR("Start Backport"), ButtonVariant::Primary, QStringLiteral("play"), this);
    // Add DLC (PS5 Backport GUI 0.3.5-test5): beside the library switch, as in
    // that program's tool row; not shown for an engine without the job.
    m_dlcBtn = button(FW_TR("Add DLC…"), ButtonVariant::Secondary, QStringLiteral("package_plus"), this);
    m_dlcBtn->setToolTip(tip(kDlcTip));
    m_dlcBtn->setVisible(engineHasDlc());
    m_toolsBtn = button(FW_TR("More tools"), ButtonVariant::Secondary, QStringLiteral("wrench"), this);
    m_toolsBtn->setToolTip(tip(kToolsTip));
    if (engineHasDlc())
        header()->addAction(m_dlcBtn);
    header()->addAction(m_switchBtn);
    header()->addAction(m_toolsBtn);
    header()->addAction(m_start);
    connect(m_start, &QPushButton::clicked, this, &BackportPage::startOrCancel);
    connect(m_switchBtn, &QPushButton::clicked, this, [this] { switchFakelib(checkedKeys()); });
    connect(m_dlcBtn, &QPushButton::clicked, this, [this] { addDlc(checkedKeys()); });
    connect(m_toolsBtn, &QPushButton::clicked, this, &BackportPage::showToolsMenu);

    m_engineBar = new InfoBar(Tone::Warn, this);
    m_engineBar->hide();
    content()->addWidget(m_engineBar);
    m_settingsBar = new InfoBar(Tone::Warn, this);
    m_settingsBar->hide();
    content()->addWidget(m_settingsBar);
    if (settingsState == bp::SettingsFile::Unreadable || settingsState == bp::SettingsFile::Damaged)
        showSettingsProblem(FW_TR("The PS5 Backport settings file cannot be read"), bp::settingsProblem(settingsState, settingsError),
                            settingsState == bp::SettingsFile::Damaged);

    auto* columns = new QWidget(this);
    auto* layout = new TwoColumnLayout(columns, size::dock, 4000); // the aside every page has
    auto* left = new QWidget(columns);
    auto* ll = vbox(left, space::lg);
    auto* right = new QWidget(columns);
    auto* rl = vbox(right, space::lg);
    layout->setLeft(left);
    layout->setRight(right);
    content()->addWidget(columns);

    buildLibraryCard();
    ll->addWidget(m_libraryCard, 1);
    buildProgressCard();
    ll->addWidget(m_progressCard);
    ll->addWidget(m_activityCard);
    buildSideColumn(rl);
    rl->addStretch(1);

    connect(m_model, &BackportGameModel::checkedChanged, this, [this] {
        updateStats();
        updateLibraryState();
    });
    updateModeLine();
    updateButtons();
    updateLibraryState();
    updateStats();

    // An apply interrupted by a crash or power loss: say so even before the
    // page is opened (the restore itself is offered on the page).
    if (!qEnvironmentVariableIsSet("FW_OFFLINE")) {
        QTimer::singleShot(1500, this, [this] {
            const auto rows = bp::interruptedApplies();
            if (!rows.empty())
                emit toastRequested(Tone::Warn, FW_TR("A backport apply was interrupted"),
                                    FW_TR("Open Backport to restore the original files from the verified backup."));
        });
    }
}

BackportPage::~BackportPage()
{
    if (m_scanCancel)
        m_scanCancel->store(true);
    bp::unlockEngine(kLockOwner);
    bp::unlockEngine(kSelftestLockOwner);
}

void BackportPage::buildLibraryCard()
{
    m_libraryCard = new Card(this);
    auto* tools = new QWidget(m_libraryCard);
    auto* th = hbox(tools, space::sm);
    m_search = new QLineEdit(tools);
    m_search->setPlaceholderText(FW_TR("Search title or PPSA"));
    m_search->setAccessibleName(FW_TR("Search games"));
    m_search->setClearButtonEnabled(true);
    m_search->setMinimumWidth(200);
    m_search->setMaximumWidth(320);
    m_search->addAction(icon(QStringLiteral("search"), color::fg_4), QLineEdit::LeadingPosition);
    m_rootsBtn = button(FW_TR("Locations (0)"), ButtonVariant::Secondary, QStringLiteral("folders"), tools);
    m_rootsBtn->setToolTip(FW_TR("Show, add or remove the folders that are scanned"));
    th->addWidget(m_rootsBtn);
    m_rescanBtn = new IconButton(QStringLiteral("refresh"), FW_TR("Rescan"), IconButton::Size::Regular, tools);
    th->addWidget(m_rescanBtn);
    m_addBtn = button(FW_TR("Add folder…"), ButtonVariant::Secondary, QStringLiteral("folder_plus"), tools);
    m_addBtn->setToolTip(FW_TR("Add a folder to scan (a game folder, or a folder that contains games). "
                                        "Subfolders are scanned. You can also drag one or more folders onto this window."));
    th->addWidget(m_addBtn);
    auto* titleRow = m_libraryCard->setTitle(FW_TR("Game library"), tools);
    m_countBadge = new Badge(FW_TR("No games yet"), Tone::Neutral, m_libraryCard);
    m_countBadge->setIconName(QString());
    titleRow->insertWidget(1, m_countBadge);

    auto* sub = new QWidget(m_libraryCard);
    auto* sh = hbox(sub, space::md);
    m_search->setParent(sub);
    sh->addWidget(m_search, 1);
    // The three list actions are one group next to the search; the time of
    // the last scan is meta text at the far end.
    auto* links = new QWidget(sub);
    auto* lh = hbox(links, space::md);
    auto* all = new Link(FW_TR("Select all"), links);
    auto* none = new Link(FW_TR("Select none"), links);
    auto* clear = new Link(FW_TR("Clear list"), links);
    clear->setToolTip(FW_TR("Remove every game and scan location from the list. Nothing is deleted from disk."));
    lh->addWidget(all);
    lh->addWidget(none);
    lh->addWidget(clear);
    sh->addWidget(links);
    sh->addStretch(1);
    m_scanLabel = new ElideLabel({}, Qt::ElideRight, sub);
    m_scanLabel->setFont(font::caption());
    setTextColor(m_scanLabel, color::fg_4);
    m_scanLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    sh->addWidget(m_scanLabel);
    m_libraryCard->body()->addWidget(sub);

    m_table = new QTableView(m_libraryCard);
    m_table->setModel(m_proxy);
    m_table->setItemDelegate(new GameDelegate(m_table));
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_table->setShowGrid(false);
    m_table->setMouseTracking(true);
    m_table->setWordWrap(false);
    m_table->verticalHeader()->hide();
    m_table->verticalHeader()->setDefaultSectionSize(58);
    m_table->setContextMenuPolicy(Qt::CustomContextMenu);
    m_table->setSortingEnabled(false);
    m_table->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_table->setMinimumHeight(380);
    m_table->setAccessibleName(FW_TR("Games"));
    // Fixed widths, and a title and status that share the rest by the table's
    // width alone (fitStatusColumn): a state that grows during a run never
    // moves the PPSA, SDK and FW columns.
    auto* hh = m_table->horizontalHeader();
    hh->setSectionResizeMode(QHeaderView::Fixed);
    hh->setSectionResizeMode(BackportGameModel::StatusCol, QHeaderView::Stretch);
    hh->resizeSection(BackportGameModel::SelectCol, 36);
    hh->resizeSection(BackportGameModel::CoverCol, 48);
    hh->resizeSection(BackportGameModel::PpsaCol, 104); // "version unknown" under the ID
    hh->resizeSection(BackportGameModel::SdkCol, 56);
    hh->resizeSection(BackportGameModel::FwCol, 96);    // "Required FW", "Benötigte FW"
    hh->resizeSection(BackportGameModel::TitleCol, BackportGameModel::kTitleColMin);
    m_table->viewport()->installEventFilter(this);
    hh->setSectionsClickable(true);
    hh->setHighlightSections(false);
    hh->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    m_libraryCard->body()->addWidget(m_table, 1);

    m_emptyDrop = new DropZone(QStringLiteral("folder_plus"), FW_TR("Add the folders that contain your extracted games"),
                               FW_TR("Click to browse, or drag folders here. A game folder is one with eboot.bin at its root."),
                               m_libraryCard);
    m_libraryCard->body()->addWidget(m_emptyDrop);
    m_emptyText = label({}, TextStyle::Body, color::fg_3, m_libraryCard);
    m_emptyText->setAlignment(Qt::AlignCenter);
    m_emptyText->setWordWrap(true);
    m_emptyText->setMinimumHeight(120);
    m_libraryCard->body()->addWidget(m_emptyText);

    connect(m_search, &QLineEdit::textChanged, this, [this](const QString& t) {
        m_proxy->setSearch(t);
        updateLibraryState();
    });
    connect(m_addBtn, &QPushButton::clicked, this, [this] {
        const QString d = QFileDialog::getExistingDirectory(this, FW_TR("Add a folder to scan"));
        if (!d.isEmpty())
            addRoots({d});
    });
    connect(m_emptyDrop, &DropZone::clicked, m_addBtn, &QPushButton::click);
    connect(m_rescanBtn, &QToolButton::clicked, this, &BackportPage::rescan);
    connect(m_rootsBtn, &QPushButton::clicked, this, &BackportPage::editScanLocations);
    connect(clear, &Link::activated, this, &BackportPage::clearList);
    auto setVisible = [this](bool on) {
        if (!isIdle())
            return;
        for (int i = 0; i < m_proxy->rowCount(); ++i)
            m_model->rows()[size_t(m_proxy->mapToSource(m_proxy->index(i, 0)).row())].checked = on;
        m_model->allChanged();
    };
    connect(all, &Link::activated, this, [setVisible] { setVisible(true); });
    connect(none, &Link::activated, this, [setVisible] { setVisible(false); });
    connect(hh, &QHeaderView::sectionClicked, this, [this, setVisible](int section) {
        if (section == BackportGameModel::SelectCol) {
            bool allOn = m_proxy->rowCount() > 0;
            for (int i = 0; i < m_proxy->rowCount(); ++i)
                allOn = allOn && m_model->rows()[size_t(m_proxy->mapToSource(m_proxy->index(i, 0)).row())].checked;
            setVisible(!allOn);
            return;
        }
        if (section == BackportGameModel::CoverCol)
            return;
        const bool same = m_proxy->sortColumn() == section;
        const Qt::SortOrder order = same && m_proxy->sortOrder() == Qt::AscendingOrder ? Qt::DescendingOrder : Qt::AscendingOrder;
        m_proxy->sort(section, order);
        m_table->horizontalHeader()->setSortIndicatorShown(true);
        m_table->horizontalHeader()->setSortIndicator(section, order);
    });
    connect(m_table, &QTableView::clicked, this, [this](const QModelIndex& i) {
        if (i.column() == BackportGameModel::SelectCol && isIdle()) {
            auto& r = m_model->rows()[size_t(m_proxy->mapToSource(i).row())];
            r.checked = !r.checked;
            m_model->rowChanged(r.game.key);
            emit m_model->checkedChanged();
        }
    });
    connect(m_table, &QTableView::doubleClicked, this, [this](const QModelIndex& i) {
        showDetails(m_model->rows()[size_t(m_proxy->mapToSource(i).row())].game.key);
    });
    connect(m_table, &QWidget::customContextMenuRequested, this, [this](const QPoint& p) {
        const QModelIndex i = m_table->indexAt(p);
        if (!i.isValid())
            return;
        if (!m_table->selectionModel()->isRowSelected(i.row(), {}))
            m_table->selectRow(i.row());
        showRowMenu(m_table->viewport()->mapToGlobal(p));
    });
    auto* space = new QShortcut(QKeySequence(Qt::Key_Space), m_table, nullptr, nullptr, Qt::WidgetShortcut);
    connect(space, &QShortcut::activated, this, [this] {
        if (!isIdle())
            return;
        for (const QString& k : selectedKeys())
            if (auto* r = m_model->rowByKey(k)) {
                r->checked = !r->checked;
                m_model->rowChanged(k);
            }
        emit m_model->checkedChanged();
    });
}

void BackportPage::buildProgressCard()
{
    // Progress
    auto* card = new Card(this);
    auto* chipsWrap = new QWidget(card);
    auto* ch = hbox(chipsWrap, 6);
    for (const QString& name : {FW_TR_NOOP("Games"), FW_TR_NOOP("Selected"), FW_TR_NOOP("Ready"), FW_TR_NOOP("Running"),
                                FW_TR_NOOP("Done"), FW_TR_NOOP("Failed / partial")}) {
        // The library's neutral badge: one chip look in the app.
        auto* chip = new Badge(i18n::translate(name), Tone::Neutral, chipsWrap);
        chip->setIconName(QString());
        chip->setProperty("chipName", name);
        m_chips.insert(name, chip);
        ch->addWidget(chip);
    }
    card->setTitle(FW_TR("Progress"), chipsWrap);
    auto* row = new QWidget(card);
    auto* rh = hbox(row, space::md);
    m_bar = new ProgressBar(row);
    m_percent = monoLabel({}, row, color::fg_0); // a share once something runs
    m_percent->setMinimumWidth(QFontMetrics(font::mono()).horizontalAdvance(QStringLiteral("100%")) + 4);
    m_percent->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    rh->addWidget(m_bar, 1);
    rh->addWidget(m_percent);
    card->body()->addWidget(row);
    auto* labels = new QWidget(card);
    auto* lh = hbox(labels, space::md);
    // Game titles and the engine's stage names: plain text, whatever they
    // hold, cut with "…" (the whole text in the tooltip) when the card is narrow.
    m_current = new ElideLabel(progressPlaceholder(), Qt::ElideRight, labels);
    m_current->setFont(font::body());
    setTextColor(m_current, color::fg_1);
    m_stage = new ElideLabel({}, Qt::ElideRight, labels);
    m_stage->setFont(font::caption());
    setTextColor(m_stage, color::accent_hi);
    m_stage->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    lh->addWidget(m_current, 3);
    lh->addWidget(m_stage, 2);
    card->body()->addWidget(labels);

    // Activity
    auto* act = new Card(this);
    // In a narrow window the four texts do not fit beside the title: the
    // buttons then show their icons (never a text cut in half).
    auto* actTools = new ShrinkingButtonRow(act);
    m_openOutput = button(FW_TR("Open output folder"), ButtonVariant::Subtle, QStringLiteral("folder_open"), actTools);
    m_retry = button(FW_TR("Retry failed"), ButtonVariant::Subtle, QStringLiteral("repeat"), actTools);
    m_retry->setToolTip(FW_TR("Select only the games that failed or were cancelled and run again"));
    auto* clear = button(FW_TR("Clear"), ButtonVariant::Subtle, QStringLiteral("trash"), actTools);
    clear->setToolTip(FW_TR("Clear this view (the log file keeps everything)"));
    setButtonSmall(m_openOutput, true);
    setButtonSmall(m_retry, true);
    setButtonSmall(clear, true);
    actTools->addButton(m_openOutput);
    actTools->addButton(m_retry);
    actTools->addButton(clear);
    act->setTitle(FW_TR("Activity"), actTools);
    m_modeLine = label({}, TextStyle::Caption, color::fg_4, act);
    m_modeLine->setWordWrap(true); // with every option on it is long
    keepWrappedHeight(m_modeLine);
    act->body()->addWidget(m_modeLine);
    m_logBox = new QTextEdit(act);
    keepLeftToRight(m_logBox); // log, code or hex: left to right in any language
    m_logBox->setAccessibleName(FW_TR("Activity"));
    m_logBox->setReadOnly(true);
    m_logBox->setMinimumHeight(190);
    m_logBox->setFont(font::monoSmall());
    m_logBox->document()->setMaximumBlockCount(3000);
    m_logBox->setLineWrapMode(QTextEdit::WidgetWidth);
    m_logBox->setStyleSheet(QStringLiteral("QTextEdit{background:%1;border:1px solid %2;border-radius:10px;padding:6px 8px;}")
                                .arg(hex(color::field_bg), hex(color::border_2)));
    // An empty well says what will come into it (also after Clear).
    m_logBox->setPlaceholderText(FW_TR("Each run's steps and results appear here."));
    act->body()->addWidget(m_logBox);
    m_openOutput->setEnabled(false);
    m_retry->setEnabled(false);
    connect(clear, &QPushButton::clicked, m_logBox, &QTextEdit::clear);
    connect(m_retry, &QPushButton::clicked, this, &BackportPage::retryFailed);
    connect(m_openOutput, &QPushButton::clicked, this, [this] { openPath(m_lastOutputRoot); });
    m_progressCard = card;
    m_activityCard = act;
}

void BackportPage::buildSideColumn(QVBoxLayout* into)
{
    // ---- Save to
    auto* save = new Card(this);
    save->setTitle(FW_TR("Save to"));
    m_outField = new PathField(PathField::Mode::Directory, save);
    m_outField->setDialogTitle(FW_TR("Choose the folder for Backport ZIPs"));
    m_outField->setPlaceholder(FW_TR("Choose a folder…"));
    m_outField->edit()->setToolTip(FW_TR("Where each game's backport ZIP is saved. Click Browse… to choose the folder."));
    m_outField->edit()->setAccessibleName(FW_TR("Folder for backport ZIPs"));
    m_suppressSave = true;
    m_outField->setPath(m_settings.outputDir);
    m_outField->edit()->setCursorPosition(m_settings.outputDir.size());
    auto* outLabel = label(FW_TR("Backport ZIPs"), TextStyle::Body, color::fg_1, save);
    outLabel->setToolTip(FW_TR("Each game's 'FW 4xx <PPSA> <Title> (<version>) backport files.zip' is saved directly in this "
                                        "folder. Each run's loose files and reports are kept in its _backport_details subfolder."));
    m_bakField = new PathField(PathField::Mode::Directory, save);
    m_bakField->setDialogTitle(FW_TR("Choose the folder for Originals backup ZIPs"));
    m_bakField->setPlaceholder(FW_TR("Choose a folder…"));
    m_bakField->edit()->setToolTip(FW_TR("Where the untouched originals of the replaced files are saved. Click Browse… to choose the folder."));
    m_bakField->edit()->setAccessibleName(FW_TR("Folder for originals backup ZIPs"));
    m_bakField->setPath(m_settings.backupDir);
    m_bakField->edit()->setCursorPosition(m_settings.backupDir.size());
    m_suppressSave = false;
    auto* bakLabel = label(FW_TR("Originals backup ZIPs"), TextStyle::Body, color::fg_1, save);
    bakLabel->setToolTip(FW_TR("Each game's '<PPSA> <Title> (<version>) original files.zip' (untouched copies of only the "
                                        "game files the backport replaces) is saved directly in this folder. Never full games."));
    save->body()->addWidget(outLabel);
    save->body()->addWidget(m_outField);
    save->body()->addSpacing(2);
    save->body()->addWidget(bakLabel);
    save->body()->addWidget(m_bakField);
    connect(m_outField, &PathField::pathChanged, this, [this](const QString&) { saveDestinations(); });
    connect(m_bakField, &PathField::pathChanged, this, [this](const QString&) { saveDestinations(); });
    into->addWidget(save);

    // ---- Options (never persisted: every start is SDK 4, everything off)
    auto* opts = new Card(this);
    opts->setObjectName(QStringLiteral("backport-options"));
    opts->setTitle(FW_TR("Options"));
    auto* sdkLabel = label(FW_TR("Target SDK"), TextStyle::Body, color::fg_1, opts);
    sdkLabel->setToolTip(tip(kSdkTip));
    m_sdk = new QComboBox(opts);
    m_sdk->addItem(FW_TR("SDK 4  \u00b7  loads on FW 4.00+  (default)"), 4);
    for (int n = 5; n <= 13; ++n)
        m_sdk->addItem(FW_TR("SDK %1  \u00b7  loads on FW %1.00+").arg(n), n);
    m_sdk->setToolTip(tip(kSdkTip));
    m_sdk->setAccessibleName(FW_TR("Target SDK"));
    // Extra builds (0.3.5-test8): a small button beside the Target SDK.
    auto* sdkRow = new QWidget(opts);
    auto* sdkRowLayout = hbox(sdkRow, space::sm);
    sdkRowLayout->addWidget(m_sdk, 1);
    m_extraBtn = new IconButton(QStringLiteral("plus"), i18n::translate(kExtraLabel), IconButton::Size::Regular, sdkRow);
    m_extraBtn->setCheckable(true); // shown checked while extra builds are chosen
    m_extraBtn->setToolTip(QStringLiteral("<p><b>%1</b></p>").arg(i18n::translate(kExtraLabel).toHtmlEscaped()) + tip(kExtraTip));
    m_extraBtn->setVisible(engineHasTest8Tools());
    sdkRowLayout->addWidget(m_extraBtn);
    connect(m_extraBtn, &QToolButton::clicked, this, &BackportPage::chooseExtraBuilds);
    m_sdkCaption = caption({}, opts);
    m_sdkCaption->setWordWrap(true);
    keepWrappedHeight(m_sdkCaption);
    m_sdkCaption->setToolTip(tip(kSdkTip));
    auto* sdkHead = new QWidget(opts);
    auto* sdkHeadLayout = hbox(sdkHead, space::sm);
    sdkHeadLayout->addWidget(sdkLabel, 1);
    auto* sdkHelp = new Link(FW_TR("Which one?"), sdkHead);
    sdkHeadLayout->addWidget(sdkHelp);
    connect(sdkHelp, &Link::activated, this, [this] {
        Sheet::message(window(), FW_TR("Which Target SDK?"), i18n::translate(kSdkHelp), Sheet::Icon::Info, FW_TR("OK"), Qt::PlainText);
    }, Qt::QueuedConnection);
    opts->body()->addWidget(sdkHead);
    opts->body()->addWidget(sdkRow);
    opts->body()->addWidget(m_sdkCaption);
    opts->body()->addWidget(hairline(opts));
    auto addSwitch = [opts](const QString& text, const QString& desc, const QString& tooltip, Switch*& sw) -> QWidget* {
        auto* row = new QWidget(opts);
        auto* h = hbox(row, space::md);
        auto* col = new QVBoxLayout;
        col->setSpacing(1);
        auto* t = label(text, TextStyle::Body, color::fg_1, row);
        auto* d = label(desc, TextStyle::Caption, color::fg_3, row);
        keepWrappedHeight(d); // a long translation wraps to more lines
        t->setToolTip(tip(tooltip));
        d->setToolTip(tip(tooltip));
        col->addWidget(t);
        col->addWidget(d);
        h->addLayout(col, 1);
        sw = new Switch(row);
        sw->setAccessibleName(text);
        sw->setToolTip(tip(tooltip));
        h->addWidget(sw, 0, Qt::AlignVCenter);
        opts->body()->addWidget(row);
        return row;
    };
    addSwitch(FW_TR("Apply to game folders"), FW_TR("Copy the files into the game folders, after a backup."), kApplyTip, m_apply);
    if (engineHasDlc()) {
        // 0.3.5's name for the same job option (pssr2): "PS5 Pro console". In
        // 0.3.5-test5 it also picks GTA VI's proven PS5 Pro package.
        addSwitch(FW_TR("PS5 Pro console (Pro FW 9.00+)"), i18n::translate(kProConsoleText), kProConsoleTip, m_proBuild);
        m_proBuild->setToolTip(QStringLiteral("<p style='white-space:normal'>%1</p><p style='white-space:normal'>%2</p>")
                                   .arg(i18n::translate(kProConsoleTip).toHtmlEscaped(), i18n::translate(kProConsoleGta).toHtmlEscaped()));
    } else {
        addSwitch(FW_TR("PS5 Pro build (Pro FW 9.00+)"),
                  FW_TR("Pro-only ZIP: the game's own Pro checks, and its PSSR, answer Pro on every Pro firmware."), kPssr2Tip, m_proBuild);
    }
    // Off at every start and never saved, as in PS5 Backport GUI 0.3.5; an
    // engine without the option (0.3.4) does not show it.
    m_offlineRow = addSwitch(FW_TR("Offline mode (skip PSN sign-in)"),
                             FW_TR("For games that stop at a PSN sign-in or online screen. Online play is off."), kOfflineTip,
                             m_offline);
    m_offlineRow->setVisible(engineHasOfflineMode());
    connect(m_sdk, &QComboBox::currentIndexChanged, this, [this](int) {
        updateModeLine();
        updateSdkLine();
        markSdkLimits();
    });
    for (Switch* s : {m_apply, m_proBuild, m_offline})
        connect(s, &QAbstractButton::toggled, this, [this](bool) { updateModeLine(); });
    into->addWidget(opts);

    // ---- Black screen tip: the fix in one sentence; why, and what to keep, in the details.
    auto* notice = new InfoBar(Tone::Warn, this);
    notice->setObjectName(QStringLiteral("black-screen-tip"));
    notice->setTitle(FW_TR("Black screen on FW 5.00+?"));
    notice->setMessage(FW_TR("Set Target SDK to 5 or higher and backport the unmodified game again."));
    notice->setToolTip(tip(kBlackScreenNotice));
    connect(notice->addLink(FW_TR("Show details")), &Link::activated, this, [this] {
        Sheet::message(window(), FW_TR("Black screen on FW 5.00+?"),
                       i18n::translate(kBlackScreenNotice) + QStringLiteral("\n\n") + i18n::translate(kSdkTip), Sheet::Icon::Info,
                       FW_TR("OK"), Qt::PlainText);
    }, Qt::QueuedConnection);
    into->addWidget(notice);

    buildSettingsCard(into);

    // ---- Backups & support
    auto* sup = new Card(this);
    m_engineBadge = new Badge(FW_TR("Not checked"), Tone::Neutral, sup);
    m_engineBadge->setIconName(QString());
    sup->setTitle(FW_TR("Backups & support"), m_engineBadge);
    m_engineLine = label({}, TextStyle::Caption, color::fg_4, sup);
    m_engineLine->setTextFormat(Qt::PlainText);
    m_engineLine->setWordWrap(true);
    sup->body()->addWidget(m_engineLine);
    auto* restore = button(FW_TR("Restore originals from a backup\u2026"), ButtonVariant::Secondary, QStringLiteral("undo"), sup);
    restore->setToolTip(FW_TR("Puts back the original files of a game folder this program applied a backport to, and removes "
                                       "the files it added (only if they are unchanged)."));
    sup->body()->addWidget(restore);
    auto* grid = new QWidget(sup);
    auto* gh = hbox(grid, space::sm);
    auto* exportBtn = button(FW_TR("Export logs"), ButtonVariant::Secondary, QStringLiteral("archive"), grid);
    exportBtn->setToolTip(FW_TR("Save this program's logs (each run's activity log, engine plan, build log and errors) as one "
                                         "ZIP on your Desktop to send with a bug report. No game files are included."));
    auto* report = button(FW_TR("Report a problem"), ButtonVariant::Secondary, QStringLiteral("bug"), grid);
    report->setToolTip(FW_TR("Open a new issue on the PS5 Backport GUI GitHub page (you can save a logs ZIP to attach first)."));
    gh->addWidget(exportBtn, 1);
    gh->addWidget(report, 1);
    sup->body()->addWidget(grid);
    auto* more = new Disclosure(FW_TR("More"), FW_TR("Scan depth, logs folder"), sup);
    auto* depthRow = new QWidget(more);
    auto* dh = hbox(depthRow, space::md);
    auto* dl = label(FW_TR("Subfolder depth"), TextStyle::Body, color::fg_1, depthRow);
    dl->setToolTip(FW_TR("How many folder levels below each scan location are searched (1-12)."));
    dh->addWidget(dl, 1);
    m_depth = new QSpinBox(depthRow);
    m_depth->setRange(1, 12);
    m_depth->setValue(m_settings.scanDepth);
    m_depth->setFixedWidth(72);
    m_depth->setAccessibleName(FW_TR("Subfolder depth"));
    m_depth->setToolTip(dl->toolTip());
    dh->addWidget(m_depth);
    more->body()->addWidget(depthRow);
    auto* logs = button(FW_TR("Open logs folder"), ButtonVariant::Subtle, QStringLiteral("folder_open"), more);
    more->body()->addWidget(logs, 0, Qt::AlignLeft);
    sup->body()->addWidget(more);
    into->addWidget(sup);

    connect(restore, &QPushButton::clicked, this, &BackportPage::pickRestore);
    connect(exportBtn, &QPushButton::clicked, this, [this] { exportLogs(QStringLiteral("export logs"), true, true); });
    connect(report, &QPushButton::clicked, this, &BackportPage::reportProblem);
    connect(logs, &QPushButton::clicked, this, [this] {
        QDir().mkpath(bp::folders().logDir);
        openPath(bp::folders().logDir);
    });
    connect(m_depth, &QSpinBox::valueChanged, this, [this](int v) {
        if (v == m_settings.scanDepth)
            return;
        reloadSettings(bp::ScanDepthKey);
        m_settings.scanDepth = v;
        persistSettings(bp::ScanDepthKey);
    });
}

// ---- helpers ---------------------------------------------------------------------------------

// Screenshot runs and automated tests never touch the user's PS5 Backport
// files (settings.json, the activity log) and never start a scan or the
// engine on their own.
bool BackportPage::testMode()
{
    return qApp->property("fwScreenshotMode").toBool() || qEnvironmentVariableIsSet("FW_OFFLINE");
}

bool BackportPage::persistAllowed() const { return !m_demo && !testMode(); }

// An automated test that did not give the PS5 Backport files a folder of its
// own does not even read the user's.
bool BackportPage::mayReadSharedFiles()
{
    return !qEnvironmentVariableIsSet("FW_OFFLINE") || qEnvironmentVariableIsSet("D97BETA_CONFIG_DIR");
}

// settings.json is shared with the standalone PS5 Backport GUI. Before a
// change is applied, what that program wrote since is taken over (except the
// keys in `changing`, which the user is editing right now), so a save never
// rolls its values back. True when the scan locations changed.
bool BackportPage::reloadSettings(int changing)
{
    if (!persistAllowed())
        return false;
    bp::SettingsFile state = bp::SettingsFile::Missing;
    const bp::Settings disk = bp::loadSettings(&state);
    m_settingsMissing = state == bp::SettingsFile::Missing || state == bp::SettingsFile::Damaged;
    if (state != bp::SettingsFile::Ok)
        return false; // nothing to take over; an unreadable file is reported by the save
    const bool rootsChanged = !(changing & bp::ScanRootsKey) && disk.scanRoots != m_settings.scanRoots;
    if (rootsChanged)
        m_settings.scanRoots = disk.scanRoots;
    m_suppressSave = true;
    if (!(changing & bp::OutputDirKey) && disk.outputDir != m_settings.outputDir) {
        m_settings.outputDir = disk.outputDir;
        m_outField->setPath(disk.outputDir);
    }
    if (!(changing & bp::BackupDirKey) && disk.backupDir != m_settings.backupDir) {
        m_settings.backupDir = disk.backupDir;
        m_bakField->setPath(disk.backupDir);
    }
    m_suppressSave = false;
    if (!(changing & bp::ScanDepthKey) && disk.scanDepth != m_settings.scanDepth) {
        m_settings.scanDepth = disk.scanDepth;
        const QSignalBlocker blocker(m_depth);
        m_depth->setValue(disk.scanDepth);
    }
    if (!(changing & bp::ConsoleKey) && (disk.consoleFw != m_settings.consoleFw || disk.consoleModel != m_settings.consoleModel
                                         || disk.consoleName != m_settings.consoleName || disk.consoles != m_settings.consoles)) {
        m_settings.consoleFw = disk.consoleFw;
        m_settings.consoleModel = disk.consoleModel;
        m_settings.consoleName = disk.consoleName;
        m_settings.consoles = disk.consoles;
        showConsole();
    }
    if (!(changing & bp::PackagesKey) && (disk.fpkgCli != m_settings.fpkgCli || disk.updatePkg != m_settings.updatePkg)) {
        m_settings.fpkgCli = disk.fpkgCli;
        m_settings.updatePkg = disk.updatePkg;
        showConsole();
    }
    if (rootsChanged)
        updateButtons();
    return rootsChanged;
}

void BackportPage::persistSettings(int keys)
{
    if (!persistAllowed())
        return;
    QString error;
    // A file that did not exist is written whole, so it holds what this page shows.
    if (bp::saveSettings(m_settings, m_settingsMissing ? int(bp::AllSettingsKeys) : keys, &error)) {
        m_settingsMissing = false;
        m_settingsBar->hide();
        return;
    }
    log(QStringLiteral("WARN"), QStringLiteral("PS5 Backport settings not saved: %1").arg(error), false);
    showSettingsProblem(FW_TR("The PS5 Backport settings were not saved"), error + u'.');
}

void BackportPage::showSettingsProblem(const QString& title, const QString& message, bool replaced)
{
    m_settingsBar->setTitle(title);
    // A damaged file is replaced by the next save; one that cannot be read or
    // written is left alone, so nothing is kept.
    m_settingsBar->setMessage(replaced ? message
                                       : message + u' '
                                             + FW_TR("Scan locations and folders you change here are kept for this session only. If "
                                                     "PS5 Backport GUI is open, close it."));
    m_settingsBar->show();
}

void BackportPage::log(const QString& level, const QString& message, bool toBox)
{
    if (persistAllowed())
        bp::appendAppLog(level, message);
    Log lg(QStringLiteral("backport"));
    if (level == QLatin1String("ERROR"))
        lg.error(message);
    else if (level == QLatin1String("WARN"))
        lg.warn(message);
    else
        lg.info(message);
    if (!toBox)
        return;
    QColor lc = color::accent_hi, mc = color::fg_1;
    if (level == QLatin1String("OK")) {
        lc = color::success;
        mc = color::success_hi;
    } else if (level == QLatin1String("WARN")) {
        lc = color::warn;
        mc = color::warn_hi;
    } else if (level == QLatin1String("ERROR")) {
        lc = color::danger;
        mc = color::danger_hi;
    }
    QScrollBar* sb = m_logBox->verticalScrollBar();
    const bool atEnd = sb->value() >= sb->maximum() - 4;
    const QString html = QStringLiteral("<span style='color:%1'>[%2]</span> <span style='color:%3'>[%4]</span> "
                                        "<span style='color:%5;white-space:pre-wrap'>%6</span>")
                             .arg(hex(color::fg_5), QTime::currentTime().toString(QStringLiteral("HH:mm:ss")), hex(lc), level,
                                  hex(mc), message.toHtmlEscaped());
    m_logBox->append(html);
    if (atEnd)
        sb->setValue(sb->maximum());
}

void BackportPage::setState(const QString& text, Tone tone)
{
    m_engineBadge->set(text, tone);
    emit statusContextChanged();
}

int BackportPage::targetSdk() const { return m_sdk->currentData().toInt(); }

QString BackportPage::outputRoot() const { return bp::nativeFolder(m_outField->path()); }

QStringList BackportPage::checkedKeys() const
{
    QStringList out;
    for (const auto& r : m_model->rows())
        if (r.checked)
            out << r.game.key;
    return out;
}

QStringList BackportPage::selectedKeys() const
{
    QStringList out;
    for (const QModelIndex& i : m_table->selectionModel()->selectedRows())
        out << m_model->rows()[size_t(m_proxy->mapToSource(i).row())].game.key;
    return out;
}

BackportRow* BackportPage::currentRow()
{
    const QModelIndex i = m_table->currentIndex();
    if (!i.isValid())
        return nullptr;
    return &m_model->rows()[size_t(m_proxy->mapToSource(i).row())];
}

void BackportPage::saveDestinations()
{
    if (m_suppressSave || m_demo)
        return;
    // Native separators, as the standalone program stores and shows them; the
    // engine job and every text built from these values use the same form.
    const QString out = bp::nativeFolder(m_outField->path());
    const QString bak = bp::nativeFolder(m_bakField->path());
    int keys = 0;
    if (out != m_settings.outputDir)
        keys |= bp::OutputDirKey;
    if (bak != m_settings.backupDir)
        keys |= bp::BackupDirKey;
    if (!keys)
        return; // nothing the user changed: the shared file is left alone
    reloadSettings(keys);
    m_settings.outputDir = out;
    m_settings.backupDir = bak;
    persistSettings(keys);
    publishOptions();
}

// "Last scan 14:02" at the end of the search row: whole when it is short,
// cut only when it is long (a count of folders read) and the row is full.
void BackportPage::setScanText(const QString& text)
{
    m_scanLabel->setFullText(text);
    m_scanLabel->setMinimumWidth(std::min(m_scanLabel->fontMetrics().horizontalAdvance(text) + 6, 140));
}

void BackportPage::openPath(const QString& path)
{
    if (path.isEmpty())
        return;
    if (!QDesktopServices::openUrl(QUrl::fromLocalFile(path)))
        Sheet::message(window(), FW_TR("Could not open"), FW_TR("Could not open %1").arg(QDir::toNativeSeparators(path)),
                       Sheet::Icon::Error);
}

void BackportPage::updateModeLine()
{
    QStringList parts{FW_TR("backport + originals ZIPs"),
                      m_apply->isChecked() ? FW_TR("apply to game folders") : FW_TR("game folders unchanged")};
    const int n = targetSdk();
    if (n > 4)
        parts << FW_TR("SDK %1 (FW %1.00+)").arg(n);
    if (m_proFix->isChecked())
        parts << FW_TR("PS5 Pro GPU fix");
    if (m_proBuild->isChecked())
        parts << FW_TR("PS5 Pro console (Pro only)");
    if (m_offline->isChecked() && engineHasOfflineMode())
        parts << FW_TR("Offline mode");
    if (sdkRaiseAllowed())
        parts << FW_TR("SDK above the game's own allowed");
    if (engineHasTest8Tools() && m_extra.any()) {
        QStringList extra;
        for (int sdk : m_extra.sdks)
            extra << QStringLiteral("SDK %1").arg(sdk);
        if (m_extra.pro)
            extra << FW_TR("PS5 Pro");
        parts << FW_TR("extra builds: %1").arg(extra.join(QStringLiteral(", ")));
    }
    m_modeLine->setText(FW_TR("Next run: %1").arg(parts.join(QStringLiteral(" \u00b7 "))));
    publishOptions();
}

void BackportPage::publishOptions()
{
    m_library.setBackportOptions(QJsonObject{{QStringLiteral("targetSdk"), targetSdk()},
                                             {QStringLiteral("proFix"), m_proFix->isChecked()},
                                             {QStringLiteral("proBuild"), m_proBuild->isChecked()},
                                             {QStringLiteral("offline"), m_offline->isChecked() && engineHasOfflineMode()},
                                             {QStringLiteral("outputDir"), outputRoot()},
                                             {QStringLiteral("backupDir"), bp::nativeFolder(m_bakField->path())}});
}

bool BackportPage::setRunState(RunState state)
{
    if (m_runState == state)
        return true;
    const bool workerAlive = m_worker && m_worker->isRunning();
    bool allowed = false;
    switch (state) {
    case RunState::Idle:
        allowed = !workerAlive; // the page is never idle next to a live worker
        break;
    case RunState::Preflight:
        allowed = m_runState == RunState::Idle;
        break;
    case RunState::Running:
        allowed = (m_runState == RunState::Idle || m_runState == RunState::Preflight) && !workerAlive;
        break;
    case RunState::Cancelling:
        allowed = m_runState == RunState::Running;
        break;
    }
    if (!allowed)
        return false;
    // The engine lock (EngineLock.h) is the page's from the moment it leaves
    // Idle (a run's destination check included) until it is Idle again: a
    // queue job's worker never runs beside one of the page's.
    if (m_runState == RunState::Idle && state != RunState::Idle && bp::engineLockOwner() != kLockOwner
        && !bp::tryLockEngine(kLockOwner, FW_TR("the Backport tab")))
        return false;
    if (state == RunState::Idle)
        bp::unlockEngine(kLockOwner);
    m_runState = state;
    updateButtons();
    updateLibraryState();
    return true;
}

void BackportPage::setScanning(bool on)
{
    if (m_scanning == on)
        return;
    m_scanning = on;
    updateButtons();
    updateLibraryState();
}

// Every action that would start a run, a batch or a scan asks here first.
bool BackportPage::idleForNewWork()
{
    if (isIdle())
        return true;
    Sheet::message(window(), QStringLiteral("Backport"),
                   isPreflight() ? FW_TR("The run you started is still checking its destinations. Wait for it to start or stop.")
                                 : FW_TR("Wait for the current run to finish."));
    return false;
}

bool BackportPage::standaloneEngineIdle(bool backport)
{
    if (!bp::foreignEngineRunning())
        return true;
    Sheet::message(window(), QStringLiteral("Backport"),
                   backport ? FW_TR("PS5 Backport GUI is running. Close it, or let it finish, before starting a backport.")
                            : FW_TR("PS5 Backport GUI is running. Close it, or let it finish, before this job."),
                   Sheet::Icon::Warning);
    return false;
}

bool BackportPage::engineHasOfflineMode()
{
    // The option and the newer ledger came with 0.3.5; 0.3.4 is the one
    // regular release without them.
    return QLatin1String(bp::kEngineVersion) != QLatin1String("0.3.4");
}

bool BackportPage::engineHasDlc()
{
    // Add DLC (the "dlc" job), the fakelib job's omit_appcontent and the GTA VI
    // title package came with 0.3.5-test5; the two older pins have none.
    const QLatin1String v(bp::kEngineVersion);
    return v != QLatin1String("0.3.4") && v != QLatin1String("0.3.5-test4");
}

bool BackportPage::engineHasSdkRaise()
{
    // allow_sdk_raise came with 0.3.5-test6; of the pins, test7 has it.
    return engineHasDlc() && QLatin1String(bp::kEngineVersion) != QLatin1String("0.3.5-test5");
}

bool BackportPage::engineHasTest8Tools()
{
    // The explain and smplus jobs (and the window's Extra builds and test
    // result report) came with 0.3.5-test8; of the pins before it, none.
    return engineHasSdkRaise() && QLatin1String(bp::kEngineVersion) != QLatin1String("0.3.5-test7");
}

bool BackportPage::sdkRaiseAllowed() const { return engineHasSdkRaise() && m_sdkRaise && m_sdkRaise->isChecked(); }

// The one gate into Running: from Idle, or from the destination check of this
// very run, and never while a worker is alive. One worker at a time.
bool BackportPage::enterRunning(Kind kind)
{
    if (isRunning() || (m_worker && m_worker->isRunning()))
        return false;
    if (isPreflight() && kind != Kind::Backport)
        return false;
    const Kind before = m_kind;
    m_kind = kind; // updateButtons() reads it
    if (setRunState(RunState::Running))
        return true;
    m_kind = before;
    return false;
}

void BackportPage::updateButtons()
{
    const bool running = isRunning();
    const bool busy = !isIdle(); // a run, or the check before one
    if (running) {
        m_start->setText(isCancelling() ? FW_TR("Cancelling\u2026") : FW_TR("Cancel"));
        setButtonVariant(m_start, ButtonVariant::Danger);
        setButtonIcon(m_start, QStringLiteral("stop"));
    } else {
        m_start->setText(FW_TR("Start Backport"));
        setButtonVariant(m_start, ButtonVariant::Primary);
        setButtonIcon(m_start, QStringLiteral("play"));
    }
    // Checking the destinations, cancelling already, or a restore (which must
    // finish): nothing to press.
    m_start->setEnabled(!(isPreflight() || (running && (isCancelling() || m_kind == Kind::Restore))));
    m_switchBtn->setEnabled(!busy && !isScanning());
    m_dlcBtn->setEnabled(m_switchBtn->isEnabled()); // and so can Add DLC
    m_toolsBtn->setEnabled(m_switchBtn->isEnabled() && !m_explainReading);
    m_rescanBtn->setEnabled(!busy && !isScanning());
    m_addBtn->setEnabled(!busy);
    m_rootsBtn->setEnabled(!busy);
    // The destinations too: a run keeps the folders its check approved.
    for (QWidget* w : std::initializer_list<QWidget*>{m_sdk, m_apply, m_proFix, m_proBuild, m_offline, m_sdkRaise, m_outField, m_bakField,
                                                       m_extraBtn, m_consoleFw, m_consoleModel, m_consoleName, m_consolesBtn, m_packagesBox})
        w->setEnabled(!busy);
    m_rootsBtn->setText(FW_TR("Locations (%1)").arg(m_settings.scanRoots.size()));
    updateStartTip();
}

// The Start button says what a click would ask for; it stays enabled, and the
// click still explains it.
void BackportPage::updateStartTip()
{
    m_start->setToolTip(isIdle() && m_selected == 0 ? FW_TR("Select at least one game in the Game library.") : QString());
}

void BackportPage::updateStats()
{
    int games = 0, sel = 0, ready = 0, running = 0, done = 0, failed = 0;
    for (const auto& r : m_model->rows()) {
        ++games;
        if (r.checked)
            ++sel;
        if (r.checked && !r.game.alreadyBackported && r.game.appliedRecord.isEmpty() && r.tone != QLatin1String("busy")
            && r.status != kNeedsSdk && !r.dumpStop)
            ++ready;
        if (r.tone == QLatin1String("busy"))
            ++running;
        if (r.status == QLatin1String("Done") || r.status == QLatin1String("No change needed"))
            ++done;
        if (r.status == QLatin1String("Failed") || r.status == QLatin1String("Partial") || r.status == QLatin1String("Cancelled"))
            ++failed;
    }
    auto set = [this](const QString& name, int n) {
        if (auto* c = m_chips.value(name))
            c->setText(QStringLiteral("%1  %2").arg(i18n::translate(name)).arg(n));
    };
    set(QStringLiteral("Games"), games);
    set(QStringLiteral("Selected"), sel);
    set(QStringLiteral("Ready"), ready);
    set(QStringLiteral("Running"), running);
    set(QStringLiteral("Done"), done);
    set(QStringLiteral("Failed / partial"), failed);
    m_selected = sel;
    updateStartTip();
    m_countBadge->set(games == 0 ? FW_TR("No games yet")
                                 : games == 1 ? FW_TR("1 game found") : FW_TR("%1 games found").arg(games),
                      games ? Tone::Info : Tone::Neutral);
    m_countBadge->setIconName(QString());
}

void BackportPage::updateLibraryState()
{
    const bool noRoots = m_settings.scanRoots.isEmpty() && m_model->rowCount() == 0;
    const bool empty = m_proxy->rowCount() == 0;
    m_emptyDrop->setVisible(noRoots && !isScanning());
    m_table->setVisible(!empty);
    QString text;
    if (empty && !noRoots) {
        if (m_model->rowCount() > 0)
            text = FW_TR("No game matches the search.");
        else if (isScanning())
            text = FW_TR("Scanning\u2026");
        else
            text = FW_TR("No game folders found in the scan locations.");
    } else if (empty && isScanning()) {
        text = FW_TR("Scanning\u2026");
    }
    m_emptyText->setText(text);
    m_emptyText->setVisible(!text.isEmpty());
}

QString BackportPage::statusContext() const
{
    if (isRunning())
        return m_current->fullText();
    return QStringLiteral("PS5 Backport %1 \u00b7 %2").arg(QLatin1String(bp::kEngineVersion), m_engineBadge->text());
}

// ---- engine -----------------------------------------------------------------------------------

void BackportPage::onShown()
{
    if (m_offerPending && m_engine == Engine::Ready)
        QTimer::singleShot(0, this, [this] {
            if (m_offerPending && isVisible())
                offerInterruptedRestores();
        });
    if (m_shownOnce || testMode())
        return;
    m_shownOnce = true;
    log(QStringLiteral("INFO"), QStringLiteral("PS5 Backport engine %1 by Deckerr97%2 started")
                                    .arg(QLatin1String(bp::kEngineVersion), bp::kEngineIsTestingBuild ? QStringLiteral(" (testing build)") : QString()));
    log(QStringLiteral("INFO"), QStringLiteral("Builds are verified offline; test them on a console and report problems with Report a problem"));
    if (!m_settings.scanRoots.isEmpty() && m_model->rowCount() == 0 && !isScanning())
        rescan();
    prepareEngine();
}

void BackportPage::prepareEngine()
{
    if (m_engine == Engine::Preparing || m_engine == Engine::Ready || m_demo)
        return;
    const QString exe = bp::engineExecutable();
    if (exe.isEmpty()) {
        m_engine = Engine::Missing;
        setState(FW_TR("Engine missing"), Tone::Err);
        m_engineLine->setText(FW_TR("PS5 Backport engine %1 is not part of this installation.").arg(QLatin1String(bp::kEngineVersion)));
        m_engineBar->setTone(Tone::Err);
        m_engineBar->setTitle(FW_TR("The backport engine is missing"));
#ifdef Q_OS_WIN
        m_engineBar->setMessage(FW_TR("This copy of the app has no engines\\backport\\%1. Download the app again from the "
                                               "official GitHub release page.")
                                    .arg(QLatin1String(bp::kEngineExeName)));
#else
        m_engineBar->setMessage(FW_TR("This copy of the app has no %1. Download the app again from the official GitHub release page.")
                                    .arg(QDir::toNativeSeparators(bp::engineRelativePath())));
#endif
        m_engineBar->show();
        return;
    }
    if (qEnvironmentVariableIsSet("FW_OFFLINE") && !qEnvironmentVariableIsSet("FW_BACKPORT_ENGINE"))
        return; // tests and screenshot runs never start the engine on their own
    // A queue job's worker is running: the selftest waits for it (every
    // worker job clears the engine's work folders).
    if (!bp::tryLockEngine(kSelftestLockOwner, FW_TR("the Backport tab"))) {
        m_engineWaiting = true;
        setState(FW_TR("Engine in use by the queue"), Tone::Info);
        return;
    }
    m_engineWaiting = false;
    m_engine = Engine::Preparing;
    setState(FW_TR("Preparing engine\u2026"), Tone::Info);
    m_engineLine->setText(bp::kEngineIsTestingBuild
                              ? FW_TR("PS5 Backport engine %1 by Deckerr97 (bundled testing build)").arg(QLatin1String(bp::kEngineVersion))
                              : FW_TR("PS5 Backport engine %1 by Deckerr97 (bundled)").arg(QLatin1String(bp::kEngineVersion)));
    auto* w = new bp::Worker(this);
    connect(w, &bp::Worker::progress, this, [this](const QJsonObject& ev) {
        const QString d = ev.value(QStringLiteral("detail")).toString();
        if (!d.isEmpty())
            log(QStringLiteral("INFO"), d);
    });
    connect(w, &bp::Worker::finished, this, [this, w](const QJsonObject& r) {
        w->deleteLater();
        bp::unlockEngine(kSelftestLockOwner);
        if (r.value(QStringLiteral("status")).toString() == QLatin1String("DONE")) {
            m_engineRevision = r.value(QStringLiteral("revision")).toString();
            engineReady();
        } else {
            m_engine = Engine::Failed;
            m_engineError = r.value(QStringLiteral("headline")).toString();
            const QString tail = r.value(QStringLiteral("stderr")).toString();
            log(QStringLiteral("ERROR"), QStringLiteral("Engine preparation failed: %1").arg(m_engineError), false);
            if (!tail.isEmpty())
                log(QStringLiteral("ERROR"), tail.right(600), false);
            log(QStringLiteral("ERROR"), QStringLiteral("The backport engine could not be set up"));
            setState(FW_TR("Engine unavailable"), Tone::Err);
            m_engineBar->setTone(Tone::Err);
            m_engineBar->setTitle(FW_TR("The backport engine could not be set up"));
            m_engineBar->setMessage(FW_TR("Scanning still works; backporting is unavailable. %1").arg(m_engineError));
            m_engineBar->show();
        }
    });
    QString err;
    if (!w->start(QJsonObject{{QStringLiteral("cmd"), QStringLiteral("selftest")}}, &err)) {
        w->deleteLater();
        bp::unlockEngine(kSelftestLockOwner);
        m_engine = Engine::Failed;
        m_engineError = err;
        setState(FW_TR("Engine unavailable"), Tone::Err);
        log(QStringLiteral("ERROR"), err);
    }
}

void BackportPage::engineReady()
{
    m_engine = Engine::Ready;
    m_engineBar->hide();
    setState(FW_TR("Ready"), Tone::Ok);
    m_engineLine->setText(engineLine(m_engineRevision));
    log(QStringLiteral("INFO"), QStringLiteral("Backport engine ready (backend %1)").arg(m_engineRevision));
    // The question belongs to this page: it waits until the page is in front.
    m_offerPending = true;
    if (isVisible())
        offerInterruptedRestores();
}

// The engine check shared by every action that starts a worker.
bool BackportPage::engineUsable()
{
    switch (m_engine) {
    case Engine::Missing:
        Sheet::message(window(), FW_TR("The backport engine is missing"),
                       FW_TR("This copy of the app has no backport engine. Download the app again from the official GitHub release page."),
                       Sheet::Icon::Error);
        return false;
    case Engine::Preparing:
        Sheet::message(window(), QStringLiteral("Backport"), FW_TR("The backport engine is not ready yet."), Sheet::Icon::Warning);
        return false;
    case Engine::Failed:
        Sheet::message(window(), FW_TR("The backport engine could not be set up"), m_engineError, Sheet::Icon::Error);
        return false;
    case Engine::Unknown:
    case Engine::Ready:
        break;
    }
    if (const QString owner = bp::engineLockOwner(); !owner.isEmpty() && owner != kLockOwner && owner != kSelftestLockOwner) {
        Sheet::message(window(), QStringLiteral("Backport"),
                       FW_TR("The backport engine is busy with a job in the queue (%1). Wait for it to finish, or cancel it on the "
                             "Queue page.")
                           .arg(bp::engineLockHolder()),
                       Sheet::Icon::Warning);
        return false;
    }
    return true;
}

// The badge between runs (and after a screenshot state): what is known of the engine.
void BackportPage::showEngineState()
{
    switch (m_engine) {
    case Engine::Ready:
        setState(FW_TR("Ready"), Tone::Ok);
        break;
    case Engine::Preparing:
        setState(FW_TR("Preparing engine…"), Tone::Info);
        break;
    case Engine::Missing:
        setState(FW_TR("Engine missing"), Tone::Err);
        break;
    case Engine::Failed:
        setState(FW_TR("Engine unavailable"), Tone::Err);
        break;
    case Engine::Unknown:
        setState(FW_TR("Not checked"), Tone::Neutral);
        break;
    }
}

void BackportPage::offerInterruptedRestores()
{
    m_offerPending = false;
    QPointer<BackportPage> self(this);
    for (const QJsonObject& row : bp::interruptedApplies()) {
        if (!isIdle() || offerRestore(row) || !self)
            return; // one at a time; the rest are offered again next time
    }
}

// Asks whether to restore the folder of one unfinished apply or restore;
// true when the user said yes (runRestore() says when it is refused).
bool BackportPage::offerRestore(const QJsonObject& row)
{
    QPointer<BackportPage> self(this);
    const QString game = QDir::toNativeSeparators(row.value(QStringLiteral("game_dir")).toString());
    const QString backup = QDir::toNativeSeparators(row.value(QStringLiteral("backup_dir")).toString());
    const QString state = row.value(QStringLiteral("state")).toString();
    // PS5 Backport GUI 0.3.5 also records restores that did not finish.
    QString text = state == QLatin1String("ROLLBACK_INCOMPLETE")
        ? FW_TR("An earlier restore of this game folder could not finish:\n\n%1\n\nIf PS5 Backport GUI is still working on this "
                "folder, choose Not now. Otherwise, restore its original files now from the verified backup?\n%2")
        : state == QLatin1String("RESTORING")
        ? FW_TR("An earlier restore of this game folder was interrupted before it had finished:\n\n%1\n\nIf PS5 Backport GUI is "
                "still working on this folder, choose Not now. Otherwise, restore its original files now from the verified backup?\n%2")
        : FW_TR("Applying a backport to this game folder may have been interrupted:\n\n%1\n\nIf PS5 Backport "
                "GUI is still working on this folder, choose Not now. Otherwise, restore its original "
                "files now from the verified backup?\n%2");
    text = text.arg(game, backup);
    // A journal of the newer standalone program, and an older engine here.
    if (row.value(QStringLiteral("written_by_035")).toBool() && !engineHasOfflineMode())
        text += QStringLiteral("\n\n")
            + FW_TR("This was recorded by a newer PS5 Backport GUI (0.3.5). If the restore here does not finish, restore the "
                    "folder with that program.");
    const bool yes = Sheet::confirm(window(), FW_TR("Unfinished apply"), text, FW_TR("Not now"), FW_TR("Restore originals"), false,
                                    Sheet::Icon::Warning);
    if (!self || !yes)
        return false;
    // The question may have been open for a while: runRestore() looks for the
    // standalone program again. The backup run is the folder that holds the
    // journal, as for a restore chosen by hand.
    const QString journal = row.value(QStringLiteral("journal")).toString();
    runRestore(QFileInfo(journal).isFile() ? QDir::toNativeSeparators(QFileInfo(journal).absolutePath())
                                           : row.value(QStringLiteral("backup_dir")).toString());
    return true;
}

// ---- scanning ---------------------------------------------------------------------------------

namespace {

// What can be added as a scan location: a folder, or (0.3.6) a game package.
bool addable(const QUrl& u)
{
    if (!u.isLocalFile())
        return false;
    const QString path = u.toLocalFile();
    return QFileInfo(path).isDir() || (BackportPage::engineHasImportCheck() && bp::isPackagePath(path));
}

} // namespace

bool BackportPage::acceptsDrop(const QList<QUrl>& urls) const
{
    return std::any_of(urls.begin(), urls.end(), addable);
}

void BackportPage::dropUrls(const QList<QUrl>& urls)
{
    QStringList dirs;
    int ignored = 0;
    for (const QUrl& u : urls) {
        if (addable(u))
            dirs << u.toLocalFile();
        else
            ++ignored;
    }
    if (ignored)
        log(QStringLiteral("WARN"), QStringLiteral("%1 ignored: only folders%2 can be added")
                                        .arg(counted(ignored, QStringLiteral("dropped item"), QStringLiteral("dropped items")),
                                             engineHasImportCheck() ? QStringLiteral(" and game packages (.pkg)") : QString()));
    if (!dirs.isEmpty())
        QTimer::singleShot(0, this, [this, dirs] { addRoots(dirs); }); // never inside the drop handler (#25)
}

void BackportPage::setDragHighlight(bool on)
{
    m_libraryCard->setDropHighlight(on);
    m_emptyDrop->setHighlighted(on);
}

void BackportPage::navigateWith(const QVariantMap& args)
{
    // A dump repair's restore and backport (#26): one at a time, never next to another run.
    if (args.contains(QStringLiteral("repair"))) {
        QJsonObject state = QJsonObject::fromVariantMap(args.value(QStringLiteral("repair")).toMap());
        if (isRepairing() || !isIdle()) { // a scan may run: the game is selected when it ends
            repair::addStep(state, QStringLiteral("start"), QStringLiteral("failed"),
                            FW_TR_NOOP("The Backport tab was busy with another run. Repair again when it has finished."));
            log(QStringLiteral("WARN"), QStringLiteral("Repair not started: the tab is busy"));
            (void)repair::checkAgain(m_ctx, state);
            return;
        }
        const tools::DumpRepairPlan plan = repair::planOf(state);
        m_repair = state;
        m_repairStage = RepairStage::Selecting;
        m_repairKey = bp::normKey(plan.gameFolder);
        log(QStringLiteral("INFO"), QStringLiteral("Repair of %1: %2")
                                        .arg(QDir::toNativeSeparators(plan.gameFolder),
                                             plan.restore && plan.backport ? QStringLiteral("restore the originals, then backport for firmware %1.xx (SDK %2)").arg(plan.firmware).arg(plan.targetSdk)
                                             : plan.restore             ? QStringLiteral("restore the originals")
                                                                        : QStringLiteral("backport for firmware %1.xx (SDK %2)").arg(plan.firmware).arg(plan.targetSdk)));
    }
    // One request for any number of folders: one write of the shared settings
    // and one scan.
    QStringList dirs = args.value(QStringLiteral("folders")).toStringList();
    if (args.contains(QStringLiteral("folder")))
        dirs << args.value(QStringLiteral("folder")).toString();
    dirs.removeAll(QString());
    // "select": the game to tick, select and show once it is listed (Dump
    // check › Backport…); "restore": and offer to restore its originals.
    const QString select = args.value(QStringLiteral("select")).toString();
    if (!select.isEmpty()) {
        m_selectKey = bp::normKey(select);
        m_selectRestore = args.value(QStringLiteral("restore")).toBool();
    }
    if (!dirs.isEmpty())
        addRoots(dirs);
    // Already listed, and no scan on its way: now.
    if (!m_selectKey.isEmpty() && !isScanning())
        QTimer::singleShot(0, this, &BackportPage::selectRequested);
}

void BackportPage::selectRequested()
{
    if (m_selectKey.isEmpty() || isScanning())
        return;
    const QString key = m_selectKey;
    const bool restore = m_selectRestore;
    m_selectKey.clear();
    m_selectRestore = false;
    BackportRow* r = m_model->rowByKey(key);
    const bool repairing = m_repairStage == RepairStage::Selecting && key == m_repairKey;
    if (!r) {
        if (repairing)
            endRepair(QStringLiteral("start"), QStringLiteral("failed"), FW_TR_NOOP("The Backport tab did not list the game folder %1."),
                      {QDir::toNativeSeparators(repair::planOf(m_repair).gameFolder)});
        return;
    }
    if (isIdle() && r->game.appliedRecord.isEmpty() && !r->game.alreadyBackported) {
        r->checked = true;
        m_model->rowChanged(key);
        emit m_model->checkedChanged();
    }
    if (!m_search->text().isEmpty())
        m_search->clear(); // the game must be in view
    const QModelIndex src = m_model->index(m_model->indexOfKey(key), BackportGameModel::TitleCol);
    const QModelIndex shown = m_proxy->mapFromSource(src);
    if (shown.isValid()) {
        m_table->selectionModel()->select(shown, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
        m_table->setCurrentIndex(shown);
        m_table->scrollTo(shown, QAbstractItemView::PositionAtCenter);
    }
    if (repairing) {
        QTimer::singleShot(0, this, &BackportPage::repairSelected);
        return;
    }
    if (!restore)
        return;
    // The restore of this folder's applied backport, asked first as by hand.
    const QString journal = r->game.appliedRecord.value(QStringLiteral("journal")).toString();
    if (journal.isEmpty() || !QFileInfo(journal).isFile()) {
        Sheet::message(window(), FW_TR("Restore"),
                       FW_TR("No backup of an applied backport is recorded for this game folder. Choose the backup with Restore "
                             "originals from a backup… (Backups & support)."),
                       Sheet::Icon::Info);
        return;
    }
    const QString run = QDir::toNativeSeparators(QFileInfo(journal).absolutePath());
    QPointer<BackportPage> self(this);
    if (!Sheet::confirm(window(), FW_TR("Restore original files?"),
                        FW_TR("Restore the original files of\n%1\nfrom\n%2?\n\nFiles the backport added are removed only if they are unchanged.")
                            .arg(r->game.path, run),
                        FW_TR("Cancel"), FW_TR("Restore"), true, Sheet::Icon::Warning))
        return;
    if (self)
        runRestore(run);
}

void BackportPage::addRoots(const QStringList& dirs)
{
    if (!idleForNewWork())
        return;
    bool changed = reloadSettings();
    QStringList keys;
    for (const QString& r : m_settings.scanRoots)
        keys << bp::normKey(r);
    bool added = false;
    for (const QString& d : dirs) {
        if (d.trimmed().isEmpty())
            continue;
        const QString abs = QDir::toNativeSeparators(QFileInfo(d).absoluteFilePath());
        if (keys.contains(bp::normKey(abs)))
            continue;
        keys << bp::normKey(abs);
        m_settings.scanRoots << abs;
        added = true;
        log(QStringLiteral("INFO"), QStringLiteral("Scan location added: %1").arg(abs));
    }
    if (added)
        persistSettings(bp::ScanRootsKey);
    changed = changed || added;
    updateButtons();
    // A location that is already known is not scanned again; a list that was
    // never filled still needs its first scan.
    if (changed || (m_model->rowCount() == 0 && !isScanning() && !m_settings.scanRoots.isEmpty()))
        rescan();
}

void BackportPage::rescan()
{
    if (!idleForNewWork())
        return;
    if (m_demo)
        return;
    const quint64 gen = ++m_scanGen;
    if (m_scanCancel)
        m_scanCancel->store(true);
    m_scanCancel = std::make_shared<std::atomic_bool>(false);
    // Keep each row's tick, result and status across the rescan (by key). A
    // scan that is restarted has only listed some of the games again, so the
    // rows are merged into the memory, never taken as the whole of it.
    for (const auto& r : m_model->rows())
        m_rowMemory.insert(r.game.key, r);
    m_model->clear();
    clearCoverCache(); // icons may have changed on disk since the last scan
    setScanning(true);
    setScanText(FW_TR("Scanning\u2026"));
    updateLibraryState();
    const QStringList roots = m_settings.scanRoots;
    if (roots.isEmpty()) {
        onScanFinished(gen, 0);
        return;
    }
    log(QStringLiteral("INFO"), roots.size() == 1 ? QStringLiteral("Scanning 1 location…")
                                                  : QStringLiteral("Scanning %1 locations…").arg(roots.size()));
    const QStringList excludes = {m_outField->path(), m_bakField->path(), bp::engineHome(), bp::folders().dataDir, bp::folders().configDir};
    // A location inside a folder the program writes to is never searched:
    // said here, or its games would just not appear.
    for (const QString& root : roots) {
        const QString in = bp::normKey(root);
        for (qsizetype i = 0; i < excludes.size(); ++i) {
            const QString folder = excludes[i].trimmed().isEmpty() ? QString() : bp::normKey(excludes[i]);
            if (folder.isEmpty() || !(in == folder || in.startsWith(folder.endsWith(QDir::separator()) ? folder : folder + QDir::separator())))
                continue;
            const QString role = i == 0 ? QStringLiteral("the backport output folder")
                : i == 1                ? QStringLiteral("the originals backup folder")
                                        : QStringLiteral("one of the program's own folders");
            log(QStringLiteral("WARN"),
                QStringLiteral("Scan location skipped: %1 is %2%3, and that folder is never scanned. %4, then press Rescan.")
                    .arg(root, in == folder ? QString() : QStringLiteral("inside "), role,
                         i < 2 ? QStringLiteral("Choose another folder under Save to, or move the games out of it")
                               : QStringLiteral("Move the games to another folder and add that folder")));
            break;
        }
    }
    const int depth = m_settings.scanDepth;
    auto cancel = m_scanCancel;
    QPointer<BackportPage> self(this);
    auto prev = std::make_shared<const QHash<QString, BackportRow>>(m_rowMemory);
    // The results are posted to the application object and the page is looked
    // at only there, on the GUI thread: the scan thread never touches it.
    const bool readLedger = mayReadSharedFiles();
    (void)QtConcurrent::run([self, gen, roots, excludes, depth, cancel, prev, readLedger] {
        QStringList gone;
        for (const QString& r : roots)
            if (!QFileInfo(r).isDir() && !bp::isPackagePath(r))
                gone << r;
        if (!gone.isEmpty())
            QMetaObject::invokeMethod(qApp, [self, gen, gone] {
                if (self && gen == self->m_scanGen)
                    for (const QString& r : gone)
                        self->log(QStringLiteral("WARN"), QStringLiteral("Scan location not found (is its drive connected?): %1").arg(r));
            });
        QStringList games = bp::discoverGames(roots, depth, excludes, cancel.get());
        if (!engineHasImportCheck()) // an older engine has no use for a package
            games.removeIf([](const QString& g) { return bp::isPackagePath(g); });
        QMetaObject::invokeMethod(qApp, [self, gen, n = games.size()] {
            if (self && gen == self->m_scanGen)
                self->setScanText(n == 1 ? FW_TR("Reading 1 game folder…")
                                                  : FW_TR("Reading %1 game folders…").arg(n));
        });
        int count = 0;
        QString ledgerProblem; // unreadable is not "nothing was applied"
        const QJsonArray ledger = readLedger ? bp::readLedger(&ledgerProblem) : QJsonArray();
        if (!ledgerProblem.isEmpty())
            QMetaObject::invokeMethod(qApp, [self, ledgerProblem] {
                if (self)
                    self->log(QStringLiteral("WARN"), ledgerProblem);
            });
        for (const QString& g : games) {
            if (cancel->load())
                return;
            bp::Game game = bp::readGame(g, ledger);
            ++count;
            QMetaObject::invokeMethod(qApp, [self, gen, game, prev] {
                if (!self || gen != self->m_scanGen)
                    return;
                BackportRow row;
                row.game = game;
                if (const auto it = prev->constFind(game.key); it != prev->constEnd()) {
                    const BackportRow& p = it.value();
                    row.checked = p.checked;
                    row.result = p.result;
                    row.importCheck = p.importCheck;
                    row.proInfo = p.proInfo;
                    // "Backport applied", "Restore needed", "Already backported"
                    // and "Needs SDK ≤ N" describe the folder (and the options)
                    // as they were then; they are decided again below.
                    if (p.status != QLatin1String("Backport applied") && p.status != QLatin1String("Already backported")
                        && p.status != kRestoreNeeded && p.status != kNeedsSdk && !p.dumpStop) {
                        row.status = p.status;
                        row.tone = p.tone;
                        row.detail = p.detail;
                    }
                }
                const QString ledgerState = game.appliedRecord.value(QStringLiteral("state")).toString();
                if (ledgerState == QLatin1String("ROLLBACK_INCOMPLETE") || ledgerState == QLatin1String("RESTORING")) {
                    // Written by PS5 Backport GUI 0.3.5: the folder holds a mix of files.
                    row.status = kRestoreNeeded;
                    row.tone = QStringLiteral("warn");
                    row.checked = false;
                    row.detail = FW_TR("An earlier apply, undo or restore of this folder did not finish. Restore its originals first "
                                       "(Backups & support).");
                } else if (!game.appliedRecord.isEmpty()) {
                    row.status = FW_TR_NOOP("Backport applied");
                    row.tone = QStringLiteral("info");
                    row.checked = false;
                    row.detail = FW_TR("applied %1; restore originals from Backups & support")
                                     .arg(game.appliedRecord.value(QStringLiteral("applied_at")).toString());
                } else if (game.alreadyBackported && row.result.isEmpty()) {
                    row.status = FW_TR_NOOP("Already backported");
                    row.tone = QStringLiteral("warn");
                    row.checked = false;
                    row.detail = FW_TR("this folder already contains backport fakelibs; use an unmodified game folder");
                }
                self->m_model->append(row);
                self->updateLibraryState();
            });
        }
        QMetaObject::invokeMethod(qApp, [self, gen, count] {
            if (self)
                self->onScanFinished(gen, count);
        });
    });
}

void BackportPage::onScanFinished(quint64 gen, int count)
{
    if (gen != m_scanGen)
        return;
    // Only the scan ends here: a run that was started meanwhile goes on.
    setScanning(false);
    setScanText(FW_TR("Last scan %1").arg(QTime::currentTime().toString(QStringLiteral("HH:mm"))));
    if (!m_settings.scanRoots.isEmpty())
        log(QStringLiteral("INFO"), count == 1 ? QStringLiteral("Found 1 game folder") : QStringLiteral("Found %1 game folders").arg(count));
    if (m_proxy->sortColumn() >= 0)
        m_proxy->sort(m_proxy->sortColumn(), m_proxy->sortOrder());
    markSdkLimits();
    updateButtons();
    updateLibraryState();
    updateStats();
    syncLibraryStatus();
    if (!m_selectKey.isEmpty())
        QTimer::singleShot(0, this, &BackportPage::selectRequested);
    if (m_repairStage == RepairStage::Rescanning)
        QTimer::singleShot(0, this, &BackportPage::repairBackport); // the restored folder is read again first
}

void BackportPage::markSdkLimits()
{
    if (m_demo)
        return;
    const int target = targetSdk();
    bool changed = false;
    for (auto& r : m_model->rows()) {
        const bool flagged = r.status == kNeedsSdk;
        if (!flagged && !(r.status == QLatin1String("Ready") && r.tone == QLatin1String("idle")))
            continue; // applied, already backported, running, or showing a result
        const auto top = bp::sdkCeiling(r.game.sdk, target, sdkRaiseAllowed());
        if (!top) {
            if (flagged) {
                r.status = QStringLiteral("Ready");
                r.tone = QStringLiteral("idle");
                r.detail.clear();
                r.statusArg = 0;
                changed = true;
            }
            continue;
        }
        r.status = kNeedsSdk;
        r.statusArg = *top;
        r.tone = QStringLiteral("warn");
        r.detail = *top > 4 ? FW_TR("Target SDK %1 is higher than this game's own SDK %2. Choose Target SDK %3 or lower.")
                                  .arg(target)
                                  .arg(r.game.sdk)
                                  .arg(*top)
                            : FW_TR("Target SDK %1 is higher than this game's own SDK %2. Target SDK 4 is the only build for this game.")
                                  .arg(target)
                                  .arg(r.game.sdk);
        changed = true;
    }
    if (changed) {
        m_model->allChanged();
        fitStatusColumn();
    }
}

// The Library marks the games that carry a backport: it hears here what the
// scan and the runs found for the folders both pages know.
void BackportPage::syncLibraryStatus()
{
    if (m_demo || m_library.games().empty() || m_model->rows().empty())
        return;
    QHash<QString, bool> backported;
    for (const auto& r : m_model->rows())
        backported.insert(r.game.key, r.game.alreadyBackported || !r.game.appliedRecord.isEmpty());
    std::vector<LibraryGame> games = m_library.games();
    bool changed = false;
    // Stored in English (library.json keeps it across languages); the Library
    // shows it through i18n::translate().
    const QString mark = FW_TR_NOOP("Backported");
    for (LibraryGame& g : games) {
        const auto it = backported.constFind(bp::normKey(g.info.folder));
        if (it == backported.constEnd())
            continue;
        const QString status = it.value() ? mark : (g.status == mark ? QString() : g.status);
        if (status != g.status) {
            g.status = status;
            changed = true;
        }
    }
    if (changed)
        m_library.setGames(std::move(games));
}

void BackportPage::editScanLocations()
{
    auto* s = new Sheet(window(), FW_TR("Scan locations"), Sheet::Icon::None, size::dialogWide);
    s->addText(FW_TR("Folders that are scanned for games (subfolders included). Removing one does not delete anything."));
    auto* list = new QListWidget(s);
    list->setAccessibleName(FW_TR("Scan locations"));
    list->setMinimumHeight(200);
    auto fill = [this, list] {
        list->clear();
        for (const QString& r : m_settings.scanRoots)
            list->addItem(QFileInfo(r).isDir() || bp::isPackagePath(r) ? r : FW_TR("%1   (not found)").arg(r));
        for (int i = 0; i < list->count(); ++i)
            list->item(i)->setData(Qt::UserRole, m_settings.scanRoots.value(i));
    };
    fill();
    s->body()->addWidget(list);
    auto* row = new QWidget(s);
    auto* rh = hbox(row, space::sm);
    auto* add = button(FW_TR("Add folder\u2026"), ButtonVariant::Secondary, QStringLiteral("folder_plus"), row);
    auto* remove = button(FW_TR("Remove selected"), ButtonVariant::Secondary, QStringLiteral("trash"), row);
    rh->addWidget(add);
    rh->addWidget(remove);
    rh->addStretch(1);
    s->body()->addWidget(row);
    bool changed = false;
    connect(add, &QPushButton::clicked, s, [this, s, fill, &changed] {
        const QString d = QFileDialog::getExistingDirectory(s, QString());
        if (d.isEmpty())
            return;
        const QString abs = QDir::toNativeSeparators(QFileInfo(d).absoluteFilePath());
        if (reloadSettings())
            changed = true;
        for (const QString& r : m_settings.scanRoots)
            if (bp::normKey(r) == bp::normKey(abs)) {
                fill();
                return;
            }
        m_settings.scanRoots << abs;
        log(QStringLiteral("INFO"), QStringLiteral("Scan location added: %1").arg(abs));
        persistSettings(bp::ScanRootsKey);
        changed = true;
        fill();
    });
    connect(remove, &QPushButton::clicked, s, [this, list, fill, &changed] {
        auto* it = list->currentItem();
        if (!it)
            return;
        const QString root = it->data(Qt::UserRole).toString();
        if (reloadSettings())
            changed = true;
        if (m_settings.scanRoots.removeAll(root) > 0) {
            log(QStringLiteral("INFO"), QStringLiteral("Scan location removed: %1").arg(root));
            persistSettings(bp::ScanRootsKey);
            changed = true;
        }
        fill();
    });
    s->addButton(FW_TR("Close"), Sheet::Role::Safe);
    s->addButton(FW_TR("Close and rescan"), Sheet::Role::Primary);
    const int r = s->exec();
    updateButtons();
    if (r == 1 || changed)
        rescan();
}

void BackportPage::clearList()
{
    if (!isIdle())
        return;
    // The question guards the scan locations as much as the rows: an empty
    // list (a scan that just started, a drive that is not connected) still has
    // locations to lose.
    if (m_model->rowCount() == 0 && m_settings.scanRoots.isEmpty())
        return;
    QPointer<BackportPage> self(this);
    if (!Sheet::confirm(window(), FW_TR("Clear the game list?"),
                        FW_TR("Clear the game list and forget all scan locations?\nNothing is deleted from disk."),
                        FW_TR("Keep"), FW_TR("Clear list"), true, Sheet::Icon::Warning))
        return;
    if (!self || !isIdle())
        return;
    // A scan still in flight would report to a list that no longer exists.
    ++m_scanGen;
    if (m_scanCancel)
        m_scanCancel->store(true);
    if (isScanning()) {
        setScanning(false);
        setScanText({});
    }
    reloadSettings(bp::ScanRootsKey);
    m_settings.scanRoots.clear();
    persistSettings(bp::ScanRootsKey);
    m_rowMemory.clear();
    m_model->clear();
    updateButtons();
    updateLibraryState();
    updateStats();
    log(QStringLiteral("INFO"), QStringLiteral("Game list cleared"));
}

// ---- Start Backport ---------------------------------------------------------------------------

void BackportPage::startOrCancel()
{
    if (isRunning()) {
        requestCancel();
        return;
    }
    startRun(checkedKeys());
}

// The keyboard shortcut only ever starts: a second press out of impatience
// must not abort a run that takes hours (Cancel is the button's job).
void BackportPage::primaryAction()
{
    if (isIdle())
        startRun(checkedKeys());
}

void BackportPage::startRun(const QStringList& keysIn)
{
    if (isPreflight())
        return; // this very run is still checking its destinations
    if (!idleForNewWork() || !engineUsable() || !standaloneEngineIdle(true))
        return;
    if (isScanning()) { // the games found so far would run and the ones still to come would not
        Sheet::message(window(), QStringLiteral("Backport"),
                       FW_TR("The game folders are still being scanned. Start when the scan has finished."));
        return;
    }
    if (keysIn.isEmpty()) {
        Sheet::message(window(), QStringLiteral("Backport"), FW_TR("Select at least one game in the Game library."));
        return;
    }
    QStringList keys;
    int skipped = 0;
    for (const QString& k : keysIn) {
        const BackportRow* r = m_model->rowByKey(k);
        if (!r)
            continue;
        if (!r->game.appliedRecord.isEmpty() || r->game.alreadyBackported) {
            ++skipped;
            continue;
        }
        keys << k;
    }
    if (skipped)
        log(QStringLiteral("WARN"), skipped == 1 ? QStringLiteral("1 selected folder already carries backport files and is skipped")
                                                 : QStringLiteral("%1 selected folders already carry backport files and are skipped").arg(skipped));
    if (keys.isEmpty()) {
        Sheet::message(window(), QStringLiteral("Backport"),
                       FW_TR("The selected folders already contain backport files. Use unmodified game folders, or restore their "
                                      "originals first (Backups & support)."));
        return;
    }
    QPointer<BackportPage> self(this);
    keys = shownOrAll(keys);
    if (!self || !isIdle())
        return;
    if (keys.isEmpty()) {
        log(QStringLiteral("INFO"), QStringLiteral("Run not started: the search hides ticked games"));
        return;
    }
    // Your console's firmware, when it is set, against what is about to be built.
    if (const QString both = bp::consolefw::proNote(m_settings.consoleFw, m_proBuild->isChecked()); !both.isEmpty())
        log(QStringLiteral("WARN"), both);
    if (const QString no = bp::consolefw::startWarning(targetSdk(), m_settings.consoleFw, engineHasTest8Tools() ? m_extra.sdks : QList<int>());
        !no.isEmpty()) {
        log(QStringLiteral("WARN"), no);
        const bool go = Sheet::confirm(window(), QStringLiteral("Backport"),
                                       no + QStringLiteral("\n\n") + FW_TR("Build anyway (for another console)?"), FW_TR("No"),
                                       FW_TR("Build anyway"), false, Sheet::Icon::Warning, {}, nullptr, Qt::PlainText);
        if (!self)
            return;
        if (!go || !isIdle()) {
            log(QStringLiteral("INFO"), QStringLiteral("Run not started: the build would not load on your console"));
            return;
        }
    }
    saveDestinations();
    // From here to beginRun() the page is in Preflight: the checks run on a
    // pool thread and may take a while, and nothing else may start meanwhile.
    if (!setRunState(RunState::Preflight))
        return;
    setState(FW_TR("Checking game folders and destinations…"), Tone::Info);
    m_runOutputDir = m_settings.outputDir;
    m_runBackupDir = m_settings.backupDir;
    m_abortPreflight = false;
    m_dumpsSeen.clear();
    startChecks(keys);
}

void BackportPage::preflightDone(const bp::Preflight& pf, const QStringList& keys, const QStringList& dirs)
{
    if (!isPreflight())
        return;
    // A repair's backport that does not start here (an error, a question
    // answered No, the app closing) ends the repair.
    QPointer<BackportPage> guarded(this);
    const auto repairGuard = qScopeGuard([guarded] {
        if (guarded && guarded->m_repairStage == RepairStage::Backporting && guarded->isIdle())
            guarded->endRepair(QStringLiteral("backport"), QStringLiteral("failed"), FW_TR_NOOP("The backport did not start: see the Backport tab."));
    });
    showEngineState();
    // The app is closing (cancelAndWait): no question, no run.
    if (m_abortPreflight) {
        m_abortPreflight = false;
        setRunState(RunState::Idle);
        log(QStringLiteral("WARN"), QStringLiteral("Run not started: the app is closing"));
        return;
    }
    // The questions below run their own event loops; the page stays in
    // Preflight under them and may be gone when one returns.
    QPointer<BackportPage> self(this);
    if (!pf.errors.isEmpty()) {
        setRunState(RunState::Idle);
        for (const QString& e : pf.errors)
            log(QStringLiteral("ERROR"), e);
        QStringList shown = pf.errors.mid(0, 10);
        if (pf.errors.size() > shown.size())
            shown << FW_TR("… and %1 more (see Activity)").arg(pf.errors.size() - shown.size());
        Sheet::message(window(), FW_TR("The run cannot start"),
                       FW_TR("The run cannot start:\n\n• %1").arg(shown.join(QStringLiteral("\n• "))), Sheet::Icon::Error);
        return;
    }
    if (!pf.warnings.isEmpty()) {
        for (const QString& w : pf.warnings)
            log(QStringLiteral("WARN"), w);
        const bool go = Sheet::confirm(window(), FW_TR("Continue anyway?"), pf.warnings.join(u'\n') + QStringLiteral("\n\n") + FW_TR("Continue anyway?"),
                                       FW_TR("No"), FW_TR("Continue"), false, Sheet::Icon::Warning);
        if (!self)
            return;
        if (!go) {
            setRunState(RunState::Idle);
            return;
        }
    }
    // A game package is never applied to: there is no folder to change.
    QStringList folders;
    for (const QString& d : dirs)
        if (!bp::isPackagePath(d))
            folders << d;
    if (m_apply->isChecked() && folders.size() < dirs.size())
        log(QStringLiteral("INFO"), QStringLiteral("Apply does not apply to game packages (.pkg): their backport is the ZIP")
                                        + (m_settings.updatePkg ? QStringLiteral(" and the update package") : QString()));
    // A repair's backport was confirmed in the repair's own sheet.
    if (m_apply->isChecked() && !folders.isEmpty() && m_repairStage != RepairStage::Backporting) {
        QStringList shown;
        for (int i = 0; i < folders.size() && i < 12; ++i)
            shown << QStringLiteral("• %1").arg(folders[i]);
        if (folders.size() > 12)
            shown << FW_TR("• … and %1 more").arg(folders.size() - 12);
        QString text = FW_TR("These game folders will be changed after each backport is built and verified:\n\n%1\n\n"
                                      "Before anything is written, the original of every file that will be replaced is copied to its "
                                      "own folder under:\n%2\nand verified. Only backport files are written into the game folders; "
                                      "nothing else in them is touched.")
                           .arg(shown.join(u'\n'), m_runBackupDir);
        if (m_proBuild->isChecked())
            text += QStringLiteral("\n\n")
                + FW_TR("PS5 Pro console is ON: games that declare PS5 Pro support get Pro-only files (eboot.bin, and for "
                        "games with PSSR a different libScePsml.sprx). Apply only to games you play on a PS5 Pro with "
                        "firmware 9.00 or later; a base PS5 should use the normal backport.");
        if (m_offline->isChecked() && engineHasOfflineMode())
            text += QStringLiteral("\n\n")
                + FW_TR("Offline mode is ON: where it applies, the game is told the network is down, so its online features stay "
                        "off on every firmware.");
        text += QStringLiteral("\n\n") + FW_TR("Apply to these game folders?");
        const bool go = Sheet::confirm(window(), FW_TR("Apply backport to game folders"), text, FW_TR("No"),
                                       FW_TR("Apply"), true, Sheet::Icon::Warning);
        if (!self)
            return;
        if (!go) {
            setRunState(RunState::Idle);
            log(QStringLiteral("INFO"), QStringLiteral("Run not started: apply was not confirmed"));
            return;
        }
    }
    beginRun(keys);
}

void BackportPage::beginRun(const QStringList& keys)
{
    // Closing began while a question of the check was open.
    if (m_abortPreflight) {
        m_abortPreflight = false;
        if (isPreflight())
            setRunState(RunState::Idle);
        log(QStringLiteral("WARN"), QStringLiteral("Run not started: the app is closing"));
        return;
    }
    if (!enterRunning(Kind::Backport)) {
        if (isPreflight())
            setRunState(RunState::Idle);
        return;
    }
    m_runOptions = {{QStringLiteral("apply"), m_apply->isChecked()},
                    {QStringLiteral("zip"), true},
                    {QStringLiteral("target_sdk"), targetSdk()},
                    {QStringLiteral("pro_fix"), m_proFix->isChecked()},
                    {QStringLiteral("pssr2"), m_proBuild->isChecked()}};
    // As in PS5 Backport GUI 0.3.5: only when ticked, so a job without it
    // builds exactly as before.
    const bool offline = m_offline->isChecked() && engineHasOfflineMode();
    if (offline)
        m_runOptions.insert(QStringLiteral("offline_mode"), true);
    // 0.3.5-test6 and later, the same rule: only when allowed, so a job
    // without the key is refused above the game's own SDK as before.
    if (sdkRaiseAllowed())
        m_runOptions.insert(QStringLiteral("allow_sdk_raise"), true);
    // 0.3.6: the worker makes the update package for a package source only.
    if (engineHasImportCheck() && m_settings.updatePkg)
        for (const QString& k : keys)
            if (const BackportRow* r = m_model->rowByKey(k); r && r->game.isPackage) {
                m_runOptions.insert(QStringLiteral("update_pkg"), true);
                break;
            }
    m_buildAtRisk = false; // "don't ask again" holds for one run
    m_gameTimes.clear();
    // The extra builds are the window's: each is a job of its own after the
    // game's backport, so the backport job never sees them.
    m_runExtra = engineHasTest8Tools() ? m_extra : ExtraBuilds{};
    m_extraQueue.clear();
    m_inExtra = false;
    m_runKeys = keys;
    m_runIndex = 0;
    for (const QString& k : keys)
        if (auto* r = m_model->rowByKey(k)) {
            r->status = FW_TR_NOOP("Queued");
            r->tone = QStringLiteral("muted");
            r->detail.clear();
            r->pct = 0;
        }
    m_model->allChanged();
    m_bar->setState(ProgressBar::State::Determinate);
    m_bar->setFraction(0);
    m_percent->setText(QStringLiteral("0%"));
    updateButtons();
    setState(FW_TR("Running"), Tone::Info);
    QString msg = QStringLiteral("Starting %1: SDK %2 (FW %2.00+)").arg(counted(keys.size(), QStringLiteral("game"), QStringLiteral("games"))).arg(targetSdk());
    if (m_proFix->isChecked())
        msg += QStringLiteral(", PS5 Pro GPU fix");
    if (m_proBuild->isChecked())
        msg += QStringLiteral(", PS5 Pro console (Pro only)");
    if (offline)
        msg += QStringLiteral(", Offline mode (skip PSN sign-in)");
    if (sdkRaiseAllowed())
        msg += QStringLiteral(", Target SDK above a game's own SDK allowed (experimental)");
    if (m_apply->isChecked())
        msg += QStringLiteral(", apply to game folders");
    for (const QString& p : extraParts(m_runExtra))
        msg += QStringLiteral(", ") + p;
    log(QStringLiteral("INFO"), msg);
    m_lastOutputRoot = m_runOutputDir;
    runNext();
}

void BackportPage::requestCancel()
{
    if (m_runState != RunState::Running)
        return;
    setRunState(RunState::Cancelling);
    setState(FW_TR("Cancelling\u2026"), Tone::Warn);
    log(QStringLiteral("WARN"), QStringLiteral("Cancelling: stopping at the next safe point"));
    closeQuestion(); // a worker that waits for an answer hears "cancel"
    if (m_dumpCancel)
        m_dumpCancel->store(true);
    if (m_worker)
        m_worker->cancel();
}

void BackportPage::runNext()
{
    const int total = m_kind == Kind::Backport ? int(m_runKeys.size()) : int(m_items.size());
    // The standalone program, started during the run, would share the engine's
    // work folder with the next job (each job clears it): the rest of the run
    // stops, as after a cancel. A restore has one job and was checked.
    if (m_runIndex > 0 && m_runIndex < total && m_runState == RunState::Running && m_kind != Kind::Restore
        && bp::foreignEngineRunning()) {
        log(QStringLiteral("WARN"), QStringLiteral("Run stopped: PS5 Backport GUI was started meanwhile"));
        emit toastRequested(Tone::Warn, FW_TR("Run stopped"),
                            FW_TR("PS5 Backport GUI was started during the run. Close it, then start the remaining games again."));
        setRunState(RunState::Cancelling);
    }
    if (m_runIndex >= total || (isCancelling() && m_kind != Kind::Backport)) {
        if (m_kind == Kind::Backport)
            runFinished();
        else
            batchFinished();
        return;
    }
    QJsonObject job;
    if (m_kind == Kind::Backport) {
        const QString key = m_runKeys[m_runIndex];
        BackportRow* r = m_model->rowByKey(key);
        if (isCancelling()) {
            for (int i = m_runIndex; i < total; ++i)
                if (auto* rr = m_model->rowByKey(m_runKeys[i])) {
                    rr->status = FW_TR_NOOP("Cancelled");
                    rr->tone = QStringLiteral("warn");
                    rr->detail = FW_TR("not started");
                }
            m_model->allChanged();
            runFinished();
            return;
        }
        if (!r) {
            ++m_runIndex;
            runNext();
            return;
        }
        m_runRowKey = key;
        r->status = FW_TR_NOOP("Processing");
        r->tone = QStringLiteral("busy");
        m_model->rowChanged(key);
        const QString left = batchLeft(m_gameTimes, total - m_runIndex);
        m_current->setFullText(FW_TR("Processing: %1 (%2)  \u2014  game %3 of %4").arg(nameOr(*r), idOr(*r, FW_TR("no PPSA"))).arg(m_runIndex + 1).arg(total)
                               + (left.isEmpty() ? QString() : QStringLiteral("  \u00b7  ") + left));
        m_gameClock.start();
        m_questionMs = 0;
        job = {{QStringLiteral("cmd"), QStringLiteral("backport")},
               {QStringLiteral("game"), QJsonObject{{QStringLiteral("path"), r->game.path},
                                                     {QStringLiteral("title_id"), r->game.titleId},
                                                     {QStringLiteral("title"), r->game.title},
                                                     {QStringLiteral("version"), r->game.version},
                                                     {QStringLiteral("sdk"), r->game.sdk},
                                                     {QStringLiteral("fw"), r->game.fw}}},
               {QStringLiteral("output_root"), m_runOutputDir},
               {QStringLiteral("backup_root"), m_runBackupDir},
               {QStringLiteral("options"), m_runOptions}};
        if (engineHasImportCheck()) {
            if (r->game.isPackage)
                job.insert(QStringLiteral("fpkg_cli"), fpkgCliToUse(m_settings.fpkgCli));
            // The worker asks before it patches a game the import check marks
            // as at risk, unless the user's console has every function.
            if (!m_buildAtRisk) {
                job.insert(QStringLiteral("ask_import_risk"), true);
                if (!m_settings.consoleFw.isEmpty())
                    job.insert(QStringLiteral("console_fw"), m_settings.consoleFw);
            }
        }
    } else {
        const Item& it = m_items[size_t(m_runIndex)];
        job = it.job;
        m_runRowKey = it.rowKey;
        static const QHash<int, QString> kinds = {{int(Kind::Sdk), FW_TR_NOOP("SDK %1 build")},
                                                  {int(Kind::ProBuild), FW_TR_NOOP("PS5 Pro build")},
                                                  {int(Kind::Fakelib), FW_TR_NOOP("Switch AMPR / PlayGo")},
                                                  {int(Kind::Dlc), FW_TR_NOOP("Add DLC")},
                                                  {int(Kind::Restore), FW_TR_NOOP("Restore")},
                                                  {int(Kind::Explain), FW_TR_NOOP("Explain a console crash")},
                                                  {int(Kind::SmPlus), FW_TR_NOOP("ShadowMountPlus package")},
                                                  {int(Kind::Check), FW_TR_NOOP("Import check")}};
        QString kind = i18n::translate(kinds.value(int(m_kind)));
        if (m_kind == Kind::Sdk)
            kind = kind.arg(m_sdkPair);
        m_current->setFullText(FW_TR("%1: %2  \u2014  %3 of %4").arg(kind, it.name).arg(m_runIndex + 1).arg(total));
        if (auto* r = m_model->rowByKey(it.rowKey)) {
            m_rowSavedStatus = r->status;
            m_rowSavedTone = r->tone;
            m_rowSavedDetail = r->detail;
        }
    }
    startWorker(job);
}

void BackportPage::startWorker(const QJsonObject& job)
{
    if (m_worker && m_worker->isRunning())
        return; // one worker at a time; its end continues the run
    m_lastLabel.clear();
    auto* w = new bp::Worker(this);
    m_worker = w;
    connect(w, &bp::Worker::progress, this, &BackportPage::onProgress);
    connect(w, &bp::Worker::question, this, [this, w](const QJsonObject& ev) { onQuestion(w, ev); });
    connect(w, &bp::Worker::finished, this, [this, w](const QJsonObject& r) {
        w->deleteLater();
        onFinished(r);
    });
    QString err;
    if (!w->start(job, &err)) {
        w->deleteLater();
        onFinished({{QStringLiteral("status"), QStringLiteral("FAILED")}, {QStringLiteral("headline"), err}});
        return;
    }
}

void BackportPage::onProgress(const QJsonObject& ev)
{
    const QString stage = ev.value(QStringLiteral("stage")).toString();
    QString label = ev.value(QStringLiteral("label")).toString();
    if (label.isEmpty())
        label = stage;
    const QString detail = ev.value(QStringLiteral("detail")).toString();
    const int pct = ev.value(QStringLiteral("pct")).toInt();
    const int total = m_kind == Kind::Backport ? int(m_runKeys.size()) : int(m_items.size());
    if (auto* r = m_model->rowByKey(m_runRowKey)) {
        r->pct = pct;
        r->status = label.isEmpty() ? FW_TR_NOOP("Processing") : label;
        r->tone = QStringLiteral("busy");
        m_model->rowChanged(m_runRowKey);
    }
    const double frac = total > 0 ? (m_runIndex + pct / 100.0) / total : 0;
    m_bar->setFraction(frac);
    m_percent->setText(QStringLiteral("%1%").arg(int(frac * 100)));
    m_stage->setFullText(label + QStringLiteral("\u2026"));
    QString who;
    if (const BackportRow* r = m_model->rowByKey(m_runRowKey))
        who = r->game.titleId.isEmpty() ? r->game.title : r->game.titleId;
    else if (m_runIndex < int(m_items.size()) && m_kind != Kind::Backport)
        who = m_items[size_t(m_runIndex)].name;
    if (label != m_lastLabel) {
        m_lastLabel = label;
        log(QStringLiteral("INFO"), who.isEmpty() ? label : QStringLiteral("%1: %2").arg(who, label));
    }
    if (!detail.isEmpty() && stage != QLatin1String("PLAN")) {
        static const QRegularExpression perItem(QStringLiteral("\\d+/\\d+|^Backing up \\d|^Re-checking|^Applying \\d"));
        const bool box = (stage == QLatin1String("EXPORT") || stage == QLatin1String("BACKUP") || stage == QLatin1String("APPLY")
                          || stage == QLatin1String("SDK5"))
            && !perItem.match(detail).hasMatch();
        log(QStringLiteral("INFO"), QStringLiteral("    ") + detail, box);
    }
    updateStats();
    emit statusContextChanged();
}

void BackportPage::onFinished(const QJsonObject& result)
{
    m_worker.clear();
    closeQuestion(); // the worker ended while it was open: nobody hears the answer
    const QString trace = result.value(QStringLiteral("trace")).toString();
    const QString err = trace.isEmpty() ? result.value(QStringLiteral("stderr")).toString() : trace;
    if (!err.isEmpty())
        log(QStringLiteral("ERROR"), err.right(600), false);
    if (m_kind == Kind::Backport) {
        if (m_inExtra) {
            extraBuildFinished(result);
            return;
        }
        if (auto* r = m_model->rowByKey(m_runRowKey))
            rowResult(*r, result);
        // What a build takes, for the time left (without the user's thinking time).
        if (const QString st = result.value(QStringLiteral("status")).toString();
            m_gameClock.isValid() && (st == QLatin1String("DONE") || st == QLatin1String("PARTIAL") || st == QLatin1String("NO_CHANGE")))
            m_gameTimes << std::max<qint64>(1000, m_gameClock.elapsed() - m_questionMs);
        if (beginExtraBuilds(result))
            return; // the game's extra builds first
        ++m_runIndex;
        runNext();
        return;
    }
    if (auto* r = m_model->rowByKey(m_runRowKey)) {
        r->status = m_rowSavedStatus;
        r->tone = m_rowSavedTone;
        r->detail = m_rowSavedDetail;
        r->pct = 0;
        const QString status = result.value(QStringLiteral("status")).toString();
        // An explanation, a check and a ShadowMountPlus copy change nothing of the game's build.
        if (status == QLatin1String("DONE") && m_kind != Kind::Explain && m_kind != Kind::SmPlus
            && m_kind != Kind::Check) {
            const char* mergeKey = m_kind == Kind::Sdk        ? "sdk_rebuild"
                                   : m_kind == Kind::ProBuild ? "pssr2_test"
                                   : m_kind == Kind::Dlc      ? "dlc"
                                                              : "fakelib_swap";
            if (m_kind != Kind::Restore)
                r->result.insert(QLatin1String(mergeKey), result);
        }
        m_model->rowChanged(m_runRowKey);
    }
    m_batchResults.emplace_back(m_items[size_t(m_runIndex)], result);
    ++m_runIndex;
    runNext();
}

QList<QPair<QString, QString>> BackportPage::newerEngineDetails(const QJsonObject& r)
{
    QList<QPair<QString, QString>> out;
    auto strings = [](const QJsonValue& v) {
        QStringList s;
        for (const QJsonValue& e : v.toArray())
            s << (e.isString() ? e.toString() : QString::fromUtf8(QJsonDocument(e.toObject()).toJson(QJsonDocument::Compact)));
        return s;
    };
    // System functions without a replacement on some firmware this build
    // loads on (a game that calls one stops with PRX_NOT_RESOLVED_FUNCTION).
    const QJsonArray mf = r.value(QStringLiteral("engine")).toObject().value(QStringLiteral("missing_functions")).toArray();
    if (!mf.isEmpty()) {
        QStringList lines;
        constexpr int kShown = 20;
        for (int i = 0; i < mf.size() && i < kShown; ++i) {
            const QJsonObject m = mf.at(i).toObject();
            QString name = m.value(QStringLiteral("name")).toString();
            if (name.isEmpty())
                name = m.value(QStringLiteral("nid")).toString();
            const QString lib = m.value(QStringLiteral("library")).toString();
            QString range;
            if (m.contains(QStringLiteral("unknown_from")))
                range = m.value(QStringLiteral("unknown_until")).toString().isEmpty()
                    ? QStringLiteral("not known for FW %1 and later").arg(m.value(QStringLiteral("unknown_from")).toString())
                    : QStringLiteral("not known for FW %1 up to %2")
                          .arg(m.value(QStringLiteral("unknown_from")).toString(), m.value(QStringLiteral("unknown_until")).toString());
            else
                range = QStringLiteral("missing on FW %1 to %2")
                            .arg(m.value(QStringLiteral("missing_from")).toString(), m.value(QStringLiteral("missing_to")).toString());
            lines << (lib.isEmpty() ? QStringLiteral("%1: %2").arg(name, range) : QStringLiteral("%1 (%2): %3").arg(name, lib, range));
        }
        if (mf.size() > kShown)
            lines << QStringLiteral("… and %1 more").arg(mf.size() - kShown);
        out.append({FW_TR_NOOP("Functions without a replacement"), lines.join(u'\n')});
    }
    const QJsonObject om = r.value(QStringLiteral("offline_mode")).toObject();
    if (om.value(QStringLiteral("requested")).toBool()) {
        QString note = om.value(QStringLiteral("note")).toString();
        if (note.isEmpty())
            note = om.value(QStringLiteral("applied")).toBool() ? QStringLiteral("applied") : QStringLiteral("not applied");
        out.append({FW_TR_NOOP("Offline mode"), note});
    }
    for (const auto& [key, label] : {std::pair{"no_sdk_field_note", FW_TR_NOOP("Libraries without an SDK field")},
                                     std::pair{"sdk_ceiling_note", FW_TR_NOOP("Target SDK check")}}) {
        const QString note = r.value(QLatin1String(key)).toString();
        if (!note.isEmpty())
            out.append({label, note});
    }
    // A Target SDK above the game's own SDK, built because the option allowed
    // it (0.3.5-test6 and later: backport and sdk jobs, {own, target}).
    const QJsonObject raised = r.value(QStringLiteral("sdk_raised_above_own")).toObject();
    if (raised.contains(QStringLiteral("target"))) {
        const int n = raised.value(QStringLiteral("target")).toInt();
        QString own = raised.value(QStringLiteral("own")).toString();
        if (own.isEmpty())
            own = QStringLiteral("(unknown)");
        out.append({FW_TR_NOOP("Target SDK above the game's own"),
                    QStringLiteral("SDK %1 (the game's own SDK %2): every executable is labelled SDK %1, so the build loads on "
                                   "FW %1.00 and later only. Not tested on a console.")
                        .arg(n)
                        .arg(own)});
    }
    // A proven title package (0.3.5-test5 title_recipes: GTA VI) used in place
    // of the engine's build, or the engine's note why it was not.
    const QJsonObject recipe = r.value(QStringLiteral("title_recipe")).toObject();
    if (recipe.value(QStringLiteral("used")).toBool()) {
        QStringList parts;
        const QString label = recipe.value(QStringLiteral("label")).toString(), fw = recipe.value(QStringLiteral("firmware")).toString();
        parts << (fw.isEmpty() ? label : QStringLiteral("%1 (%2)").arg(label, fw));
        if (const QString ev = recipe.value(QStringLiteral("evidence")).toString(); !ev.isEmpty())
            parts << ev;
        out.append({FW_TR_NOOP("Proven title package"), parts.join(QStringLiteral(". "))});
    } else if (const QString note = recipe.value(QStringLiteral("note")).toString(); !note.isEmpty()) {
        out.append({FW_TR_NOOP("Proven title package"), note});
    }
    // A restore (0.3.5-test4 worker.restore): the engine's own sentence about
    // what it left, otherwise the files it names.
    if (const QString notes = r.value(QStringLiteral("notes")).toString(); !notes.isEmpty()) {
        out.append({FW_TR_NOOP("Left as they are by the restore"), notes});
    } else {
        QStringList left;
        for (const char* key : {"left_in_place", "kept_newer_files", "derived_kept"})
            left << strings(r.value(QLatin1String(key)));
        if (!left.isEmpty())
            out.append({FW_TR_NOOP("Left as they are by the restore"), left.join(u'\n')});
    }
    if (const QStringList dirs = strings(r.value(QStringLiteral("leftover_dirs"))); !dirs.isEmpty())
        out.append({FW_TR_NOOP("Run folders that could not be removed"), dirs.join(u'\n')}); // of a failed or cancelled export
    return out;
}

void BackportPage::rowResult(BackportRow& row, const QJsonObject& r)
{
    const QString status = r.value(QStringLiteral("status")).toString();
    QString text, tone, level;
    if (status == QLatin1String("DONE")) {
        text = FW_TR_NOOP("Done");
        tone = QStringLiteral("good");
        level = QStringLiteral("OK");
    } else if (status == QLatin1String("PARTIAL")) {
        text = FW_TR_NOOP("Partial");
        tone = QStringLiteral("warn");
        level = QStringLiteral("WARN");
    } else if (skippedByUser(r)) { // the user's own choice at the import check question
        text = FW_TR_NOOP("Skipped");
        tone = QStringLiteral("warn");
        level = QStringLiteral("INFO");
    } else if (status == QLatin1String("CANCELLED")) {
        text = FW_TR_NOOP("Cancelled");
        tone = QStringLiteral("warn");
        level = QStringLiteral("WARN");
    } else if (status == QLatin1String("NO_CHANGE")) {
        text = FW_TR_NOOP("No change needed");
        tone = QStringLiteral("info");
        level = QStringLiteral("INFO");
    } else {
        text = FW_TR_NOOP("Failed");
        tone = QStringLiteral("bad");
        level = QStringLiteral("ERROR");
    }
    const QString headline = r.value(QStringLiteral("headline")).toString();
    const bool built = status == QLatin1String("DONE") || status == QLatin1String("PARTIAL");
    // Shown on the row too, not only in the log: a build that is not a plain
    // success is amber, never green.
    QString detail = headline;
    const auto seen = bp::importcheck::seenInResult(r, m_settings.consoleFw);
    if (seen && !seen->text.isEmpty())
        detail += QStringLiteral("  ·  ⚠ ") + seen->text;
    const QJsonObject dump = r.value(QStringLiteral("dump")).toObject();
    const qsizetype leftOut = dump.value(QStringLiteral("unconverted")).toArray().size();
    const bool maybeIncomplete = built && bp::consolefw::json::truthy(dump.value(QStringLiteral("incomplete")));
    if (maybeIncomplete) {
        const qsizetype n = dump.value(QStringLiteral("possible_modules")).toArray().size()
            + dump.value(QStringLiteral("not_executable")).toArray().size();
        detail += QStringLiteral("  ·  ⚠ ")
            + (n == 1 ? FW_TR("may be incomplete: 1 module file not converted") : FW_TR("may be incomplete: %1 module files not converted").arg(n));
    } else if (built && leftOut > 0) {
        detail += QStringLiteral("  ·  ⚠ ") + (leftOut == 1 ? FW_TR("1 data file left out") : FW_TR("%1 data files left out").arg(leftOut));
    }
    if (maybeIncomplete || (seen && seen->ask && status == QLatin1String("DONE"))) {
        tone = QStringLiteral("warn");
        if (level == QLatin1String("OK"))
            level = QStringLiteral("WARN");
    }
    row.dumpStop = false;
    row.status = text;
    row.tone = tone;
    row.detail = detail;
    row.result = r;
    row.pct = 0;
    m_model->rowChanged(row.game.key);
    const QString took = clockText(r.value(QStringLiteral("duration_s")));
    log(level, QStringLiteral("%1 (%2): %3 \u2014 %4").arg(nameOr(row), idOr(row), text, detail)
                   + (took.isEmpty() ? QString() : QStringLiteral(" (took %1)").arg(took)));
    const QJsonObject sdk = r.value(QStringLiteral("sdk_change")).toObject();
    if (sdk.value(QStringLiteral("applied")).toBool()) {
        const int n = sdk.value(QStringLiteral("target")).toInt();
        log(QStringLiteral("INFO"), QStringLiteral("    SDK %1 build: loads on firmware %1.00 and later only").arg(n));
    }
    const QJsonObject band = r.value(QStringLiteral("engine")).toObject().value(QStringLiteral("target_band")).toObject();
    if (band.contains(QStringLiteral("target_fw"))) {
        const QJsonArray na = band.value(QStringLiteral("not_applied")).toArray();
        QStringList names;
        for (const QJsonValue& v : na)
            names << v.toString();
        const QString what = names.isEmpty() ? QStringLiteral("every fix still applies there")
                                             : QStringLiteral("%1 FW4-only fix(es) left out: %2").arg(names.size()).arg(names.join(QStringLiteral(", ")));
        log(QStringLiteral("INFO"), (QStringLiteral("    FW %1+ band: ").arg(band.value(QStringLiteral("target_fw")).toString()) + what).left(600));
    }
    const QJsonObject stages = r.value(QStringLiteral("stages")).toObject();
    for (auto it = stages.begin(); it != stages.end(); ++it) {
        const QJsonObject st = it.value().toObject();
        const QString s = st.value(QStringLiteral("state")).toString();
        const QString why = st.value(QStringLiteral("detail")).toString();
        // Not when it only repeats the line above (a skipped game).
        if ((s == QLatin1String("FAILED") || s == QLatin1String("CANCELLED")) && !skippedByUser(r) && why != headline)
            log(s == QLatin1String("FAILED") ? QStringLiteral("ERROR") : QStringLiteral("WARN"),
                (QStringLiteral("    %1: %2").arg(stepName(it.key()), why)).left(600));
    }
    const QJsonObject pro = r.value(QStringLiteral("pro_fix")).toObject();
    if (pro.value(QStringLiteral("requested")).toBool()) {
        QStringList fam;
        for (const QJsonValue& v : pro.value(QStringLiteral("families")).toArray())
            fam << v.toString();
        log(QStringLiteral("INFO"), QStringLiteral("    PS5 Pro GPU fix: %1").arg(fam.isEmpty() ? QStringLiteral("already present") : fam.join(QStringLiteral(", "))));
    }
    // The import report of the finished package.
    const QJsonObject imports = r.value(QStringLiteral("engine")).toObject().value(QStringLiteral("import_check")).toObject();
    const bool perFirmware = built && bp::consolefw::json::truthy(imports.value(QStringLiteral("from_matrix")));
    if (perFirmware)
        log(seen && seen->level == QLatin1String("ok") ? QStringLiteral("INFO") : QStringLiteral("WARN"),
            QStringLiteral("    ") + imports.value(QStringLiteral("summary")).toString());
    if (seen && engineHasImportCheck()) {
        if (seen->verdict == QLatin1String(bp::importcheck::kNotChecked))
            log(QStringLiteral("WARN"), QStringLiteral("    Import check: not made for this build, so it is not known whether every function "
                                                       "the game imports exists on the firmware it is for."));
        else if (seen->level != QLatin1String("ok") && !perFirmware)
            log(QStringLiteral("WARN"), QStringLiteral("    Import check: %1.").arg(seen->text));
    }
    if (dump.contains(QStringLiteral("note")))
        log(QStringLiteral("INFO"), (QStringLiteral("    ") + dump.value(QStringLiteral("note")).toString()).left(600));
    if (dump.contains(QStringLiteral("sdk_note")))
        log(QStringLiteral("WARN"), (QStringLiteral("    ") + dump.value(QStringLiteral("sdk_note")).toString()).left(600));
    // The other notes of the engine's dump profile, as the standalone window
    // logs them: an own SDK below 4 labelled higher, a file only in the dump's
    // decrypted/ folder, another backport tool's backups in the game folder.
    // From 0.3.6: files the build could not convert, which may leave it incomplete.
    for (const auto& [key, noteLevel] : {std::pair{"sdk_raise_note", "INFO"}, std::pair{"incomplete_note", "WARN"},
                                         std::pair{"unconverted_note", "WARN"}, std::pair{"data_note", "INFO"},
                                         std::pair{"decrypted_note", "INFO"}, std::pair{"other_tool_note", "INFO"}})
        if (const QString note = dump.value(QLatin1String(key)).toString(); !note.isEmpty())
            log(QLatin1String(noteLevel), (QStringLiteral("    ") + note).left(900));
    const QJsonObject pssr2 = r.value(QStringLiteral("pssr2")).toObject();
    if (pssr2.value(QStringLiteral("applied")).toBool())
        log(QStringLiteral("INFO"), QStringLiteral("    PS5 Pro build: PS5 Pro FW 9.00+ only; %1").arg(modeNote(pssr2)));
    else if (pssr2.value(QStringLiteral("requested")).toBool())
        log(QStringLiteral("WARN"), (QStringLiteral("    PS5 Pro build not made: ") + pssr2.value(QStringLiteral("reason")).toString()).left(600));
    const QString zip = r.value(QStringLiteral("zip")).toObject().value(QStringLiteral("path")).toString();
    const QString ozip = r.value(QStringLiteral("originals_zip")).toObject().value(QStringLiteral("path")).toString();
    for (const auto& [label, note] : newerEngineDetails(r)) {
        if (perFirmware && label == QLatin1String("Functions without a replacement"))
            continue; // the import report says the same, and where
        for (const QString& line : note.split(u'\n'))
            log(QStringLiteral("INFO"), (QStringLiteral("    %1: %2").arg(label, line)).left(600));
    }
    if (!zip.isEmpty()) {
        log(QStringLiteral("OK"), QStringLiteral("    Backport ZIP: %1").arg(zip));
        // The dump's own fakelib files the ZIP holds besides the backport files.
        if (const QString carried = r.value(QStringLiteral("zip")).toObject().value(QStringLiteral("carried_note")).toString(); !carried.isEmpty())
            log(QStringLiteral("INFO"), (QStringLiteral("    ") + carried).left(600));
    }
    if (!ozip.isEmpty())
        log(QStringLiteral("OK"), QStringLiteral("    Originals ZIP: %1").arg(ozip));
    if (r.contains(QStringLiteral("output_dir")))
        log(QStringLiteral("INFO"), QStringLiteral("    Run details: %1").arg(r.value(QStringLiteral("output_dir")).toString()), false);
    if (status != QLatin1String("DONE") && status != QLatin1String("NO_CHANGE") && r.contains(QStringLiteral("log_dir")))
        log(QStringLiteral("INFO"), QStringLiteral("    Full log: %1 (Export logs collects it)").arg(r.value(QStringLiteral("log_dir")).toString()));
    updateStats();
}

void BackportPage::runFinished()
{
    const bool cancelled = isCancelling();
    setRunState(RunState::Idle);
    m_worker.clear();
    if (!cancelled) {
        m_bar->setFraction(1);
        m_percent->setText(QStringLiteral("100%"));
    }
    m_current->setFullText(cancelled ? FW_TR("Run cancelled") : FW_TR("Run complete"));
    m_stage->setFullText({});
    updateButtons();
    showEngineState();
    int done = 0, applied = 0, zips = 0, extraFailed = 0, unsure = 0;
    QHash<QString, int> count;
    QStringList failedNotes, riskLines;
    int risks = 0;
    bool anyRetry = false;
    QString ledgerProblem;
    const QJsonArray ledger = mayReadSharedFiles() ? bp::readLedger(&ledgerProblem) : QJsonArray();
    if (!ledgerProblem.isEmpty()) // the rows keep the records they had
        log(QStringLiteral("WARN"), ledgerProblem);
    for (auto& r : m_model->rows()) {
        if (!m_runKeys.contains(r.game.key))
            continue;
        ++count[r.status];
        if (r.status == QLatin1String("Done"))
            ++done;
        const bool wasApplied = r.result.value(QStringLiteral("stages")).toObject().value(QStringLiteral("apply")).toObject()
                                    .value(QStringLiteral("state")).toString() == QLatin1String("DONE");
        if (wasApplied)
            ++applied;
        else if (!r.result.value(QStringLiteral("zip")).toObject().value(QStringLiteral("path")).toString().isEmpty())
            ++zips;
        for (const QJsonValue& v : r.result.value(QStringLiteral("extra_builds")).toArray()) {
            const QString st = v.toObject().value(QStringLiteral("status")).toString();
            extraFailed += st != QLatin1String("DONE") && st != QLatin1String("SKIPPED") && st != QLatin1String("CANCELLED");
        }
        unsure += r.status == QLatin1String("Done")
            && bp::consolefw::json::truthy(r.result.value(QStringLiteral("dump")).toObject().value(QStringLiteral("incomplete")));
        // A build that imports a function some firmware lacks: named at the end.
        const QJsonObject imports = r.result.value(QStringLiteral("engine")).toObject().value(QStringLiteral("import_check")).toObject();
        if (const QString st = r.result.value(QStringLiteral("status")).toString();
            (st == QLatin1String("DONE") || st == QLatin1String("PARTIAL"))
            && imports.value(QStringLiteral("verdict")).toString() == QLatin1String(bp::importcheck::kAtRisk) && ++risks <= 12) {
            const QJsonObject hint = imports.value(QStringLiteral("sdk_hint")).toObject();
            const int n = hint.value(QStringLiteral("sdk")).toInt();
            QString what;
            if (n && hint.value(QStringLiteral("possible")).toBool())
                what = QStringLiteral("; a Target SDK %1 build has every function (FW %1.00 and later only): set Target SDK to %1, then "
                                      "right-click the game > Rebuild its backport ZIP with SDK %1")
                           .arg(n);
            else if (n)
                what = QStringLiteral("; firmware %1.00 and later has every function, but the game's own SDK is %2, so no such build can be made")
                           .arg(n)
                           .arg(hint.value(QStringLiteral("own")).toVariant().toString());
            const QString here = m_settings.consoleFw.isEmpty()
                ? QString()
                : bp::consolefw::at(imports, m_settings.consoleFw).value(QStringLiteral("text")).toString();
            riskLines << (QStringLiteral("    %1 (%2): %3").arg(nameOr(r), idOr(r), bp::importcheck::shortStatus(imports)) + what
                          + (here.isEmpty() ? QString() : QStringLiteral(". ") + here))
                             .left(700);
        }
        if (r.status == QLatin1String("Failed") || r.status == QLatin1String("Partial")) {
            if (!r.result.isEmpty())
                failedNotes << QStringLiteral("%1: %2").arg(r.game.titleId.isEmpty() ? r.game.title : r.game.titleId, r.detail).left(200);
        }
        if (ledgerProblem.isEmpty())
            r.game.appliedRecord = bp::activeLedgerRecord(r.game.path, ledger);
    }
    syncLibraryStatus();
    for (const auto& r : m_model->rows())
        anyRetry = anyRetry || r.status == QLatin1String("Failed") || r.status == QLatin1String("Partial") || r.status == QLatin1String("Cancelled");
    m_retry->setEnabled(anyRetry);
    m_openOutput->setEnabled(!m_lastOutputRoot.isEmpty() && QFileInfo(m_lastOutputRoot).isDir());
    // "Run finished: 3 done · 1 skipped"
    QStringList parts{QStringLiteral("%1 done").arg(done)};
    for (const char* state : {"No change needed", "Failed", "Partial", "Cancelled", "Skipped"})
        if (const int n = count.value(QLatin1String(state)))
            parts << QStringLiteral("%1 %2").arg(n).arg(QString::fromLatin1(state).toLower());
    if (extraFailed)
        parts << counted(extraFailed, QStringLiteral("extra build failed"), QStringLiteral("extra builds failed"));
    if (unsure)
        parts << QStringLiteral("%1 may be incomplete").arg(unsure);
    const bool good = done + count.value(QStringLiteral("No change needed")) > 0;
    const bool plain = !cancelled && !extraFailed && !unsure && !count.value(QStringLiteral("Failed")) && !count.value(QStringLiteral("Partial"));
    log(plain ? QStringLiteral("OK") : QStringLiteral("WARN"),
        QStringLiteral("Run %1: %2").arg(cancelled ? QStringLiteral("cancelled") : QStringLiteral("finished"), parts.join(QStringLiteral(" · ")))
            + (good ? QStringLiteral(". Builds are verified offline only; test them on a console.") : QString()));
    if (zips > 0)
        log(QStringLiteral("INFO"), kNextCopy);
    if (applied > 0)
        log(QStringLiteral("INFO"), kNextApplied);
    if (risks > 0) {
        log(QStringLiteral("WARN"), QStringLiteral("%1 import a function that some firmware lacks, with no replacement. The game stops with "
                                                   "PRX_NOT_RESOLVED_FUNCTION there only if it calls it, so test those builds on the lowest "
                                                   "firmware first:")
                                        .arg(counted(risks, QStringLiteral("build"), QStringLiteral("builds"))));
        for (const QString& line : riskLines)
            log(QStringLiteral("INFO"), line);
        if (risks > riskLines.size())
            log(QStringLiteral("INFO"), QStringLiteral("    and %1 more (right-click a game > Show its import report)").arg(risks - riskLines.size()));
    }
    updateStats();
    emit toastRequested(cancelled ? Tone::Warn : (failedNotes.isEmpty() ? Tone::Ok : Tone::Warn),
                        cancelled ? FW_TR("Backport cancelled") : FW_TR("Backport finished"),
                        FW_TR("%1 done. Test the result on a console.").arg(done));
    if (!failedNotes.isEmpty() && !cancelled) {
        if (Sheet::confirm(window(), FW_TR("Some games did not complete"),
                           (failedNotes.size() == 1 ? FW_TR("1 game failed or was only partly done.")
                                                    : FW_TR("%1 games failed or were only partly done.").arg(failedNotes.size()))
                               + QStringLiteral("\n\n") + FW_TR("Save a ZIP with the full logs to send with your report?"),
                           FW_TR("No"), FW_TR("Save logs ZIP"), false, Sheet::Icon::Warning))
            exportLogs(QStringLiteral("after run: ") + failedNotes.join(QStringLiteral("; ")), true);
    }
    if (m_repairStage == RepairStage::Backporting && m_runKeys.contains(m_repairKey)) {
        const BackportRow* r = m_model->rowByKey(m_repairKey);
        const QString status = r ? r->status : QString();
        const tools::DumpRepairPlan plan = repair::planOf(m_repair);
        if (status == QLatin1String("Done"))
            endRepair(QStringLiteral("backport"), QStringLiteral("done"),
                      FW_TR_NOOP("Backported for firmware %1.xx (an SDK %2 build) and applied to the game folder."),
                      {QString::number(plan.firmware), QString::number(plan.targetSdk)});
        else if (status == QLatin1String("No change needed"))
            endRepair(QStringLiteral("backport"), QStringLiteral("done"), FW_TR_NOOP("The engine found nothing to change: %1"), {r->detail});
        else if (cancelled || status == QLatin1String("Cancelled"))
            endRepair(QStringLiteral("backport"), QStringLiteral("cancelled"),
                      FW_TR_NOOP("The backport was cancelled. The game folder is as the last finished step left it."));
        else
            endRepair(QStringLiteral("backport"), QStringLiteral("failed"), FW_TR_NOOP("The backport did not complete (%1): %2"),
                      {status, r ? r->detail : QString()});
        return;
    }
    // Last, after every other question: a worker that stopped while it applied
    // left its game folder partly changed. The restore is offered now, not only
    // at the next start. This run's own worker has ended, so its journal needs
    // no quiet time.
    if (!mayReadSharedFiles())
        return;
    for (const QJsonObject& undone : bp::unfinishedApplies(0)) {
        const BackportRow* r = m_model->rowByKey(bp::normKey(undone.value(QStringLiteral("game_dir")).toString()));
        if (!r || !m_runKeys.contains(r->game.key))
            continue;
        log(QStringLiteral("ERROR"), QStringLiteral("The backport worker stopped while it was writing to %1, so the folder is only partly "
                                                    "changed. Restore its original files.")
                                         .arg(QDir::toNativeSeparators(r->game.path)));
        offerRestore(undone);
        break;
    }
}

// ---- dump repair (#26) ----------------------------------------------------------------------

void BackportPage::repairSelected()
{
    if (m_repairStage != RepairStage::Selecting)
        return;
    const tools::DumpRepairPlan plan = repair::planOf(m_repair);
    if (!plan.restore) {
        repairBackport();
        return;
    }
    m_repairStage = RepairStage::Restoring;
    runRestore(plan.backupRun);
    // Refused (the engine, PS5 Backport GUI running) before anything started.
    if (m_repairStage == RepairStage::Restoring && !isRunning())
        endRepair(QStringLiteral("restore"), QStringLiteral("failed"), FW_TR_NOOP("The restore did not start: see the Backport tab."));
}

void BackportPage::repairBackport()
{
    if (m_repairStage != RepairStage::Selecting && m_repairStage != RepairStage::Rescanning)
        return;
    const tools::DumpRepairPlan plan = repair::planOf(m_repair);
    if (!plan.backport) {
        endRepair({}, {}, {});
        return;
    }
    if (!m_model->rowByKey(m_repairKey)) {
        endRepair(QStringLiteral("backport"), QStringLiteral("failed"), FW_TR_NOOP("The Backport tab did not list the game folder %1."),
                  {QDir::toNativeSeparators(plan.gameFolder)});
        return;
    }
    m_repairStage = RepairStage::Backporting;
    // The repair's options, on the page, so the run shows what it builds:
    // its Target SDK, applied to the game folder, the rest as the sheet had them.
    const QJsonObject o = m_repair.value(QStringLiteral("options")).toObject();
    if (const int i = m_sdk->findData(plan.targetSdk); i >= 0)
        m_sdk->setCurrentIndex(i);
    m_apply->setChecked(true);
    m_proFix->setChecked(o.value(QStringLiteral("proFix")).toBool());
    m_proBuild->setChecked(o.value(QStringLiteral("proBuild")).toBool());
    m_offline->setChecked(o.value(QStringLiteral("offline")).toBool());
    startRun({m_repairKey});
    if (m_repairStage == RepairStage::Backporting && isIdle())
        endRepair(QStringLiteral("backport"), QStringLiteral("failed"), FW_TR_NOOP("The backport did not start: see the Backport tab."));
}

void BackportPage::endRepair(const QString& step, const QString& status, const QString& tr, const QStringList& args)
{
    if (m_repairStage == RepairStage::None)
        return;
    QJsonObject state = m_repair;
    m_repair = {};
    m_repairStage = RepairStage::None;
    m_repairKey.clear();
    if (!step.isEmpty()) {
        repair::addStep(state, step, status, tr, args);
        const QJsonArray steps = state.value(QStringLiteral("steps")).toArray();
        log(status == QLatin1String("done") ? QStringLiteral("OK") : QStringLiteral("WARN"),
            QStringLiteral("Repair: %1").arg(repair::stepText(steps.last().toObject(), false)));
    }
    if (status == QLatin1String("cancelled")) {
        AppContext* ctx = &m_ctx;
        emit toastActionRequested(Tone::Warn, FW_TR("Repair cancelled"), FW_TR("The dump is as the last finished step left it."),
                                  FW_TR("Check again"), [ctx, state] { (void)repair::checkAgain(*ctx, state); });
        return;
    }
    log(QStringLiteral("INFO"), QStringLiteral("Repair: checking the dump again"));
    if (auto r = repair::checkAgain(m_ctx, state); !r.ok())
        emit toastRequested(Tone::Err, FW_TR("The dump was not checked again"), r.error().message);
}

void BackportPage::retryFailed()
{
    if (!isIdle())
        return;
    QStringList keys;
    for (auto& r : m_model->rows()) {
        r.checked = r.status == QLatin1String("Failed") || r.status == QLatin1String("Partial") || r.status == QLatin1String("Cancelled");
        if (r.checked)
            keys << r.game.key;
    }
    m_model->allChanged();
    startRun(keys);
}

// ---- row-menu jobs ------------------------------------------------------------------------------

void BackportPage::startBatch(Kind kind, std::vector<Item> items)
{
    if (items.empty())
        return;
    // Asked again here: a file dialog or the library sheet may have been open
    // for a while since the action was chosen (a restore checks on its own).
    if (kind != Kind::Restore && !standaloneEngineIdle())
        return;
    if (!enterRunning(kind))
        return;
    m_items = std::move(items);
    m_batchResults.clear();
    m_runIndex = 0;
    m_runKeys.clear();
    m_bar->setState(ProgressBar::State::Determinate);
    m_bar->setFraction(0);
    m_percent->setText(QStringLiteral("0%"));
    updateButtons();
    switch (kind) {
    case Kind::Sdk:
        setState(FW_TR("Building SDK %1 versions\u2026").arg(m_sdkPair), Tone::Info);
        log(QStringLiteral("INFO"), QStringLiteral("Rebuild with SDK %1: %2").arg(m_sdkPair).arg(counted(qsizetype(m_items.size()), QStringLiteral("backport ZIP"), QStringLiteral("backport ZIPs"))));
        break;
    case Kind::ProBuild:
        setState(FW_TR("Building PS5 Pro builds\u2026"), Tone::Info);
        log(QStringLiteral("INFO"), QStringLiteral("PS5 Pro build: %1").arg(counted(qsizetype(m_items.size()), QStringLiteral("backport"), QStringLiteral("backports"))));
        break;
    case Kind::Fakelib:
        setState(FW_TR("Switching AMPR / PlayGo\u2026"), Tone::Info);
        break;
    case Kind::Dlc:
        setState(FW_TR("Adding DLC\u2026"), Tone::Info);
        break;
    case Kind::Restore:
        setState(FW_TR("Restoring original files\u2026"), Tone::Info);
        break;
    case Kind::Explain:
        setState(FW_TR("Explaining a console crash\u2026"), Tone::Info);
        break;
    case Kind::SmPlus:
        setState(FW_TR("Making ShadowMountPlus packages\u2026"), Tone::Info);
        log(QStringLiteral("INFO"), QStringLiteral("ShadowMountPlus 1.7 package: %1").arg(counted(qsizetype(m_items.size()), QStringLiteral("backport ZIP"), QStringLiteral("backport ZIPs"))));
        break;
    case Kind::Check:
        setState(FW_TR("Checking imports…"), Tone::Info);
        break;
    case Kind::Backport:
    case Kind::DumpCheck: // has no worker: checkDumps()
        break;
    }
    runNext();
}

void BackportPage::batchFinished()
{
    const Kind kind = m_kind;
    const bool cancelled = isCancelling() && kind != Kind::Restore;
    setRunState(RunState::Idle);
    m_kind = Kind::Backport;
    updateButtons();
    showEngineState();
    m_stage->setFullText({});
    if (kind == Kind::Explain && !m_explainTemp.isEmpty()) {
        QFile::remove(m_explainTemp); // the PS5 connect kernel log, written for the worker
        m_explainTemp.clear();
    }
    if (kind == Kind::Check) {
        if (!cancelled) {
            m_bar->setFraction(1);
            m_percent->setText(QStringLiteral("100%"));
        }
        importChecksDone(cancelled);
        return;
    }
    if (cancelled) {
        static const QHash<int, QString> what = {{int(Kind::Sdk), QStringLiteral("SDK rebuild")},
                                                 {int(Kind::ProBuild), QStringLiteral("PS5 Pro build")},
                                                 {int(Kind::Fakelib), QStringLiteral("AMPR / PlayGo switch")},
                                                 {int(Kind::Dlc), QStringLiteral("Adding DLC")},
                                                 {int(Kind::Explain), QStringLiteral("Explain a console crash")},
                                                 {int(Kind::SmPlus), QStringLiteral("ShadowMountPlus package")}};
        // What the page shows: one whole sentence per kind (the log above keeps the English).
        static const QHash<int, QString> cancelledText = {{int(Kind::Sdk), FW_TR_NOOP("SDK rebuild cancelled")},
                                                          {int(Kind::ProBuild), FW_TR_NOOP("PS5 Pro build cancelled")},
                                                          {int(Kind::Fakelib), FW_TR_NOOP("AMPR / PlayGo switch cancelled")},
                                                          {int(Kind::Dlc), FW_TR_NOOP("Adding DLC cancelled")},
                                                          {int(Kind::Explain), FW_TR_NOOP("Explaining the crash cancelled")},
                                                          {int(Kind::SmPlus), FW_TR_NOOP("ShadowMountPlus package cancelled")}};
        int made = 0;
        for (const auto& [item, res] : m_batchResults)
            if (res.value(QStringLiteral("status")).toString() == QLatin1String("DONE")) {
                ++made;
                log(QStringLiteral("OK"), QStringLiteral("%1: %2").arg(item.name, res.value(QStringLiteral("headline")).toString()));
                log(QStringLiteral("OK"), QStringLiteral("    ZIP: %1").arg(res.value(QStringLiteral("output")).toString()));
            }
        const int left = int(m_items.size()) - made;
        const QString summary = QStringLiteral("%1 done, %2 not made").arg(made).arg(left);
        const QString shownCancelled = i18n::translate(cancelledText.value(int(kind)));
        m_current->setFullText(shownCancelled);
        log(QStringLiteral("WARN"), QStringLiteral("%1 cancelled: %2").arg(what.value(int(kind)), summary));
        emit toastRequested(Tone::Warn, shownCancelled, FW_TR("%1 done, %2 not made.").arg(made).arg(left));
        return;
    }
    m_bar->setFraction(m_batchResults.empty() ? 0 : 1);
    m_percent->setText(m_batchResults.empty() ? QStringLiteral("0%") : QStringLiteral("100%"));
    if (kind == Kind::Restore) {
        m_current->setFullText(FW_TR("Restore finished"));
        // A repair's restore: its result goes into the repair's account, no sheet of its own.
        const bool repairing = m_repairStage == RepairStage::Restoring;
        if (m_batchResults.empty()) {
            if (repairing)
                endRepair(QStringLiteral("restore"), QStringLiteral("failed"), FW_TR_NOOP("The restore did not start: see the Backport tab."));
            return;
        }
        const QJsonObject r = m_batchResults.front().second;
        const QString game = QDir::toNativeSeparators(r.value(QStringLiteral("game_dir")).toString());
        for (const auto& [label, note] : newerEngineDetails(r))
            for (const QString& line : note.split(u'\n'))
                log(QStringLiteral("INFO"), (QStringLiteral("    %1: %2").arg(label, line)).left(600));
        if (r.value(QStringLiteral("status")).toString() == QLatin1String("DONE")) {
            log(QStringLiteral("OK"), QStringLiteral("Originals restored in %1").arg(game));
            if (repairing) {
                repair::addStep(m_repair, QStringLiteral("restore"), QStringLiteral("done"), FW_TR_NOOP("Original files restored from %1."),
                                {repair::planOf(m_repair).backupRun});
                m_repairStage = RepairStage::Rescanning; // the backport follows the scan below
            } else {
                Sheet::message(window(), FW_TR("Originals restored"), FW_TR("The original files were restored in\n%1.").arg(game));
            }
        } else {
            QString why = r.value(QStringLiteral("headline")).toString();
            if (why.isEmpty()) {
                QStringList probs;
                for (const QJsonValue& v : r.value(QStringLiteral("problems")).toArray())
                    probs << v.toString();
                why = probs.join(QStringLiteral("; "));
            }
            log(QStringLiteral("ERROR"), QStringLiteral("Restore did not complete: %1").arg(why));
            if (repairing)
                endRepair(QStringLiteral("restore"), QStringLiteral("failed"), FW_TR_NOOP("The restore did not complete: %1"), {why});
            else
                Sheet::message(window(), FW_TR("Restore did not complete"), FW_TR("Restore did not complete:\n%1").arg(why), Sheet::Icon::Error);
        }
        rescan();
        return;
    }
    if (kind == Kind::Explain) {
        explainFinished(m_batchResults.empty() ? QJsonObject() : m_batchResults.front().second);
        return;
    }
    static const QHash<int, QString> doneLabel = {{int(Kind::Sdk), FW_TR_NOOP("SDK rebuild finished")},
                                                  {int(Kind::ProBuild), FW_TR_NOOP("PS5 Pro build finished")},
                                                  {int(Kind::Fakelib), FW_TR_NOOP("AMPR / PlayGo switch finished")},
                                                  {int(Kind::Dlc), FW_TR_NOOP("Adding DLC finished")},
                                                  {int(Kind::SmPlus), FW_TR_NOOP("ShadowMountPlus packages finished")}};
    m_current->setFullText(i18n::translate(doneLabel.value(int(kind))));
    QStringList lines;
    int ok = 0, failed = 0;
    for (const auto& [item, res] : m_batchResults) {
        const bool good = res.value(QStringLiteral("status")).toString() == QLatin1String("DONE");
        const QString headline = res.value(QStringLiteral("headline")).toString();
        const QString output = res.value(QStringLiteral("output")).toString();
        if (good) {
            ++ok;
            log(QStringLiteral("OK"), QStringLiteral("%1: %2").arg(item.name, headline));
            if (kind == Kind::ProBuild)
                log(QStringLiteral("OK"), QStringLiteral("    ZIP: %1  (%2)").arg(output, modeNote(res)));
            else
                log(QStringLiteral("OK"), QStringLiteral("    ZIP: %1").arg(output));
            if (kind == Kind::SmPlus && !res.value(QStringLiteral("folder")).toString().isEmpty()) // the folder the console wants (smplus result "folder")
                lines << FW_TR("\u2714 %1\n    folder: %2").arg(QFileInfo(output).fileName(), res.value(QStringLiteral("folder")).toString());
            else
                lines << QStringLiteral("\u2714 %1").arg(QFileInfo(output).fileName());
        } else {
            ++failed;
            log(QStringLiteral("ERROR"), QStringLiteral("%1: %2").arg(item.name, headline));
            if (res.contains(QStringLiteral("log_dir")))
                log(QStringLiteral("INFO"), QStringLiteral("    Full log: %1").arg(res.value(QStringLiteral("log_dir")).toString()));
            lines << QStringLiteral("\u2718 %1: %2").arg(item.name, headline.left(160));
        }
    }
    // A long batch is cut so the buttons stay on screen (the Activity log has every line).
    const int kShown = 14;
    QString text = lines.mid(0, kShown).join(u'\n');
    if (lines.size() > kShown)
        text += u'\n' + FW_TR("… and %1 more (see Activity)").arg(lines.size() - kShown);
    if (ok > 0) {
        if (kind == Kind::Sdk) {
            text += QStringLiteral("\n\n")
                + FW_TR("These builds need firmware %1.00 or later; keep the FW 4xx ZIP for older consoles.\n\n%2")
                      .arg(m_sdkPair) // what was asked for; a failed first item reports none
                      .arg(i18n::translate(kSdkRebuildCaveat));
            log(QStringLiteral("INFO"), kSdkRebuildCaveat);
        } else if (kind == Kind::ProBuild) {
            text += QStringLiteral("\n\n")
                + FW_TR("Install these only on a PS5 Pro with firmware 9.00 or later. Base PS5 consoles keep the normal backport.");
        } else if (kind == Kind::Dlc) {
            text += QStringLiteral("\n\n") + i18n::translate(kDlcAfter);
        } else if (kind == Kind::SmPlus) {
            text += QStringLiteral("\n\n") + FW_TR("Copy each folder to %1 on the console.").arg(kBackportsDir) + u' '
                + i18n::translate(kBackporkNote);
        } else {
            text += QStringLiteral("\n\n")
                + FW_TR("Test the result on the console. If the game still fails, try another library, or switch back by using "
                        "the source package again.");
        }
    }
    if (lines.isEmpty())
        return;
    const QString title = i18n::translate(doneLabel.value(int(kind)));
    if (failed > 0) {
        const QString note = kind == Kind::Sdk ? QStringLiteral("SDK rebuild failures")
                             : kind == Kind::ProBuild ? QStringLiteral("PS5 Pro build failures")
                             : kind == Kind::Dlc      ? QStringLiteral("Add DLC failures")
                             : kind == Kind::SmPlus   ? QStringLiteral("ShadowMountPlus package failures")
                                                      : QStringLiteral("AMPR / PlayGo switch failures");
        if (Sheet::confirm(window(), title, text + QStringLiteral("\n\n") + FW_TR("Save a ZIP with the full logs to send?"), FW_TR("No"),
                           FW_TR("Save logs ZIP"), false, Sheet::Icon::Warning))
            exportLogs(note, true);
    } else {
        Sheet::message(window(), title, text);
    }
}

QStringList BackportPage::chooseBackportFiles(const QString& question, const QString& fileTitle, bool* cancelled)
{
    *cancelled = false;
    auto* s = new Sheet(window(), FW_TR("Choose a backport"), Sheet::Icon::Info);
    s->addText(question);
    s->addButton(FW_TR("Cancel"), Sheet::Role::Safe);
    s->addButton(FW_TR("Choose a game folder\u2026"), Sheet::Role::Safe);
    s->addButton(FW_TR("Choose ZIP file(s)\u2026"), Sheet::Role::Primary);
    const int r = s->exec();
    if (r == 2) {
        const QStringList files = QFileDialog::getOpenFileNames(this, fileTitle, m_outField->path(),
                                                                FW_TR("Backport ZIP") + QStringLiteral(" (*.zip);;") + FW_TR("All files") + QStringLiteral(" (*)"));
        *cancelled = files.isEmpty();
        return files;
    }
    if (r == 1) {
        const QString d = QFileDialog::getExistingDirectory(this, FW_TR("Choose the backported game folder (it has a fakelib folder)"));
        *cancelled = d.isEmpty();
        return d.isEmpty() ? QStringList{} : QStringList{d};
    }
    *cancelled = true;
    return {};
}

QJsonObject BackportPage::sdkJob(int pair, const QString& zip, const QString& outputRoot, const BackportRow* ownRow, bool allowSdkRaise)
{
    QJsonObject job{{QStringLiteral("cmd"), QStringLiteral("sdk")},
                    {QStringLiteral("pair"), pair},
                    {QStringLiteral("package"), QDir::toNativeSeparators(zip)},
                    {QStringLiteral("output_root"), outputRoot.isEmpty() ? QDir::toNativeSeparators(QFileInfo(zip).absolutePath()) : outputRoot},
                    {QStringLiteral("title_id"), ownRow ? ownRow->game.titleId : QString()},
                    {QStringLiteral("title"), ownRow ? ownRow->game.title : QString()},
                    {QStringLiteral("version"), ownRow ? ownRow->game.version : QString()},
                    {QStringLiteral("source_sdk"), ownRow ? ownRow->game.sdk : QString()}};
    if (ownRow) {
        // PS5 Backport GUI 0.3.5 also rebuilds the executables that build
        // left unchanged, so the game is not left with mixed SDKs.
        job.insert(QStringLiteral("game_dir"), QDir::toNativeSeparators(ownRow->game.path));
        const QJsonValue unchanged = ownRow->result.value(QStringLiteral("unchanged_not_exported"));
        if (unchanged.isArray())
            job.insert(QStringLiteral("unchanged"), unchanged);
        const QJsonValue files = ownRow->result.value(QStringLiteral("source")).toObject().value(QStringLiteral("files_read_by_engine"));
        if (files.isObject())
            job.insert(QStringLiteral("source_files"), files);
    }
    if (allowSdkRaise) // the sdk job reads it at the top level (0.3.5-test6 and later)
        job.insert(QStringLiteral("allow_sdk_raise"), true);
    return job;
}

void BackportPage::rebuildWithSdk(const QStringList& keys)
{
    if (!idleForNewWork() || !engineUsable() || !standaloneEngineIdle())
        return;
    const int pair = targetSdk();
    if (pair < 5)
        return;
    m_sdkPair = pair;
    // param.json can state a lower SDK than eboot.bin is built for: eboot.bin
    // is read (whole, so on a pool thread) before a game is refused.
    QList<bp::Game> unread;
    for (const QString& k : keys)
        if (const BackportRow* r = m_model->rowByKey(k);
            r && !r->game.isPackage && bp::sdkCeiling(r->game.sdk, pair, sdkRaiseAllowed()) && bp::ebootCanRaise(r->game))
            unread << r->game;
    if (!unread.isEmpty()) {
        if (!setRunState(RunState::Preflight))
            return;
        setState(FW_TR("Reading eboot.bin…"), Tone::Info);
        m_abortPreflight = false;
        QPointer<BackportPage> self(this);
        (void)QtConcurrent::run([self, unread, keys]() mutable {
            for (bp::Game& g : unread)
                bp::liftSdkFromEboot(g);
            QMetaObject::invokeMethod(qApp, [self, unread, keys] {
                if (!self || !self->isPreflight())
                    return;
                for (const bp::Game& g : unread)
                    if (BackportRow* r = self->m_model->rowByKey(g.key)) {
                        const QJsonObject applied = r->game.appliedRecord;
                        r->game = g;
                        r->game.appliedRecord = applied;
                    }
                self->setRunState(RunState::Idle);
                self->showEngineState();
                self->markSdkLimits();
                self->m_model->allChanged();
                if (!std::exchange(self->m_abortPreflight, false))
                    self->rebuildWithSdk(keys);
            });
        });
        return;
    }
    std::vector<Item> items;
    QStringList aboveOwn;
    bool package = false, sdkBuild = false;
    for (const QString& k : keys) {
        const BackportRow* r = m_model->rowByKey(k);
        if (!r)
            continue;
        const QString zip = r->result.value(QStringLiteral("zip")).toObject().value(QStringLiteral("path")).toString();
        if (zip.isEmpty() || !QFileInfo(zip).isFile())
            continue;
        if (r->game.isPackage) {
            package = true;
            log(QStringLiteral("INFO"), QStringLiteral("%1: %2").arg(nameOr(*r), pkgSdkRebuild(pair)));
            continue;
        }
        if (isSdkBuildZip(zip)) { // the engine rebuilds FW 4xx ZIPs only
            sdkBuild = true;
            continue;
        }
        if (bp::sdkCeiling(r->game.sdk, pair, sdkRaiseAllowed())) {
            aboveOwn << nameOr(*r);
            continue; // the worker would refuse it at once
        }
        items.push_back({sdkJob(pair, zip, outputRoot(), r, sdkRaiseAllowed()), k, QFileInfo(zip).fileName()});
    }
    if (!aboveOwn.isEmpty()) {
        log(QStringLiteral("WARN"), QStringLiteral("Rebuild with SDK %1 skipped (above the game's own SDK): %2").arg(pair).arg(aboveOwn.join(QStringLiteral(", "))));
        if (items.empty()) {
            Sheet::message(window(), QStringLiteral("Backport"),
                           FW_TR("%1 of %2 ticked games cannot be built with Target SDK %3, because a build cannot be made for an SDK "
                                 "above the game's own.")
                                   .arg(aboveOwn.size())
                                   .arg(aboveOwn.size())
                                   .arg(pair)
                               + QStringLiteral("\n\n") + FW_TR("Choose a lower Target SDK, then start again."),
                           Sheet::Icon::Warning);
            return;
        }
    }
    if (items.empty() && package && !sdkBuild) {
        Sheet::message(window(), QStringLiteral("Backport"),
                       FW_TR("A game package has no game folder to take the unchanged executables from. Choose Target SDK %1 and start the "
                             "backport again: it builds every executable for SDK %1 from the package.")
                           .arg(pair));
        return;
    }
    if (items.empty()) {
        if (!keys.isEmpty()) {
            QPointer<BackportPage> self(this);
            Sheet::message(window(), QStringLiteral("Backport"),
                           sdkBuild ? FW_TR("Its backport ZIP is an SDK 5 or higher build already, and only a FW 4xx backport ZIP can be "
                                            "rebuilt. Choose the game's FW 4xx backport ZIP next.")
                                    : FW_TR("The selected games have no backport ZIP from this session yet. Run Start Backport first, or choose a "
                                          "backport ZIP next."));
            if (!self || !isIdle())
                return;
        }
        const QStringList files = QFileDialog::getOpenFileNames(this, FW_TR("Choose the FW 4xx backport ZIP(s) to rebuild with SDK %1").arg(pair),
                                                                m_outField->path(), FW_TR("Backport ZIP") + QStringLiteral(" (*.zip);;") + FW_TR("All files") + QStringLiteral(" (*)"));
        for (const QString& f : files)
            items.push_back({sdkJob(pair, f, outputRoot(), nullptr, sdkRaiseAllowed()), QString(), QFileInfo(f).fileName()});
    }
    startBatch(Kind::Sdk, std::move(items));
}

QJsonObject BackportPage::proBuildJob(const QString& src, const QString& outputRoot, const BackportRow* r, const QString& gameDir)
{
    return {{QStringLiteral("cmd"), QStringLiteral("pssr2")},
            {QStringLiteral("package"), QDir::toNativeSeparators(src)},
            {QStringLiteral("output_root"), outputRoot.isEmpty() ? QDir::toNativeSeparators(QFileInfo(src).absolutePath()) : outputRoot},
            {QStringLiteral("title_id"), r ? r->game.titleId : QString()},
            {QStringLiteral("title"), r ? r->game.title : QString()},
            {QStringLiteral("version"), r ? r->game.version : QString()},
            {QStringLiteral("game_dir"), gameDir}};
}

void BackportPage::makeProBuild(const QStringList& keys)
{
    if (!idleForNewWork() || !engineUsable() || !standaloneEngineIdle())
        return;
    std::vector<Item> items;
    auto item = [this](const QString& src, const QString& key, const BackportRow* r, const QString& gameDir) {
        return Item{proBuildJob(src, outputRoot(), r, gameDir), key, QFileInfo(src).fileName()};
    };
    for (const QString& k : keys) {
        const BackportRow* r = m_model->rowByKey(k);
        if (!r)
            continue;
        const QString zip = r->result.value(QStringLiteral("zip")).toObject().value(QStringLiteral("path")).toString();
        if (!zip.isEmpty() && QFileInfo(zip).isFile())
            items.push_back(item(zip, k, r, r->game.isPackage ? QString() : r->game.path));
        else if (QFileInfo(QDir(r->game.path).filePath(QStringLiteral("fakelib/libScePsml.sprx"))).isFile())
            items.push_back(item(r->game.path, k, r, r->game.path));
    }
    if (items.empty()) {
        if (!keys.isEmpty())
            Sheet::message(window(), QStringLiteral("Backport"),
                           FW_TR("This game has no backport ZIP from this session and its folder is not backported. Choose a backport ZIP or "
                                          "backported folder next."));
        bool cancelled = false;
        const QStringList files = chooseBackportFiles(FW_TR("Make the PS5 Pro build from backport ZIP file(s), or from a backported game folder?"),
                                                      FW_TR("Choose the backport ZIP(s) for a PS5 Pro build"), &cancelled);
        for (const QString& f : files)
            items.push_back(item(f, QString(), nullptr, QFileInfo(f).isDir() ? QDir::toNativeSeparators(f) : QString()));
    }
    startBatch(Kind::ProBuild, std::move(items));
}

void BackportPage::switchFakelib(const QStringList& keys)
{
    if (!idleForNewWork() || !engineUsable() || !standaloneEngineIdle())
        return;
    QStringList sources, rowKeys, gameDirs;
    for (const QString& k : keys) {
        const BackportRow* r = m_model->rowByKey(k);
        if (!r)
            continue;
        const QString zip = r->result.value(QStringLiteral("zip")).toObject().value(QStringLiteral("path")).toString();
        if (!zip.isEmpty() && QFileInfo(zip).isFile()) {
            sources << zip;
            rowKeys << k;
            gameDirs << (r->game.isPackage ? QString() : QDir::toNativeSeparators(r->game.path)); // the row's own ZIP: a restore can still undo it
        } else if (QFileInfo(QDir(r->game.path).filePath(QStringLiteral("fakelib/libSceAgc.sprx"))).isFile()) {
            sources << r->game.path;
            rowKeys << k;
            gameDirs << QString();
        }
    }
    if (sources.isEmpty()) {
        if (!keys.isEmpty())
            Sheet::message(window(), QStringLiteral("Backport"),
                           FW_TR("The ticked games have no backport ZIP from this session and their folders are not backported. Choose a "
                                          "backport ZIP or backported folder next."));
        bool cancelled = false;
        sources = chooseBackportFiles(FW_TR("Switch the libraries in backport ZIP file(s), or in a backported game folder?"),
                                      FW_TR("Choose the backport ZIP(s) whose AMPR / PlayGo to switch"), &cancelled);
        rowKeys = QStringList(sources.size(), QString());
        gameDirs = QStringList(sources.size(), QString());
        if (sources.isEmpty())
            return;
    }
    QStringList names;
    bool anyZip = false;
    for (const QString& s : sources) {
        names << QFileInfo(s).fileName();
        anyZip = anyZip || QFileInfo(s).isFile();
    }
    QJsonValue ampr, playgo;
    bool omit = false;
    if (!chooseFakelib(names, anyZip, &ampr, &playgo, &omit))
        return;
    QStringList what;
    if (!ampr.isNull())
        what << QStringLiteral("AMPR → %1").arg(ampr.toString());
    if (!playgo.isNull())
        what << QStringLiteral("PlayGo → %1").arg(playgo.toString());
    if (omit)
        what << QStringLiteral("leave out libSceAppContent.sprx");
    log(QStringLiteral("INFO"), QStringLiteral("Switch AMPR / PlayGo: %1; %2").arg(counted(sources.size(), QStringLiteral("backport"), QStringLiteral("backports")), what.join(QStringLiteral(", "))));
    std::vector<Item> items;
    for (int i = 0; i < sources.size(); ++i) {
        const QString src = QDir::toNativeSeparators(sources[i]);
        items.push_back({fakelibJob(src, outputRoot(), ampr, playgo, omit, gameDirs.value(i)), rowKeys.value(i), QFileInfo(src).fileName()});
    }
    startBatch(Kind::Fakelib, std::move(items));
}

QJsonObject BackportPage::fakelibJob(const QString& src, const QString& outputRoot, const QJsonValue& ampr, const QJsonValue& playgo,
                                     bool omitAppContent, const QString& gameDir)
{
    const QString source = QDir::toNativeSeparators(src);
    QJsonObject job{{QStringLiteral("cmd"), QStringLiteral("fakelib")},
                    {QStringLiteral("package"), source},
                    {QStringLiteral("output_root"), outputRoot.isEmpty() ? QDir::toNativeSeparators(QFileInfo(source).absolutePath()) : outputRoot},
                    {QStringLiteral("ampr"), ampr},
                    {QStringLiteral("playgo"), playgo},
                    {QStringLiteral("title_id"), QString()},
                    {QStringLiteral("title"), QString()},
                    {QStringLiteral("version"), QString()}};
    if (engineHasDlc()) {
        // PS5 Backport GUI 0.3.5-test5: a ZIP may leave the dump's own
        // libSceAppContent.sprx out (only when ticked), and the row's own ZIP
        // names its game folder, so a restore after the ZIP was copied over the
        // applied folder still knows the files.
        if (omitAppContent && QFileInfo(source).isFile())
            job.insert(QStringLiteral("omit_appcontent"), true);
        if (!gameDir.isEmpty() && QFileInfo(source).isFile())
            job.insert(QStringLiteral("game_dir"), QDir::toNativeSeparators(gameDir));
    }
    return job;
}

bool BackportPage::chooseFakelib(const QStringList& names, bool anyZip, QJsonValue* ampr, QJsonValue* playgo, bool* omitAppContent)
{
    *omitAppContent = false;
    auto* s = new Sheet(window(), FW_TR("Switch AMPR / PlayGo"), Sheet::Icon::None, 760);
    s->addText(FW_TR("Some dumps bring their own AMPR and PlayGo libraries, and a bad one stops the game right after launch (error "
                              "0xa0020104) or leaves it without content or audio. Pick a library that is known to work on other games; the "
                              "game's executables stay as they are. Test the result on the console: which library a game needs is only known "
                              "once it has run."));
    QString pkg = names.join(QStringLiteral(", "));
    if (pkg.size() > 240)
        pkg = pkg.left(240) + QStringLiteral("\u2026");
    auto* pk = label((names.size() > 1 ? FW_TR("Packages: %1") : FW_TR("Package: %1")).arg(pkg), TextStyle::Caption, color::fg_3, s);
    pk->setTextFormat(Qt::PlainText); // file names
    pk->setWordWrap(true);
    s->body()->addWidget(pk);
    struct Row {
        QString kind, name;
        QComboBox* combo = nullptr;
        QLabel* prov = nullptr;
        QString file;
    };
    Row rows[2] = {{QStringLiteral("ampr"), QStringLiteral("AMPR")}, {QStringLiteral("playgo"), QStringLiteral("PlayGo")}};
    for (Row& r : rows) {
        auto* w = new QWidget(s);
        auto* v = vbox(w, 4);
        auto* h = new QHBoxLayout;
        h->setSpacing(space::md);
        auto* l = label(r.name + u':', TextStyle::BodyStrong, color::fg_0, w);
        l->setFixedWidth(64);
        h->addWidget(l);
        r.combo = new QComboBox(w);
        r.combo->setAccessibleName(FW_TR("%1 library").arg(r.name));
        r.combo->addItem(FW_TR("Keep the %1 the package has").arg(r.name), QStringLiteral("keep"));
        for (const bp::Variant& var : bp::variants())
            if (var.kind == r.kind)
                r.combo->addItem(i18n::translate(var.label), var.id);
        r.combo->addItem(FW_TR("Choose a signed .sprx file\u2026"), QStringLiteral("file"));
        h->addWidget(r.combo, 1);
        v->addLayout(h);
        r.prov = label(FW_TR("The package's own %1 stays as it is.").arg(r.name), TextStyle::Caption, color::fg_3, w);
        r.prov->setTextFormat(Qt::PlainText); // may name a file the user chose
        r.prov->setWordWrap(true);
        r.prov->setContentsMargins(76, 0, 0, 0);
        v->addWidget(r.prov);
        s->body()->addWidget(w);
    }
    for (Row& r : rows) {
        Row* rp = &r;
        connect(r.combo, &QComboBox::currentIndexChanged, s, [this, rp, s](int) {
            const QString v = rp->combo->currentData().toString();
            if (v == QLatin1String("keep")) {
                rp->prov->setText(FW_TR("The package's own %1 stays as it is.").arg(rp->name));
            } else if (v == QLatin1String("file")) {
                const QString f = QFileDialog::getOpenFileName(s, FW_TR("Choose a signed %1 library (.sprx)").arg(rp->name), QString(),
                                                               FW_TR("PS5 library") + QStringLiteral(" (*.sprx);;") + FW_TR("All files") + QStringLiteral(" (*)"));
                if (f.isEmpty()) {
                    rp->combo->setCurrentIndex(0);
                    return;
                }
                const bp::UserLibrary u = bp::checkUserLibrary(f, rp->kind);
                if (!u.ok) {
                    Sheet::message(s, FW_TR("Switch AMPR / PlayGo"), u.error, Sheet::Icon::Warning);
                    rp->combo->setCurrentIndex(0);
                    return;
                }
                rp->file = QDir::toNativeSeparators(f);
                rp->prov->setText(QStringLiteral("%1: %2").arg(QFileInfo(f).fileName(), u.label));
            } else {
                for (const bp::Variant& var : bp::variants())
                    if (var.id == v)
                        rp->prov->setText(FW_TR("%1\nSource: %2. Licence: %3.").arg(i18n::translate(var.provenance), var.source, i18n::translate(var.licence)));
            }
        });
    }
    // GitHub #17 (0.3.5-test5): a ZIP can leave out the dump's own
    // libSceAppContent.sprx (default off; folders are not changed).
    QCheckBox* omit = nullptr;
    if (anyZip && engineHasDlc()) {
        omit = s->addCheckbox(FW_TR("Leave libSceAppContent.sprx out of the new ZIP"));
        omit->setToolTip(tip(kOmitAppContentTip));
        auto* note = label(FW_TR("A ZIP cannot delete a file: delete fakelib/libSceAppContent.sprx from the game's folder on the console too."),
                           TextStyle::Caption, color::fg_3, s);
        note->setWordWrap(true);
        note->setContentsMargins(28, 0, 0, 0);
        s->body()->addWidget(note);
    }
    auto* hint = new MessageRow(s);
    s->body()->addWidget(hint);
    s->addButton(FW_TR("Cancel"), Sheet::Role::Safe);
    QPushButton* make = s->addButton(FW_TR("Make the package"), Sheet::Role::Primary);
    auto value = [](const Row& row) -> QJsonValue {
        const QString v = row.combo->currentData().toString();
        if (v == QLatin1String("keep"))
            return QJsonValue(QJsonValue::Null);
        if (v == QLatin1String("file"))
            return row.file;
        return v;
    };
    // The button checks the choice before it closes the sheet: a sheet that
    // has closed is on its way out and cannot be shown or asked again.
    const Row* rowsPtr = rows;
    QObject::disconnect(make, &QPushButton::clicked, s, nullptr);
    connect(make, &QPushButton::clicked, s, [s, hint, rowsPtr, value, omit] {
        if (value(rowsPtr[0]).isNull() && value(rowsPtr[1]).isNull() && !(omit && omit->isChecked())) {
            hint->set(FW_TR("Choose an AMPR library, a PlayGo library, or both."), Tone::Warn);
            return;
        }
        s->close(1);
    });
    for (Row& r : rows)
        connect(r.combo, &QComboBox::currentIndexChanged, hint, [hint](int) { hint->clear(); });
    if (s->exec() != 1)
        return false;
    // The sheet is hidden but alive until control returns to the event loop.
    *ampr = value(rows[0]);
    *playgo = value(rows[1]);
    *omitAppContent = omit && omit->isChecked();
    return true;
}

// ---- Add DLC (PS5 Backport GUI 0.3.5-test5: gui.add_dlc, ask_dlc_choice, _dlc_thread) -----------

QJsonObject BackportPage::dlcJob(const QString& src, const QString& outputRoot, const DlcChoice& c, const QString& rowTitle,
                                 const QString& rowVersion)
{
    const QString source = QDir::toNativeSeparators(src);
    return {{QStringLiteral("cmd"), QStringLiteral("dlc")},
            {QStringLiteral("package"), source},
            {QStringLiteral("output_root"), outputRoot.isEmpty() ? QDir::toNativeSeparators(QFileInfo(source).absolutePath()) : outputRoot},
            {QStringLiteral("entries"), c.entries},
            {QStringLiteral("kept"), c.kept},
            {QStringLiteral("appcontent"), c.appcontent},
            {QStringLiteral("title_id"), c.titleId},
            {QStringLiteral("title"), c.title.isEmpty() ? rowTitle : c.title},
            {QStringLiteral("version"), rowVersion}};
}

void BackportPage::addDlc(const QStringList& keys)
{
    if (!engineHasDlc() || !idleForNewWork() || !engineUsable() || !standaloneEngineIdle())
        return;
    struct Source {
        QString path, rowKey, gamePath, titleId, title, version;
    };
    std::vector<Source> sources;
    for (const QString& k : keys) {
        const BackportRow* r = m_model->rowByKey(k);
        if (!r)
            continue;
        const QString zip = r->result.value(QStringLiteral("zip")).toObject().value(QStringLiteral("path")).toString();
        if (!zip.isEmpty() && QFileInfo(zip).isFile())
            sources.push_back({zip, k, r->game.isPackage ? QString() : r->game.path, r->game.titleId, r->game.title, r->game.version});
        else if (QFileInfo(QDir(r->game.path).filePath(QStringLiteral("fakelib/libSceAgc.sprx"))).isFile())
            sources.push_back({r->game.path, k, r->game.path, r->game.titleId, r->game.title, r->game.version}); // already backported
    }
    if (sources.empty()) {
        if (!keys.isEmpty()) {
            QPointer<BackportPage> self(this);
            Sheet::message(window(), QStringLiteral("Backport"),
                           (keys.size() == 1 ? FW_TR("This game has no backport ZIP from this session and its folder is not backported.")
                                             : FW_TR("None of the %1 ticked games has a backport ZIP from this session or a backported folder.")
                                                   .arg(keys.size()))
                               + u' ' + FW_TR("Choose a backport ZIP or backported folder next."));
            if (!self || !isIdle())
                return;
        }
        bool cancelled = false;
        const QStringList files = chooseBackportFiles(FW_TR("Add DLC to backport ZIP file(s), or to a backported game folder?"),
                                                      FW_TR("Choose the backport ZIP(s) to add DLC to"), &cancelled);
        for (const QString& f : files)
            sources.push_back({f, QString(), QFileInfo(f).isDir() ? f : QString(), QString(), QString(), QString()});
    }
    if (sources.empty())
        return;
    std::vector<Item> items;
    QStringList what;
    for (size_t i = 0; i < sources.size(); ++i) {
        const Source& s = sources[i];
        DlcChoice c;
        const int answer = askDlcChoice(s.path, s.gamePath, s.titleId, int(i), int(sources.size()), &c);
        if (answer < 0)
            return; // Cancel: nothing runs
        if (answer == 0)
            continue; // Skip this game
        items.push_back({dlcJob(s.path, outputRoot(), c, s.title, s.version), s.rowKey, QFileInfo(s.path).fileName()});
        what << QStringLiteral("%1 %2 DLC").arg(c.titleId).arg(c.entries.size());
    }
    if (items.empty())
        return;
    log(QStringLiteral("INFO"), QStringLiteral("Add DLC: %1; %2").arg(counted(qsizetype(items.size()), QStringLiteral("backport"), QStringLiteral("backports")),
                                                                       what.join(QStringLiteral(", "))));
    startBatch(Kind::Dlc, std::move(items));
}

int BackportPage::askDlcChoice(const QString& src, const QString& rowGamePath, const QString& rowTitleId, int index, int total, DlcChoice* out)
{
    const QString name = QFileInfo(src).fileName();
    auto* s = new Sheet(window(), total > 1 ? FW_TR("Add DLC  ·  %1 of %2").arg(index + 1).arg(total) : FW_TR("Add DLC"),
                        Sheet::Icon::None, 860);
    s->addText(i18n::translate(kDlcWhen));
    auto* manual = new MessageRow(s);
    manual->set(i18n::translate(kDlcManual), Tone::Warn);
    s->body()->addWidget(manual);
    auto* keysNote = label(i18n::translate(kDlcKeys), TextStyle::Caption, color::fg_3, s);
    keysNote->setWordWrap(true);
    s->body()->addWidget(keysNote);
    auto* pk = label(FW_TR("Package: %1").arg(name.left(200)), TextStyle::Caption, color::fg_3, s);
    pk->setWordWrap(true);
    s->body()->addWidget(pk);

    // Read offline too: the package, and the dump folder the row was made from.
    auto paths = std::make_shared<QStringList>(QStringList{src});
    if (!rowGamePath.isEmpty() && QFileInfo(rowGamePath).isDir() && bp::normKey(rowGamePath) != bp::normKey(src))
        paths->append(rowGamePath);
    const bp::dlc::Identity ident = bp::dlc::identity(src);
    const QString start = !ident.contentId.isEmpty() ? ident.contentId : !ident.titleId.isEmpty() ? ident.titleId : rowTitleId;

    auto* qrow = new QWidget(s);
    auto* qh = new QHBoxLayout(qrow);
    qh->setContentsMargins(0, 0, 0, 0);
    qh->setSpacing(space::sm);
    auto* query = new QLineEdit(start, qrow);
    query->setPlaceholderText(FW_TR("Game ID (PPSA12345) or content ID"));
    query->setAccessibleName(FW_TR("Game ID or content ID"));
    qh->addWidget(query, 1);
    QPushButton* find = button(FW_TR("Find DLC"), ButtonVariant::Primary, QStringLiteral("search"), qrow);
    qh->addWidget(find);
    QPushButton* readFolder = button(FW_TR("Read a game folder…"), ButtonVariant::Secondary, QStringLiteral("folder"), qrow);
    qh->addWidget(readFolder);
    s->body()->addWidget(qrow);

    auto* status = label(QString(), TextStyle::Caption, color::fg_3, s);
    status->setWordWrap(true);
    s->body()->addWidget(status);

    auto* area = new QScrollArea(s);
    area->setWidgetResizable(true);
    area->setFrameShape(QFrame::NoFrame);
    area->setMinimumHeight(240);
    auto* listHost = new QWidget(area);
    auto* list = new QVBoxLayout(listHost);
    list->setContentsMargins(0, 0, 0, 0);
    list->setSpacing(space::xs);
    list->addStretch(1);
    area->setWidget(listHost);
    s->body()->addWidget(area, 1);

    auto* tools = new QWidget(s);
    auto* th = new QHBoxLayout(tools);
    th->setContentsMargins(0, 0, 0, 0);
    th->setSpacing(space::sm);
    QPushButton* tickAll = button(FW_TR("Tick all DLC"), ButtonVariant::Subtle, QString(), tools);
    QPushButton* untickAll = button(FW_TR("Untick all"), ButtonVariant::Subtle, QString(), tools);
    QPushButton* readIni = button(FW_TR("Read a dlc_emu.ini…"), ButtonVariant::Subtle, QStringLiteral("file"), tools);
    readIni->setToolTip(tip(FW_TR("Read a dlc_emu.ini you made or edited (for example with a game's real entitlement keys) into this "
                                  "list. Its entries are ticked and keep their own settings.")));
    auto* noAppContent = new QCheckBox(FW_TR("Leave out libSceAppContent.sprx"), tools);
    noAppContent->setToolTip(tip(kNoAppContentTip));
    th->addWidget(tickAll);
    th->addWidget(untickAll);
    th->addWidget(readIni);
    th->addStretch(1);
    th->addWidget(noAppContent);
    s->body()->addWidget(tools);
    auto* hint = new MessageRow(s);
    s->body()->addWidget(hint);

    s->addButton(FW_TR("Cancel"), Sheet::Role::Safe);
    QPushButton* skip = total > 1 ? s->addButton(FW_TR("Skip this game"), Sheet::Role::Safe) : nullptr;
    QPushButton* make = s->addButton(FW_TR("Make the package"), Sheet::Role::Primary);

    struct State {
        std::optional<bp::dlc::Found> found;
        std::vector<std::pair<QCheckBox*, bp::dlc::Entry>> boxes;
        int gen = 0;
        std::shared_ptr<std::atomic_bool> cancel = std::make_shared<std::atomic_bool>(false);
    };
    auto st = std::make_shared<State>();
    QPointer<Sheet> sheet(s);

    auto show = [s, st, list, listHost, status, noAppContent, find](const bp::dlc::Found& found) {
        while (list->count() > 1) { // everything but the stretch at the end
            QLayoutItem* it = list->takeAt(0);
            if (QWidget* w = it->widget())
                w->deleteLater();
            delete it;
        }
        st->found = found;
        st->boxes.clear();
        std::vector<const bp::dlc::Entry*> dl, other;
        for (const bp::dlc::Entry& e : found.entries)
            (e.reason.isEmpty() ? dl : other).push_back(&e);
        status->setText(bp::dlc::statusText(found));
        int at = 0;
        auto line = [&](const bp::dlc::Entry& e, bool withReason) {
            auto* cb = new QCheckBox(bp::dlc::entryText(e), listHost);
            cb->setChecked(e.ticked);
            cb->setToolTip(bp::dlc::entryTip(e));
            list->insertWidget(at++, cb);
            st->boxes.emplace_back(cb, e);
            if (withReason) {
                auto* why = label(e.reason, TextStyle::Caption, color::fg_3, listHost);
                why->setContentsMargins(28, 0, 0, 0);
                list->insertWidget(at++, why);
            }
        };
        if (!dl.empty()) {
            list->insertWidget(at++, label(FW_TR("DLC (%1)").arg(dl.size()).toUpper(), TextStyle::Overline, color::fg_3, listHost));
            for (const bp::dlc::Entry* e : dl)
                line(*e, false);
        }
        if (!other.empty()) {
            list->insertWidget(at++, label(FW_TR("On the store but not DLC (left unticked)").toUpper(), TextStyle::Overline, color::fg_3, listHost));
            for (const bp::dlc::Entry* e : other)
                line(*e, true);
        }
        // Mounting DLC data goes through AppContent.
        const bool mounts = bp::dlc::needsAppContent(found);
        if (mounts)
            noAppContent->setChecked(false);
        noAppContent->setEnabled(!mounts);
        find->setEnabled(true);
        s->refit();
    };
    // The web is asked only when nothing forbids it: FW_OFFLINE (tests, CI),
    // screenshot mode, and the app's "Find regional releases online" setting
    // (dlc.onlineLookup: the same sites, the same identifiers).
    const QVariant lookupSetting = m_ctx.settings().value(dlc::keys::kOnlineLookup);
    const bool online0 = bp::dlc::onlineAllowed() && !m_demo && !testMode() && (!lookupSetting.isValid() || lookupSetting.toBool());
    auto runFind = [s, st, query, paths, status, find, show, sheet, online0] {
        const QString q = query->text().trimmed();
        if (q.isEmpty() && paths->isEmpty()) {
            status->setText(FW_TR("Type the game's ID (for example PPSA12345) or choose its game folder."));
            return;
        }
        const int gen = ++st->gen;
        find->setEnabled(false);
        status->setText(FW_TR("Looking for the game's DLC (its files, the PlayStation Store, ProsperoPatches)…"));
        const QStringList ps = *paths;
        const auto cancel = st->cancel;
        const bool online = online0;
        (void)QtConcurrent::run([sheet, st, gen, q, ps, cancel, online, show, status, find] {
            auto res = bp::dlc::findDlc(q, ps, online, bp::dlc::httpFetch(), cancel.get());
            QMetaObject::invokeMethod(qApp, [sheet, st, gen, res, show, status, find, online] {
                if (!sheet || gen != st->gen || st->cancel->load())
                    return;
                if (!res.ok()) {
                    if (!res.error().isCancelled()) {
                        status->setText(res.error().message);
                        find->setEnabled(true);
                    }
                    return;
                }
                bp::dlc::Found f = res.value();
                if (!online)
                    f.warnings.prepend(FW_TR("Online lookups are off (Settings › DLC › Find regional releases online, or a test run): "
                                             "only the game's own files were read."));
                show(f);
            });
        });
        (void)s;
    };
    connect(find, &QPushButton::clicked, s, runFind);
    connect(query, &QLineEdit::returnPressed, s, runFind);
    connect(readFolder, &QPushButton::clicked, s, [s, paths, query, runFind] {
        const QString d = QFileDialog::getExistingDirectory(s, FW_TR("Choose the game folder (it has eboot.bin and sce_sys)"));
        if (d.isEmpty())
            return;
        if (!paths->contains(d))
            paths->append(d);
        const bp::dlc::Identity got = bp::dlc::identity(d);
        if (!got.contentId.isEmpty() || !got.titleId.isEmpty())
            query->setText(!got.contentId.isEmpty() ? got.contentId : got.titleId);
        runFind();
    });
    // A dlc_emu.ini into the list as it stands; before a search has worked, a
    // new list of the game that the field, the package or the file names.
    connect(readIni, &QPushButton::clicked, s, [s, sheet, st, query, ident, hint, show] {
        const QString path = QFileDialog::getOpenFileName(s, FW_TR("Choose a dlc_emu.ini to read into the list"), QString(),
                                                          QStringLiteral("dlc_emu.ini (*.ini);;") + FW_TR("All files") + QStringLiteral(" (*)"));
        if (!sheet || path.isEmpty())
            return;
        std::optional<bp::dlc::Found> now = st->found;
        if (now) {
            QHash<QString, bool> ticked;
            for (const auto& [cb, e] : st->boxes)
                ticked.insert(e.label(), cb->isChecked());
            bp::dlc::setTicks(*now, ticked);
        }
        const auto got = bp::dlc::readIniFile(path, now, query->text().trimmed(), ident);
        if (!got.ok()) {
            hint->set(got.error().message, Tone::Warn);
            return;
        }
        ++st->gen; // a search still running must not replace the list
        hint->set(QString(), Tone::Neutral);
        show(got.value());
    });
    auto setAll = [st](bool on) {
        for (auto& [cb, e] : st->boxes)
            cb->setChecked(e.reason.isEmpty() ? on : (cb->isChecked() && on));
    };
    connect(tickAll, &QPushButton::clicked, s, [setAll] { setAll(true); });
    connect(untickAll, &QPushButton::clicked, s, [setAll] { setAll(false); });

    // The button checks the choice before it closes the sheet.
    QObject::disconnect(make, &QPushButton::clicked, s, nullptr);
    connect(make, &QPushButton::clicked, s, [s, st, hint, ident, noAppContent, out] {
        if (!st->found) {
            hint->set(FW_TR("Press Find DLC first."), Tone::Warn);
            return;
        }
        QJsonArray chosen;
        for (const auto& [cb, e] : st->boxes)
            if (cb->isChecked())
                chosen.append(e.toJob());
        if (chosen.isEmpty()) {
            hint->set(FW_TR("Tick at least one DLC."), Tone::Warn);
            return;
        }
        if (!ident.titleId.isEmpty() && ident.titleId != st->found->titleId) {
            hint->set(FW_TR("This package is %1, but the DLC list is for %2. Find the DLC of %1.").arg(ident.titleId, st->found->titleId),
                      Tone::Warn);
            return;
        }
        out->titleId = st->found->titleId;
        out->title = st->found->title;
        out->entries = chosen;
        out->kept = bp::dlc::keptJob(st->found->kept);
        out->appcontent = !noAppContent->isChecked();
        s->close(1000);
    });
    // The ID is known: one press is already done.
    if (!start.isEmpty() || paths->size() > 1)
        QTimer::singleShot(50, s, runFind);
    else
        status->setText(FW_TR("Type the game's ID (for example PPSA12345), or choose its game folder, then press Find DLC."));
    const int r = s->exec();
    st->cancel->store(true); // a search still running ends at its next step; its answer is dropped
    if (r == 1000)
        return 1;
    if (skip && r == 1)
        return 0;
    return -1;
}

// ---- restore -----------------------------------------------------------------------------------

void BackportPage::pickRestore()
{
    if (!idleForNewWork() || !engineUsable())
        return;
    QString start = m_bakField->path();
    if (QFileInfo(QDir(start).filePath(QStringLiteral("_backport_details"))).isDir())
        start = QDir(start).filePath(QStringLiteral("_backport_details"));
    const QString d = QFileDialog::getExistingDirectory(this, FW_TR("Choose the game's folder inside the originals backup folder"), start);
    if (d.isEmpty())
        return;
    const QString journal = QDir(d).filePath(QStringLiteral("APPLY_JOURNAL.json"));
    if (!QFileInfo(journal).isFile()) {
        Sheet::message(window(), FW_TR("Not an applied backup"),
                       FW_TR("That folder is not a backup of an applied backport (it has no APPLY_JOURNAL.json). Choose the per-game "
                                      "folder that contains 'originals' and APPLY_JOURNAL.json."),
                       Sheet::Icon::Error);
        return;
    }
    QFile jf(journal);
    QJsonParseError pe;
    QJsonDocument doc;
    QString why;
    if (jf.open(QIODevice::ReadOnly)) {
        QByteArray b = jf.readAll();
        if (b.startsWith("\xEF\xBB\xBF"))
            b.remove(0, 3);
        doc = QJsonDocument::fromJson(b, &pe);
        if (pe.error != QJsonParseError::NoError)
            why = FW_TR("The journal cannot be read: %1").arg(pe.errorString());
        else if (!doc.isObject())
            why = FW_TR("The journal cannot be read: it is not a journal");
    } else {
        why = FW_TR("The journal cannot be read: %1").arg(jf.errorString());
    }
    if (!doc.isObject()) {
        Sheet::message(window(), FW_TR("Restore"), why, Sheet::Icon::Error);
        return;
    }
    const QJsonObject j = doc.object();
    const QString state = j.value(QStringLiteral("state")).toString();
    if (state == QLatin1String("ROLLED_BACK") || state == QLatin1String("RESTORED")) {
        Sheet::message(window(), FW_TR("Restore"), FW_TR("This backup was already restored."));
        return;
    }
    const QString game = QDir::toNativeSeparators(j.value(QStringLiteral("game_dir")).toString());
    if (!Sheet::confirm(window(), FW_TR("Restore original files?"),
                        FW_TR("Restore the original files of\n%1\nfrom\n%2?\n\nFiles the backport added are removed only if they are unchanged.")
                            .arg(game, QDir::toNativeSeparators(d)),
                        FW_TR("Cancel"), FW_TR("Restore"), true, Sheet::Icon::Warning))
        return;
    runRestore(QDir::toNativeSeparators(d));
}

void BackportPage::runRestore(const QString& backupRun)
{
    if (!idleForNewWork() || !engineUsable())
        return;
    // The standalone program may be applying or restoring in this very game
    // folder (it shares the ledger and the backups): never two at once.
    if (bp::foreignEngineRunning()) {
        Sheet::message(window(), FW_TR("Restore"),
                       FW_TR("PS5 Backport GUI is running. Close it, or let it finish, before restoring."), Sheet::Icon::Warning);
        return;
    }
    log(QStringLiteral("INFO"), QStringLiteral("Restoring originals from %1").arg(backupRun));
    startBatch(Kind::Restore, {{{{QStringLiteral("cmd"), QStringLiteral("restore")}, {QStringLiteral("backup_run"), backupRun}},
                                QString(), QFileInfo(backupRun).fileName()}});
}

// ---- row menu and details --------------------------------------------------------------------

// The menu of one game: only what can be done with that game now (gui.row_menu).
// The tools for a ZIP or folder the user chooses are under More tools.
void BackportPage::showRowMenu(const QPoint& globalPos)
{
    BackportRow* row = currentRow();
    if (!row)
        return;
    const QString key = row->game.key;
    const QStringList sel = selectedKeys().isEmpty() ? QStringList{key} : selectedKeys();
    const QString zip = backportZipOf(*row);
    const bool built = row->result.contains(QStringLiteral("engine"));
    QMenu menu(this);
    menu.setObjectName(QStringLiteral("backport-row-menu"));
    auto ic = [](const char* name) { return icon(QString::fromLatin1(name), color::fg_3); };
    menu.addAction(ic("info"), FW_TR("Show details"), this, [this, key] { showDetails(key); });
    menu.addAction(ic("folder_open"), FW_TR("Open game folder"), this, [this, key] {
        if (auto* r = m_model->rowByKey(key))
            openPath(gamePlace(r->game));
    });
    if (!zip.isEmpty())
        menu.addAction(FW_TR("Open ZIP folder"), this, [this, zip] { openPath(QFileInfo(zip).absolutePath()); });
    for (const auto& [k, text] : {std::pair{QStringLiteral("output_dir"), FW_TR("Open run details")},
                                  std::pair{QStringLiteral("backup_dir"), FW_TR("Open originals backup")},
                                  std::pair{QStringLiteral("log_dir"), FW_TR("Open full log")}}) {
        const QString p = row->result.value(k).toString();
        if (!p.isEmpty())
            menu.addAction(text, this, [this, p] { openPath(p); });
    }
    if (isIdle() && engineHasTest8Tools() && built)
        menu.addAction(ic("microscope"), FW_TR("Explain a console crash of this game\u2026"), this, [this, key] { explainCrash(key); });
    if (engineHasImportCheck()
        && (!row->importCheck.isEmpty()
            || !row->result.value(QStringLiteral("engine")).toObject().value(QStringLiteral("import_check")).toObject().isEmpty()))
        menu.addAction(ic("search"), FW_TR("Show its import report (per firmware)"), this, [this, key] { showImportReport(key); });
    if (isIdle() && !row->game.isPackage) { // a game package has no folder to check before a build
        menu.addAction(ic("shield"), FW_TR("Check its game folder (no build)\u2026"), this, [this, key] { checkDumps({key}); });
        if (engineHasImportCheck() && !ownBackport(*row))
            menu.addAction(FW_TR("Check its imports for Target SDK %1 (no build)\u2026").arg(targetSdk()), this, [this, key] { checkImports({key}); });
    }
    // The GitHub Test result form, for a game this session built.
    if (engineHasTest8Tools() && (built || !zip.isEmpty()))
        menu.addAction(ic("github"), FW_TR("Report a test result\u2026"), this, [this, key] { reportTestResult(key); });
    if (isIdle()) {
        if (ownBackport(*row)) { // the jobs that start from a game's own backport
            menu.addSeparator();
            const int n = targetSdk();
            if (n <= 4)
                menu.addAction(ic("layers"), FW_TR("Rebuild its backport ZIP with another SDK\u2026"), this, [this] { explainSdkRebuild(); });
            else if (!zip.isEmpty() && !isSdkBuildZip(zip))
                menu.addAction(ic("layers"), FW_TR("Rebuild its backport ZIP with SDK %1\u2026").arg(n), this, [this, sel] { rebuildWithSdk(sel); });
            else
                menu.addAction(ic("layers"), FW_TR("Rebuild a FW 4xx backport ZIP with SDK %1 (choose the ZIP)\u2026").arg(n), this,
                               [this, sel] { rebuildWithSdk(sel); });
            menu.addAction(ic("zap"), FW_TR("Make a PS5 Pro build from its backport\u2026"), this, [this, sel] { makeProBuild(sel); });
            menu.addAction(ic("replace"), FW_TR("Switch its AMPR / PlayGo library (known-good libraries)\u2026"), this,
                           [this, sel] { switchFakelib(sel); });
            if (engineHasDlc())
                menu.addAction(ic("package_plus"), FW_TR("Add DLC to its backport\u2026"), this, [this, sel] { addDlc(sel); });
            if (engineHasTest8Tools() && !zip.isEmpty())
                menu.addAction(ic("folder_in"), FW_TR("Make a ShadowMountPlus 1.7 package of its ZIP\u2026"), this, [this, sel] { makeSmplus(sel); });
        }
        if (!row->game.appliedRecord.isEmpty()) {
            menu.addSeparator();
            const bool there = QFileInfo(row->game.appliedRecord.value(QStringLiteral("journal")).toString()).isFile();
            menu.addAction(ic("undo"), there ? FW_TR("Restore its original files (undo Apply)\u2026")
                                             : FW_TR("Restore its original files: backup not found\u2026"),
                           this, [this, key] { restoreRow(key); });
        }
    }
    menu.addSeparator();
    menu.addAction(ic("copy"), FW_TR("Copy source path"), this, [this, key] {
        if (auto* r = m_model->rowByKey(key))
            QApplication::clipboard()->setText(r->game.path);
    });
    if (isIdle())
        menu.addAction(ic("close"), FW_TR("Remove from list"), this, [this, sel] {
            if (!isIdle())
                return;
            for (const QString& k : sel) {
                m_model->removeKey(k);
                m_rowMemory.remove(k);
            }
            updateLibraryState();
            updateStats();
        });
    menu.exec(globalPos);
}

void BackportPage::showDetails(const QString& key)
{
    const BackportRow* r = m_model->rowByKey(key);
    if (!r)
        return;
    const QString title = r->game.title.isEmpty() ? FW_TR("Game details") : r->game.title;
    auto* s = new Sheet(window(), title, Sheet::Icon::None, size::dialogWide);
    QStringList lines;
    auto kv = [&lines](const QString& k, const QString& v) {
        lines << QStringLiteral("<tr><td style='color:%1;padding-right:14px;white-space:nowrap;vertical-align:top'>%2</td><td style='color:%3'>%4</td></tr>")
                     .arg(hex(color::fg_4), k.toHtmlEscaped(), hex(color::fg_1), v.toHtmlEscaped().replace(u'\n', QStringLiteral("<br>")));
    };
    auto orUnknown = [](const QString& v) { return v.isEmpty() ? FW_TR("Unknown") : v; };
    kv(FW_TR("Source folder"), orUnknown(r->game.path));
    kv(QStringLiteral("PPSA"), orUnknown(r->game.titleId));
    kv(FW_TR("Version"), orUnknown(r->game.version));
    kv(FW_TR("Source SDK"), orUnknown(r->game.sdk));
    kv(FW_TR("Required firmware"), orUnknown(r->game.fw));
    kv(FW_TR("Status"), r->detail.isEmpty() ? shownStatus(*r) : QStringLiteral("%1 \u2014 %2").arg(shownStatus(*r), r->detail));
    const QJsonObject res = r->result;
    const QJsonObject stages = res.value(QStringLiteral("stages")).toObject();
    for (auto it = stages.begin(); it != stages.end(); ++it) {
        const QJsonObject st = it.value().toObject();
        kv(i18n::translate(stepName(it.key())),
           QStringLiteral("%1 \u2014 %2").arg(st.value(QStringLiteral("state")).toString(), st.value(QStringLiteral("detail")).toString()));
    }
    if (!res.isEmpty()) {
        QStringList fixes;
        for (const QJsonValue& v : res.value(QStringLiteral("engine")).toObject().value(QStringLiteral("fixes")).toArray())
            fixes << v.toString();
        kv(FW_TR("Engine fixes applied"), fixes.isEmpty() ? FW_TR("none (baseline only)") : fixes.join(QStringLiteral(", ")));
        const QJsonObject sdk = res.value(QStringLiteral("sdk_change")).toObject();
        if (sdk.value(QStringLiteral("requested")).toBool() || sdk.value(QStringLiteral("target")).toInt() > 4) {
            const int n = sdk.value(QStringLiteral("target")).toInt();
            kv(FW_TR("Target SDK"), sdk.value(QStringLiteral("applied")).toBool()
                                                  ? FW_TR("SDK %1 (needs FW %1.00+)").arg(n)
                                                  : FW_TR("SDK %1 not applied: %2").arg(n).arg(sdk.value(QStringLiteral("reason")).toString()));
        }
        const QJsonObject band = res.value(QStringLiteral("engine")).toObject().value(QStringLiteral("target_band")).toObject();
        if (band.contains(QStringLiteral("target_fw"))) {
            QStringList na;
            for (const QJsonValue& v : band.value(QStringLiteral("not_applied")).toArray())
                na << v.toString();
            const QString fw = band.value(QStringLiteral("target_fw")).toString();
            const QString t = na.isEmpty() ? FW_TR("planned for FW %1+: every fix still applies").arg(fw)
                                           : FW_TR("planned for FW %1+: %2 FW4-only fix(es) left out (%3)")
                                                 .arg(fw, QString::number(na.size()), na.join(QStringLiteral(", ")).left(200));
            kv(FW_TR("Firmware band"), t);
        }
        const QJsonObject pro = res.value(QStringLiteral("pro_fix")).toObject();
        if (pro.value(QStringLiteral("requested")).toBool()) {
            QStringList fam;
            for (const QJsonValue& v : pro.value(QStringLiteral("families")).toArray())
                fam << v.toString();
            kv(FW_TR("PS5 Pro GPU fix"), fam.isEmpty() ? FW_TR("already present in the package") : fam.join(QStringLiteral(", ")));
        }
        const QJsonObject dump = res.value(QStringLiteral("dump")).toObject();
        QStringList dumpNotes;
        for (const char* noteKey : {"note", "sdk_note", "sdk_raise_note", "incomplete_note", "unconverted_note", "data_note", "decrypted_note",
                                    "other_tool_note"})
            if (const QString note = dump.value(QLatin1String(noteKey)).toString(); !note.isEmpty())
                dumpNotes << note;
        if (!dumpNotes.isEmpty())
            kv(FW_TR("Dump"), dumpNotes.join(u'\n'));
        const QJsonObject pssr2 = res.value(QStringLiteral("pssr2")).toObject();
        if (pssr2.value(QStringLiteral("requested")).toBool())
            kv(FW_TR("PS5 Pro build"), pssr2.value(QStringLiteral("applied")).toBool()
                                                    ? FW_TR("built (Pro FW 9.00+ only): %1").arg(modeNote(pssr2, true))
                                                    : FW_TR("not built: %1").arg(pssr2.value(QStringLiteral("reason")).toString()));
        const QJsonObject imports = res.value(QStringLiteral("engine")).toObject().value(QStringLiteral("import_check")).toObject();
        if (const QString said = imports.value(QStringLiteral("summary")).toString(); !said.isEmpty())
            kv(FW_TR("Import check"), said);
        for (const auto& [label, note] : newerEngineDetails(res))
            kv(i18n::translate(label), note);
        // Extra builds (0.3.5-test8): each one's words and its ZIP.
        if (const QJsonArray extra = res.value(QStringLiteral("extra_builds")).toArray(); !extra.isEmpty()) {
            QStringList extraLines;
            for (const QJsonValue& v : extra) {
                const QJsonObject e = v.toObject();
                const QString headline = e.value(QStringLiteral("headline")).toString();
                QString line = QStringLiteral("%1: %2").arg(e.value(QStringLiteral("what")).toString(),
                                                            headline.isEmpty() ? e.value(QStringLiteral("status")).toString() : headline);
                if (const QString out = e.value(QStringLiteral("output")).toString(); !out.isEmpty())
                    line += QStringLiteral("\n    ") + QFileInfo(out).fileName();
                extraLines << line;
            }
            kv(i18n::translate(kExtraLabel), extraLines.join(u'\n'));
        }
        const QString zip = res.value(QStringLiteral("zip")).toObject().value(QStringLiteral("path")).toString();
        const QString ozip = res.value(QStringLiteral("originals_zip")).toObject().value(QStringLiteral("path")).toString();
        if (!zip.isEmpty())
            kv(FW_TR("Backport ZIP"), zip);
        if (!ozip.isEmpty())
            kv(FW_TR("Originals ZIP"), ozip);
        if (res.contains(QStringLiteral("log_dir")))
            kv(FW_TR("Full log"), res.value(QStringLiteral("log_dir")).toString());
    }
    for (const QString& n : r->game.notes)
        kv(FW_TR("Note"), n);
    auto* text = new QTextEdit(s);
    text->setReadOnly(true);
    text->setMinimumHeight(340);
    text->setHtml(QStringLiteral("<table cellspacing='0' cellpadding='3'>%1</table>").arg(lines.join(QString())));
    text->setStyleSheet(QStringLiteral("QTextEdit{background:%1;border:1px solid %2;border-radius:10px;}").arg(hex(color::field_bg), hex(color::border_2)));
    s->body()->addWidget(text);
    const QString outDir = res.value(QStringLiteral("output_dir")).toString();
    const QString bakDir = res.value(QStringLiteral("backup_dir")).toString();
    s->addButton(FW_TR("Open game folder"), Sheet::Role::Safe);
    int outIdx = -1, bakIdx = -1, n = 1;
    if (!outDir.isEmpty()) {
        s->addButton(FW_TR("Open output"), Sheet::Role::Safe);
        outIdx = n++;
    }
    if (!bakDir.isEmpty()) {
        s->addButton(FW_TR("Open backup"), Sheet::Role::Safe);
        bakIdx = n++;
    }
    // An information sheet: Close is the default and the answer to Esc (Esc
    // used to answer the first safe button, "Open game folder").
    s->addButton(FW_TR("Close"), Sheet::Role::Close);
    const QString path = gamePlace(r->game);
    const int choice = s->exec();
    if (choice == 0)
        openPath(path);
    else if (choice == outIdx)
        openPath(outDir);
    else if (choice == bakIdx)
        openPath(bakDir);
}

// ---- logs and reports -------------------------------------------------------------------------

// Writes the support ZIP on a pool thread (it reads and compresses every log)
// and then shows it in Explorer; `showSheet` also says where it was saved.
void BackportPage::exportLogs(const QString& note, bool showSheet, bool ask)
{
    if (m_exporting)
        return;
    m_exporting = true;
    bp::SupportRequest req;
    req.note = note;
    req.engineRevision = m_engineRevision;
    req.outputDir = m_outField->path();
    req.backupDir = m_bakField->path();
    const QString ourLogs = QDir(Paths::logsDir()).absolutePath();
    for (const QFileInfo& fi : QDir(ourLogs).entryInfoList({QStringLiteral("*.log")}, QDir::Files, QDir::Time).mid(0, 3))
        req.hostLogFiles << fi.absoluteFilePath();
    if (!ask) { // the caller asked its own question already
        writeSupportZip(req, showSheet);
        return;
    }
    // First what the ZIP will hold and what in it is not replaced.
    QPointer<BackportPage> self(this);
    (void)QtConcurrent::run([self, req, showSheet] {
        const QString question = bp::supportPreviewText(bp::supportPreview(req));
        QMetaObject::invokeMethod(qApp, [self, req, showSheet, question] {
            if (!self)
                return;
            const bool yes = Sheet::confirm(self->window(), FW_TR("Export logs"), question, FW_TR("Cancel"), FW_TR("Save logs ZIP"), false,
                                            Sheet::Icon::Info);
            if (!self)
                return;
            if (!yes) {
                self->m_exporting = false;
                self->log(QStringLiteral("INFO"), QStringLiteral("Export logs: cancelled. Nothing was written."));
                return;
            }
            self->writeSupportZip(req, showSheet);
        });
    });
}

void BackportPage::writeSupportZip(const bp::SupportRequest& req, bool showSheet)
{
    log(QStringLiteral("INFO"), QStringLiteral("Saving the support logs ZIP\u2026"));
    QPointer<BackportPage> self(this);
    (void)QtConcurrent::run([self, req, showSheet] {
        const QString res = bp::makeSupportZip(req);
        QMetaObject::invokeMethod(qApp, [self, res, showSheet] {
            if (!self)
                return;
            self->m_exporting = false;
            if (res.startsWith(u'!')) {
                self->log(QStringLiteral("ERROR"), QStringLiteral("Could not write the log ZIP: %1").arg(res.mid(1)));
                Sheet::message(self->window(), FW_TR("Export logs"), FW_TR("Could not write the log ZIP: %1").arg(res.mid(1)),
                               Sheet::Icon::Error);
                return;
            }
            self->log(QStringLiteral("OK"), QStringLiteral("Support logs saved: %1").arg(QDir::toNativeSeparators(res)));
            if (!testMode()) // osutil.reveal: the file manager with the file selected
                openInFileManager(res);
            if (showSheet)
                Sheet::message(self->window(), FW_TR("Logs saved"),
                               FW_TR("Saved:\n%1\n\nSend this file with your report. It contains this program's logs only (no game files). "
                                              "Your user folder is shown as ~ and the console IP is left out, but the names of the game and "
                                              "output folders you chose are in it.")
                                   .arg(QDir::toNativeSeparators(res)));
            else
                emit self->toastRequested(Tone::Ok, FW_TR("Logs saved"), QDir::toNativeSeparators(res));
        });
    });
}

void BackportPage::reportProblem()
{
    if (Sheet::confirm(window(), FW_TR("Report a problem"),
                       FW_TR("Save a ZIP with this program's logs first, so you can attach it to the report?\n\nIt contains this program's "
                                      "logs only (no game files)."),
                       FW_TR("No"), FW_TR("Save logs ZIP"), false, Sheet::Icon::Info)) {
        exportLogs(QStringLiteral("report a problem"), false);
    }
    const QUrl url = bugReportUrl();
    log(QStringLiteral("INFO"), QStringLiteral("Opening the GitHub bug report form: %1").arg(QString::fromLatin1(bp::kIssuesUrl)));
    QDesktopServices::openUrl(url);
}

// The bug report form, filled in. Every value is percent-encoded by
// issueFormUrl(): a plain QUrlQuery leaves '+' as it is, and GitHub reads it
// as a space ("FW 4.00+" arrived as "FW 4.00 ").
QUrl BackportPage::bugReportUrl() const
{
    QList<QPair<QString, QString>> q;
    q.append(qMakePair(QStringLiteral("template"), QStringLiteral("bug_report.yml")));
    q.append(qMakePair(QStringLiteral("tool_version"), QStringLiteral("%1 (backend %2) in exFAT Image Builder")
                                                       .arg(QLatin1String(bp::kEngineVersion), m_engineRevision.isEmpty() ? QStringLiteral("not ready") : m_engineRevision)));
    QString sdk = QStringLiteral("Target SDK %1 (FW %1.00+)").arg(targetSdk());
    if (m_proFix->isChecked())
        sdk += QStringLiteral(", PS5 Pro GPU fix");
    if (m_proBuild->isChecked())
        sdk += QStringLiteral(", PS5 Pro console (Pro FW 9.00+ only)");
    if (m_offline->isChecked() && engineHasOfflineMode())
        sdk += QStringLiteral(", Offline mode (skip PSN sign-in)");
    q.append(qMakePair(QStringLiteral("sdk"), sdk));
    QString fakelib = QStringLiteral("Default (generated by this program)");
    if (m_proBuild->isChecked())
        fakelib += QStringLiteral(" + PS5 Pro build (eboot Pro checks; PSSR PSML)");
    q.append(qMakePair(QStringLiteral("fakelib"), fakelib));
    const BackportRow* one = nullptr;
    int checked = 0, bad = 0;
    const BackportRow* badRow = nullptr;
    for (const auto& r : m_model->rows()) {
        if (r.checked) {
            ++checked;
            one = &r;
        }
        if (r.status == QLatin1String("Failed") || r.status == QLatin1String("Partial")) {
            ++bad;
            badRow = &r;
        }
    }
    const BackportRow* pick = checked == 1 ? one : (bad == 1 ? badRow : nullptr);
    if (pick) {
        if (!pick->game.title.isEmpty())
            q.append(qMakePair(QStringLiteral("game_title"), pick->game.title));
        if (!pick->game.titleId.isEmpty())
            q.append(qMakePair(QStringLiteral("ppsa"), pick->game.titleId));
        if (!pick->game.version.isEmpty())
            q.append(qMakePair(QStringLiteral("game_version"), pick->game.version));
    }
    return issueFormUrl(q);
}

// The title and the status share what the fixed columns leave: half each
// (the status within its limits), the status column stretching to the edge.
// Only the table's width decides, never the states in it, so no column moves
// while a run changes them; a state longer than its cell is cut there (the
// row's tooltip has it whole).
void BackportPage::fitStatusColumn()
{
    int fixed = 0;
    for (int c = 0; c < BackportGameModel::ColumnCount; ++c)
        if (c != BackportGameModel::TitleCol && c != BackportGameModel::StatusCol && !m_table->isColumnHidden(c))
            fixed += m_table->columnWidth(c);
    const int shared = m_table->viewport()->width() - fixed;
    const int status = std::clamp(shared / 2, int(BackportGameModel::kStatusColMin), int(BackportGameModel::kStatusColMax));
    const int title = std::max(int(BackportGameModel::kTitleColMin), shared - status);
    if (m_table->columnWidth(BackportGameModel::TitleCol) != title)
        m_table->setColumnWidth(BackportGameModel::TitleCol, title);
}

bool BackportPage::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == m_table->viewport() && event->type() == QEvent::Resize) {
        // A table too narrow for every column and the title's and status's
        // minimum gives up the cover art first, then the firmware columns.
        const int w = m_table->viewport()->width();
        m_table->setColumnHidden(BackportGameModel::CoverCol, w < 670);
        m_table->setColumnHidden(BackportGameModel::FwCol, w < 620);
        m_table->setColumnHidden(BackportGameModel::SdkCol, w < 525);
        fitStatusColumn();
    }
    return Page::eventFilter(watched, event);
}

void BackportPage::setPreflightForTests(PreflightFn fn) { preflightForTests() = std::move(fn); }
BackportPage::PreflightFn BackportPage::preflightHook() { return preflightForTests(); }

void BackportPage::cancelAndWait(int ms)
{
    if (!isBusy())
        return;
    if (isPreflight())
        m_abortPreflight = true; // the run being checked must not start during the close
    if (m_kind != Kind::Restore)
        requestCancel(); // a restore ignores cancel and must run to its end
    QElapsedTimer t;
    t.start();
    while (isBusy() && t.elapsed() < ms)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
}

// ---- 0.3.5-test8: extra builds ---------------------------------------------------------------

namespace {

// The Extra builds chooser (gui.ask_extra_builds): SDK 5-13 and a PS5 Pro
// build; Cancel (0), None (1), Use these (2).
Sheet* extraBuildsSheet(QWidget* host, const BackportPage::ExtraBuilds& current, QList<QCheckBox*>* boxes, QCheckBox** pro)
{
    auto* s = new Sheet(host, i18n::translate(kExtraLabel), Sheet::Icon::None, size::dialogWide); // three columns need it
    s->addText(FW_TR("After each game's backport, also make these builds from it. SDK builds are made from the FW 4xx build, so "
                     "keep Target SDK at 4 for them."));
    auto* grid = new QWidget(s);
    auto* g = new QGridLayout(grid);
    g->setContentsMargins(0, 0, 0, 0);
    g->setHorizontalSpacing(space::xl);
    for (int n = 5; n <= 13; ++n) {
        auto* c = new QCheckBox(FW_TR("SDK %1  (FW %1.00+)").arg(n), grid);
        c->setProperty("sdk", n);
        c->setChecked(current.sdks.contains(n));
        g->addWidget(c, (n - 5) % 3, (n - 5) / 3);
        *boxes << c;
    }
    s->body()->addWidget(grid);
    *pro = s->addCheckbox(FW_TR("Also a PS5 Pro build, for a PS5 Pro on FW 9.00 and later"));
    (*pro)->setChecked(current.pro);
    (*pro)->setToolTip(tip(kProConsoleTip));
    s->addText(FW_TR("An SDK above a game's own SDK is skipped unless \"Allow a Target SDK above a game's own SDK\" is on. Off again "
                     "at every start."));
    s->addButton(FW_TR("Cancel"), Sheet::Role::Safe);
    s->addButton(FW_TR("None"), Sheet::Role::Safe);
    s->addButton(FW_TR("Use these"), Sheet::Role::Primary);
    return s;
}

} // namespace

BackportPage::ExtraPlan BackportPage::extraJobs(const ExtraBuilds& extra, int mainSdk, bool mainPro, const QString& gameSdk, bool raiseOk)
{
    ExtraPlan plan;
    QList<int> sdks = extra.sdks;
    std::sort(sdks.begin(), sdks.end());
    sdks.erase(std::unique(sdks.begin(), sdks.end()), sdks.end());
    for (int n : sdks) {
        if (n <= 4 || n == mainSdk)
            continue;
        const QString what = QStringLiteral("SDK %1").arg(n);
        if (mainSdk != 4)
            plan.skipped.append({what, QStringLiteral("extra SDK builds are made from a Target SDK 4 (FW 4xx) build")});
        else if (bp::sdkCeiling(gameSdk, n, raiseOk))
            plan.skipped.append({what, QStringLiteral("above this game's own SDK (%1)").arg(gameSdk)});
        else
            plan.run.append({false, n, what});
    }
    if (extra.pro) {
        if (mainPro)
            plan.skipped.append({QStringLiteral("PS5 Pro build"), QStringLiteral("the main build is already a PS5 Pro build")});
        else
            plan.run.append({true, 0, QStringLiteral("PS5 Pro build")});
    }
    return plan;
}

QStringList BackportPage::extraParts(const ExtraBuilds& extra)
{
    QList<int> sdks = extra.sdks;
    std::sort(sdks.begin(), sdks.end());
    QStringList names;
    for (int n : sdks)
        names << QStringLiteral("SDK %1").arg(n);
    QStringList out;
    if (!names.isEmpty())
        out << QStringLiteral("also ") + names.join(QStringLiteral(", "));
    if (extra.pro)
        out << QStringLiteral("also a PS5 Pro build");
    return out;
}

void BackportPage::updateExtraButton()
{
    if (!m_extraBtn)
        return;
    m_extraBtn->setChecked(m_extra.any());
    const QStringList parts = extraParts(m_extra);
    m_extraBtn->setAccessibleDescription(parts.join(QStringLiteral(", ")));
}

bool BackportPage::askExtraBuilds(ExtraBuilds* chosen)
{
    QList<QCheckBox*> boxes;
    QCheckBox* pro = nullptr;
    QPointer<BackportPage> self(this);
    Sheet* s = extraBuildsSheet(window(), m_extra, &boxes, &pro);
    // Read before exec() returns: the sheet deletes itself after its answer.
    ExtraBuilds picked;
    connect(s, &Sheet::finished, this, [&picked, boxes, pro](int) {
        for (QCheckBox* c : boxes)
            if (c->isChecked())
                picked.sdks << c->property("sdk").toInt();
        picked.pro = pro->isChecked();
    });
    const int r = s->exec();
    if (!self || r <= 0)
        return false; // Cancel or Esc: as it was
    *chosen = r == 1 ? ExtraBuilds{} : picked;
    return true;
}

void BackportPage::chooseExtraBuilds()
{
    updateExtraButton(); // a click toggles the button: it shows the choice, not the click
    if (!isIdle() || !engineHasTest8Tools())
        return;
    ExtraBuilds picked;
    if (!askExtraBuilds(&picked))
        return;
    m_extra = picked;
    updateExtraButton();
    log(QStringLiteral("INFO"), QStringLiteral("Extra builds: %1")
                                    .arg(m_extra.any() ? extraParts(m_extra).join(QStringLiteral(", ")) : QStringLiteral("off")));
    updateModeLine();
}

bool BackportPage::beginExtraBuilds(const QJsonObject& mainResult)
{
    m_extraQueue.clear();
    m_extraDone = {};
    if (!m_runExtra.any() || isCancelling() || mainResult.value(QStringLiteral("status")).toString() != QLatin1String("DONE"))
        return false;
    BackportRow* r = m_model->rowByKey(m_runRowKey);
    if (!r)
        return false;
    ExtraPlan plan = extraJobs(m_runExtra, m_runOptions.value(QStringLiteral("target_sdk")).toInt(),
                               m_runOptions.value(QStringLiteral("pssr2")).toBool(), r->game.sdk,
                               m_runOptions.value(QStringLiteral("allow_sdk_raise")).toBool());
    if (r->game.isPackage) // no game folder to take the unchanged executables from
        for (qsizetype i = plan.run.size(); i-- > 0;)
            if (!plan.run[i].pro) {
                plan.skipped.prepend({plan.run[i].what, pkgSdkRebuild(plan.run[i].sdk)});
                plan.run.removeAt(i);
            }
    for (const auto& [what, why] : plan.skipped) {
        m_extraDone.append(QJsonObject{{QStringLiteral("what"), what}, {QStringLiteral("status"), QStringLiteral("SKIPPED")},
                                       {QStringLiteral("headline"), why}});
        log(QStringLiteral("INFO"), QStringLiteral("    Extra build %1 skipped: %2").arg(what, why));
    }
    m_extraZip = mainResult.value(QStringLiteral("zip")).toObject().value(QStringLiteral("path")).toString();
    m_extraQueue = plan.run;
    if (m_extraZip.isEmpty() || !QFileInfo(m_extraZip).isFile()) {
        log(QStringLiteral("WARN"), QStringLiteral("    Extra builds skipped: this game's backport ZIP is not there"));
        m_extraQueue.clear();
    }
    if (m_extraQueue.isEmpty()) {
        if (!m_extraDone.isEmpty())
            r->result.insert(QStringLiteral("extra_builds"), m_extraDone);
        return false;
    }
    startNextExtraBuild();
    return true;
}

void BackportPage::startNextExtraBuild()
{
    BackportRow* r = m_model->rowByKey(m_runRowKey);
    if (!r || m_extraQueue.isEmpty() || isCancelling()) {
        finishExtraBuilds();
        return;
    }
    // The standalone program, started meanwhile, would share the engine's
    // work folder with this job: the run stops, as after a cancel.
    if (bp::foreignEngineRunning()) {
        log(QStringLiteral("WARN"), QStringLiteral("Run stopped: PS5 Backport GUI was started meanwhile"));
        emit toastRequested(Tone::Warn, FW_TR("Run stopped"),
                            FW_TR("PS5 Backport GUI was started during the run. Close it, then start the remaining games again."));
        setRunState(RunState::Cancelling);
        finishExtraBuilds();
        return;
    }
    const ExtraJob next = m_extraQueue.takeFirst();
    const QJsonObject job = next.pro
        ? proBuildJob(m_extraZip, m_runOutputDir, r, QFileInfo(r->game.path).isDir() ? r->game.path : QString())
        : sdkJob(next.sdk, m_extraZip, m_runOutputDir, r, m_runOptions.value(QStringLiteral("allow_sdk_raise")).toBool());
    m_extraWhat = next.what;
    m_inExtra = true;
    // The row keeps its own result; the extra build's progress shows on it meanwhile.
    m_rowSavedStatus = r->status;
    m_rowSavedTone = r->tone;
    m_rowSavedDetail = r->detail;
    m_current->setFullText(FW_TR("Extra build (%1): %2  —  game %3 of %4")
                               .arg(next.what, nameOr(*r))
                               .arg(m_runIndex + 1)
                               .arg(m_runKeys.size()));
    startWorker(job);
}

void BackportPage::extraBuildFinished(const QJsonObject& result)
{
    m_inExtra = false;
    if (auto* r = m_model->rowByKey(m_runRowKey)) {
        r->status = m_rowSavedStatus;
        r->tone = m_rowSavedTone;
        r->detail = m_rowSavedDetail;
        r->pct = 0;
        m_model->rowChanged(m_runRowKey);
    }
    const QString status = result.value(QStringLiteral("status")).toString();
    const QString headline = result.value(QStringLiteral("headline")).toString();
    const QString output = result.value(QStringLiteral("output")).toString();
    QJsonObject done{{QStringLiteral("what"), m_extraWhat}, {QStringLiteral("status"), status}, {QStringLiteral("headline"), headline}};
    if (!output.isEmpty())
        done.insert(QStringLiteral("output"), output);
    m_extraDone.append(done);
    const bool ok = status == QLatin1String("DONE");
    log(ok ? QStringLiteral("OK") : QStringLiteral("WARN"),
        QStringLiteral("    Extra build %1: %2").arg(m_extraWhat, headline.isEmpty() ? status : headline));
    if (ok && !output.isEmpty())
        log(QStringLiteral("OK"), QStringLiteral("        ZIP: %1").arg(output));
    startNextExtraBuild();
}

void BackportPage::finishExtraBuilds()
{
    m_inExtra = false;
    m_extraQueue.clear();
    if (auto* r = m_model->rowByKey(m_runRowKey); r && !m_extraDone.isEmpty())
        r->result.insert(QStringLiteral("extra_builds"), m_extraDone);
    m_extraDone = {};
    ++m_runIndex;
    runNext();
}

// ---- 0.3.5-test8: ShadowMountPlus package, test result ---------------------------------------

QJsonObject BackportPage::smplusJob(const QString& zip, const QString& outputRoot, const QString& titleId, const QString& title)
{
    return {{QStringLiteral("cmd"), QStringLiteral("smplus")},
            {QStringLiteral("package"), QDir::toNativeSeparators(zip)},
            {QStringLiteral("output_root"), outputRoot.isEmpty() ? QDir::toNativeSeparators(QFileInfo(zip).absolutePath()) : outputRoot},
            {QStringLiteral("title_id"), titleId},
            {QStringLiteral("title"), title}};
}

void BackportPage::makeSmplus(const QStringList& keys)
{
    if (!idleForNewWork() || !engineUsable() || !standaloneEngineIdle())
        return;
    std::vector<Item> items;
    for (const QString& k : keys)
        if (const BackportRow* r = m_model->rowByKey(k))
            if (const QString zip = backportZipOf(*r); !zip.isEmpty())
                items.push_back({smplusJob(zip, outputRoot(), r->game.titleId, r->game.title), k, QFileInfo(zip).fileName()});
    if (items.empty()) {
        const QStringList files = QFileDialog::getOpenFileNames(this, FW_TR("Choose the backport ZIP(s) for ShadowMountPlus 1.7"),
                                                                m_outField->path(),
                                                                FW_TR("Backport ZIP") + QStringLiteral(" (*.zip);;") + FW_TR("All files") + QStringLiteral(" (*)"));
        // The worker reads the title ID from the ZIP's name.
        for (const QString& f : files)
            items.push_back({smplusJob(f, outputRoot(), QString(), QString()), QString(), QFileInfo(f).fileName()});
    }
    if (items.empty())
        return;
    QPointer<BackportPage> self(this);
    const bool go = Sheet::confirm(window(), FW_TR("ShadowMountPlus 1.7 package"),
                                   i18n::translate(kSmplusWhat).arg(kBackportsDir) + QStringLiteral("\n\n") + i18n::translate(kBackporkNote),
                                   FW_TR("Cancel"), FW_TR("Make the package"), false, Sheet::Icon::Info);
    if (!self || !go || !isIdle())
        return;
    startBatch(Kind::SmPlus, std::move(items));
}

QUrl BackportPage::issueFormUrl(const QList<QPair<QString, QString>>& fields)
{
    QStringList parts;
    for (const auto& [k, v] : fields)
        parts << QString::fromLatin1(QUrl::toPercentEncoding(k)) + u'=' + QString::fromLatin1(QUrl::toPercentEncoding(v));
    QUrl url(QString::fromLatin1(bp::kIssuesUrl));
    url.setQuery(parts.join(u'&'), QUrl::StrictMode);
    return url;
}

QString BackportPage::resultOptions(const QJsonObject& result)
{
    const QJsonObject used = result.value(QStringLiteral("options")).toObject();
    int sdk = used.value(QStringLiteral("target_sdk")).toInt();
    if (sdk <= 0)
        sdk = 4;
    QString text = QStringLiteral("Target SDK %1 (FW %1.00+)").arg(sdk);
    if (used.value(QStringLiteral("pro_fix")).toBool())
        text += QStringLiteral(", PS5 Pro GPU fix");
    if (used.value(QStringLiteral("pssr2")).toBool())
        text += QStringLiteral(", PS5 Pro console (Pro FW 9.00+ only)");
    if (used.value(QStringLiteral("offline_mode")).toBool())
        text += QStringLiteral(", Offline mode (skip PSN sign-in)");
    if (result.contains(QStringLiteral("sdk_raised_above_own")))
        text += QStringLiteral(", above the game's own SDK (allowed, untested)");
    // The jobs run on its backport since (this session's menu and header).
    QStringList since;
    for (const auto& [key, name] : {std::pair{"sdk_rebuild", "rebuilt with another SDK"}, std::pair{"pssr2_test", "PS5 Pro build"},
                                    std::pair{"fakelib_swap", "AMPR / PlayGo switched"}, std::pair{"dlc", "DLC added"}})
        if (result.value(QLatin1String(key)).toObject().value(QStringLiteral("status")).toString() == QLatin1String("DONE"))
            since << QLatin1String(name);
    return since.isEmpty() ? text : text + QStringLiteral(" + ") + since.join(QStringLiteral(", "));
}

QUrl BackportPage::testResultUrl(const BackportRow& row, const QString& revision)
{
    const bp::Game& g = row.game;
    // Never the folder's name: it is the user's, not the game's.
    const QString name = !g.title.isEmpty() ? g.title : !g.titleId.isEmpty() ? g.titleId : QStringLiteral("unknown game");
    QString title = QStringLiteral("[Result]: ") + name;
    if (!g.title.isEmpty() && !g.titleId.isEmpty())
        title += QStringLiteral(" (%1)").arg(g.titleId);
    QList<QPair<QString, QString>> fields{
        {QStringLiteral("template"), QStringLiteral("test_result.yml")},
        {QStringLiteral("title"), title},
        {QStringLiteral("tool_version"), QStringLiteral("%1 (backend %2) in exFAT Image Builder")
                                             .arg(QLatin1String(bp::kEngineVersion), revision.isEmpty() ? QStringLiteral("not ready") : revision)},
        {QStringLiteral("options"), resultOptions(row.result)}};
    for (const auto& [k, v] : {std::pair{QStringLiteral("game_title"), g.title}, std::pair{QStringLiteral("ppsa"), g.titleId},
                               std::pair{QStringLiteral("game_version"), g.version}})
        if (!v.isEmpty())
            fields.append({k, v});
    return issueFormUrl(fields);
}

void BackportPage::reportTestResult(const QString& key)
{
    const BackportRow* r = m_model->rowByKey(key);
    if (!r)
        return;
    const QUrl url = testResultUrl(*r, m_engineRevision);
    log(QStringLiteral("INFO"), QStringLiteral("Opening the GitHub test result form for %1: %2")
                                    .arg(r->game.title.isEmpty() ? idOr(*r) : r->game.title, QString::fromLatin1(bp::kIssuesUrl)));
    QDesktopServices::openUrl(url);
}

// ---- 0.3.5-test8: explain a console crash ----------------------------------------------------

void BackportPage::explainCrash(const QString& key)
{
    if (m_explainReading || !idleForNewWork() || !engineUsable() || !standaloneEngineIdle())
        return;
    QPointer<BackportPage> self(this);
    // The log: PS5 connect's kernel log, when it holds one, or a file.
    QStringList logs;
    QString temp;
    const QStringList live = services::liveKlogLines();
    bool useLive = false;
    if (!live.isEmpty()) {
        auto* s = new Sheet(window(), FW_TR("Explain a console crash"), Sheet::Icon::Info);
        s->addText(FW_TR("Read the kernel log of PS5 connect (%1 lines), or a console log saved earlier?").arg(QLocale().toString(live.size())));
        s->addButton(FW_TR("Cancel"), Sheet::Role::Safe);
        s->addButton(FW_TR("Choose a file…"), Sheet::Role::Safe);
        s->addButton(FW_TR("Use the kernel log"), Sheet::Role::Primary);
        const int choice = s->exec();
        if (!self || choice <= 0 || !isIdle())
            return;
        useLive = choice == 2;
    }
    if (useLive) {
        QString err;
        if (!bp::ensureFolders(&err)) {
            Sheet::message(window(), FW_TR("Explain a console crash"), err, Sheet::Icon::Error);
            return;
        }
        temp = QDir(bp::folders().jobsDir)
                   .filePath(QStringLiteral("live_klog_%1_%2.txt").arg(QCoreApplication::applicationPid()).arg(QDateTime::currentMSecsSinceEpoch()));
        QFile f(temp);
        if (!f.open(QIODevice::WriteOnly) || f.write((live.join(u'\n') + u'\n').toUtf8()) < 0) {
            Sheet::message(window(), FW_TR("Explain a console crash"), FW_TR("%1 cannot be written: %2").arg(QDir::toNativeSeparators(temp), f.errorString()),
                           Sheet::Icon::Error);
            f.remove();
            return;
        }
        f.close();
        logs << temp;
    } else {
        logs = QFileDialog::getOpenFileNames(this, FW_TR("Choose the console log of the crash (a kernel log, or a PS5_logs ZIP)"), QString(),
                                             FW_TR("Console log") + QStringLiteral(" (*.txt *.log *.klog *.zip);;") + FW_TR("All files")
                                                 + QStringLiteral(" (*)"));
        if (!self || logs.isEmpty())
            return;
    }
    // Reading a log of several MB and the engine's run records: off the UI thread.
    const BackportRow* row = m_model->rowByKey(key);
    const QJsonObject rowResult = row ? row->result : QJsonObject();
    const QString rowZip = row ? backportZipOf(*row) : QString();
    const QString runsDir = bp::folders().runsDir;
    const bool readRecords = mayReadSharedFiles();
    m_explainTemp = temp;
    m_explainReading = true;
    updateButtons();
    setState(FW_TR("Reading the console log…"), Tone::Info);
    (void)QtConcurrent::run([self, logs, key, rowResult, rowZip, runsDir, readRecords] {
        ExplainInput in;
        if (auto r = bp::crash::readLogs(logs); !r.ok()) {
            in.error = r.error().message;
        } else {
            in.logs = r.value();
            QStringList texts;
            for (const auto& l : in.logs)
                texts << l.text;
            const QString text = texts.join(u'\n');
            in.titles = bp::crash::titles(text);
            const QStringList sdks = bp::crash::titleSdks(text);
            in.ran = sdks.isEmpty() ? QString() : bp::crash::sdkWordFirmware(sdks.last());
            const auto blocks = bp::crash::fatalBlocks(text);
            for (const auto& b : blocks)
                in.anyException = in.anyException || b.hasException;
            // A log of several games: the build of the one that crashed.
            in.crashed = bp::crash::crashTitle(bp::crash::mainBlock(blocks), in.titles).titleId;
            if (in.crashed.isEmpty() && !in.titles.isEmpty())
                in.crashed = in.titles.last();
            if (!rowResult.isEmpty())
                in.build = bp::crash::buildFromResult(rowResult, QStringLiteral("this session"));
            if (!in.build && !in.crashed.isEmpty() && readRecords)
                in.build = bp::crash::pickBuild(bp::crash::localBuilds(runsDir, in.crashed), in.crashed, in.ran);
        }
        QMetaObject::invokeMethod(qApp, [self, in, logs, key, rowZip] {
            if (self)
                self->explainRead(in, logs, key, rowZip);
        });
    });
}

void BackportPage::explainRead(const ExplainInput& in, const QStringList& logPaths, const QString& rowKey, const QString& rowZip)
{
    m_explainReading = false;
    showEngineState();
    updateButtons();
    auto dropTemp = [this] {
        if (!m_explainTemp.isEmpty())
            QFile::remove(m_explainTemp);
        m_explainTemp.clear();
    };
    if (!in.error.isEmpty()) {
        dropTemp();
        Sheet::message(window(), FW_TR("Explain a console crash"), in.error, Sheet::Icon::Warning);
        return;
    }
    if (in.logs.isEmpty()) {
        dropTemp();
        Sheet::message(window(), FW_TR("Explain a console crash"),
                       FW_TR("No console log was found in that file. Choose the kernel log text file, or the ZIP that the crash "
                             "dump capture (PS5 connect) or the Log Sender wrote."));
        return;
    }
    std::optional<bp::crash::Build> build = in.build;
    QPointer<BackportPage> self(this);
    if (!build && in.anyException) {
        const QString first = in.crashed.isEmpty() ? FW_TR("The log does not say which game crashed.")
                                                    : FW_TR("No build of %1 was found in the PS5 Backport engine's records.").arg(in.crashed);
        const bool choose = Sheet::confirm(window(), FW_TR("Explain a console crash"),
                                           first + QStringLiteral("\n\n")
                                               + FW_TR("Choose the build's record now (its result.json or BACKPORT_MANIFEST.json, or an "
                                                       "Export logs ZIP)? Without it the crash is still explained, but the missing "
                                                       "function cannot be named."),
                                           FW_TR("No"), FW_TR("Choose the record…"), false, Sheet::Icon::Info);
        if (!self)
            return;
        if (choose) {
            const QStringList files = QFileDialog::getOpenFileNames(
                this, FW_TR("Choose the build record (result.json, BACKPORT_MANIFEST.json or a logs ZIP)"), QString(),
                FW_TR("Build record") + QStringLiteral(" (*.json *.zip);;") + FW_TR("All files") + QStringLiteral(" (*)"));
            if (!self)
                return;
            const QList<bp::crash::Build> found = bp::crash::readBuilds(files);
            if (!found.isEmpty())
                build = bp::crash::pickBuild(found, in.crashed, in.ran).value_or(found.last());
        }
    }
    if (!isIdle()) {
        dropTemp();
        idleForNewWork();
        return;
    }
    QString package = build ? build->zip : QString();
    if (package.isEmpty() || !QFileInfo(package).isFile())
        package = rowZip;
    if (!package.isEmpty() && !QFileInfo(package).isFile())
        package.clear();
    QStringList names;
    for (const QString& p : logPaths)
        names << (p == m_explainTemp ? QStringLiteral("PS5 connect kernel log") : QFileInfo(p).fileName());
    log(QStringLiteral("INFO"), QStringLiteral("Explain a console crash: %1").arg(names.join(QStringLiteral(", ")))
                                    + (build ? QStringLiteral(" · build %1 SDK %2").arg(build->titleId).arg(build->targetSdk > 0 ? build->targetSdk : 4)
                                             : QStringLiteral(" · no build record"))
                                    + (package.isEmpty() ? QString() : QStringLiteral(" · with its backport ZIP")));
    m_explainLogs = in.logs;
    m_explainBuild = build;
    startBatch(Kind::Explain, {{bp::crash::explainJob(logPaths, package), rowKey, names.join(QStringLiteral(", "))}});
    if (!isRunning())
        dropTemp(); // refused (PS5 Backport GUI started meanwhile)
}

void BackportPage::explainFinished(const QJsonObject& result)
{
    if (result.value(QStringLiteral("status")).toString() != QLatin1String("DONE")) {
        // The worker failed: the log and the build record still explain most of it.
        const QString headline = result.value(QStringLiteral("headline")).toString();
        log(QStringLiteral("WARN"), QStringLiteral("Explain a console crash: %1").arg(headline.isEmpty() ? QStringLiteral("the worker stopped") : headline));
    }
    for (const auto& [key, label] : {std::pair{"identity_error", "identity error"}, std::pair{"named_error", "named error"}})
        if (const QString e = result.value(QLatin1String(key)).toString(); !e.isEmpty())
            log(QStringLiteral("INFO"), QStringLiteral("    %1: %2").arg(QLatin1String(label), e));
    const auto ex = bp::crash::explain(m_explainLogs, {}, result.value(QStringLiteral("identity")).toObject(),
                                       result.value(QStringLiteral("named")).toArray(), m_explainBuild);
    m_explainLogs.clear();
    m_explainBuild.reset();
    const QStringList lines = bp::crash::reportText(ex);
    log(QStringLiteral("INFO"), bp::crash::explainedLine(ex));
    m_current->setFullText(ex.hasCrash ? FW_TR("Crash explained") : FW_TR("Console log read"));
    QPointer<BackportPage> self(this);
    const int choice = explanationSheet(lines)->exec();
    if (self && choice == 1)
        reportProblem();
}

Sheet* BackportPage::explanationSheet(const QStringList& lines)
{
    // A log without a crash (a refused start, a save-data error) is not called one.
    const bool crash = std::any_of(lines.begin(), lines.end(), [](const QString& l) { return l.startsWith(QLatin1String("Crash:")); });
    auto* s = new Sheet(window(), crash ? FW_TR("Explain a console crash") : FW_TR("Explain a console log"), Sheet::Icon::None, size::dialogWide);
    s->addText((crash ? FW_TR("What stopped the game, from the console log and the PS5 Backport engine's record of the build.")
                      : FW_TR("What the console log says; it has no crash of a game."))
               + u' ' + FW_TR("Nothing was sent anywhere. The text is in English, ready to paste into a report."));
    auto* text = new QTextEdit(s);
    text->setReadOnly(true);
    text->setAccessibleName(FW_TR("Explanation"));
    text->setMinimumHeight(320);
    text->setPlainText(lines.join(u'\n'));
    text->setStyleSheet(QStringLiteral("QTextEdit{background:%1;border:1px solid %2;border-radius:10px;}").arg(hex(color::field_bg), hex(color::border_2)));
    keepLeftToRight(text); // English report text in any language
    s->body()->addWidget(text);
    const QString copied = lines.join(u'\n') + QStringLiteral("\n\n")
        + QStringLiteral("(Explained by exFAT Image Builder with the PS5 Backport engine %1)").arg(QLatin1String(bp::kEngineVersion));
    auto* copy = s->addButton(FW_TR("Copy text"), Sheet::Role::Aside);
    connect(copy, &QPushButton::clicked, s, [this, copy, copied] {
        if (auto* cb = QApplication::clipboard())
            cb->setText(copied);
        copy->setText(FW_TR("Copied"));
        QTimer::singleShot(1500, copy, [copy] { copy->setText(FW_TR("Copy text")); });
        log(QStringLiteral("OK"), QStringLiteral("Crash explanation copied: paste it into your GitHub report."));
    });
    s->addButton(FW_TR("Report a problem…"), Sheet::Role::Safe); // 1
    s->addButton(FW_TR("Close"), Sheet::Role::Close);
    return s;
}

// ---- screenshots -----------------------------------------------------------------------------

QStringList BackportPage::demoStates() const
{
    QStringList states{QStringLiteral("library"), QStringLiteral("running")};
    if (engineHasTest8Tools())
        states << QStringLiteral("crash-explained") << QStringLiteral("extra-builds");
    if (engineHasImportCheck())
        states << QStringLiteral("settings") << QStringLiteral("import-question");
    return states;
}

void BackportPage::applyDemoState(const QString& name)
{
    leaveDemoRun();
    if (auto* s = qobject_cast<Sheet*>(m_demoSheet.data()))
        s->close(-1);
    m_demo = true;
    ++m_scanGen;
    if (m_scanCancel)
        m_scanCancel->store(true);
    setScanning(false);
    m_rowMemory.clear();
    m_model->clear();
    auto add = [this](const QString& id, const QString& title, const QString& ver, const QString& sdk, const QString& fw,
                      const QString& status, const QString& tone, int pct = 0) {
        BackportRow r;
        r.game.path = QStringLiteral("D:\\Games\\%1 %2").arg(id, title);
        r.game.key = r.game.path.toLower();
        r.game.titleId = id;
        r.game.title = title;
        r.game.version = ver;
        r.game.sdk = sdk;
        r.game.fw = fw;
        r.status = status;
        r.tone = tone;
        r.pct = pct;
        m_model->append(r);
    };
    add(QStringLiteral("PPSA18391"), QStringLiteral("Afterdream"), QStringLiteral("02.000.000"), QStringLiteral("8.00"), QStringLiteral("8.00"),
        QStringLiteral("Ready"), QStringLiteral("idle"));
    add(QStringLiteral("PPSA09232"), QStringLiteral("Ghost Song"), QStringLiteral("01.005.000"), QStringLiteral("6.00"), QStringLiteral("6.00"),
        name == QLatin1String("running") ? QStringLiteral("Patching, signing and packaging") : QStringLiteral("Ready"),
        name == QLatin1String("running") ? QStringLiteral("busy") : QStringLiteral("idle"), 50);
    add(QStringLiteral("PPSA27500"), QStringLiteral("ONE PIECE Pirate Warriors 4"), QStringLiteral("01.003.000"), QStringLiteral("9.00"),
        QStringLiteral("9.00"), name == QLatin1String("running") ? QStringLiteral("Done") : QStringLiteral("Ready"),
        name == QLatin1String("running") ? QStringLiteral("good") : QStringLiteral("idle"));
    add(QStringLiteral("PPSA10528"), QStringLiteral("Prince of Persia The Lost Crown"), QStringLiteral("01.000.003"), QStringLiteral("7.00"),
        QStringLiteral("7.00"), QStringLiteral("Already backported"), QStringLiteral("warn"));
    m_model->rows()[3].checked = false;
    m_settings.scanRoots = QStringList{QStringLiteral("D:\\Games")};
    m_outField->setPath(QStringLiteral("D:\\Backports"));
    m_bakField->setPath(QStringLiteral("D:\\Backports Backups"));
    setState(FW_TR("Ready"), Tone::Ok);
    m_engineBar->hide();
    m_engineLine->setText(engineLine(QLatin1String(bp::kEngineRevision))); // the pinned engine's own words
    if (name == QLatin1String("running")) {
        // The run state of a real run (Cancel in the header, the run's line in
        // the status bar), entered through its one gate; no worker is started
        // and nothing is written (m_demo).
        if (isIdle() && enterRunning(Kind::Backport)) {
            m_demoRun = true;
            setState(FW_TR("Running"), Tone::Info);
        }
        m_bar->setFraction(0.42);
        m_percent->setText(QStringLiteral("42%"));
        // The live run's words (runNext()); the stage is the engine's own text.
        m_current->setFullText(FW_TR("Processing: %1 (%2)  \u2014  game %3 of %4").arg(QStringLiteral("Ghost Song"), QStringLiteral("PPSA09232")).arg(2).arg(3));
        m_stage->setFullText(QStringLiteral("Patching, signing and packaging\u2026"));
        log(QStringLiteral("INFO"), QStringLiteral("Starting 3 games: SDK 4 (FW 4.00+)"));
        log(QStringLiteral("OK"), QStringLiteral("ONE PIECE Pirate Warriors 4 (PPSA27500): Done \u2014 Backport files created. Not yet tested on a console."));
        log(QStringLiteral("OK"), QStringLiteral("    Backport ZIP: D:\\Backports\\FW 4xx PPSA27500 ONE PIECE (01.003.000) backport files.zip"));
        log(QStringLiteral("INFO"), QStringLiteral("PPSA09232: Patching, signing and packaging"));
    }
    if (name == QLatin1String("crash-explained")) {
        // The explanation of a specimen console log: a game that called a
        // function its firmware lacks, the call stack naming it (as the
        // engine's explain job names it), the build's record ranking the rest.
        const QString klog = QStringLiteral(
            "<118>[Syscore App] createApp PPSA09232\n"
            "<118>SDK vesion: PS4:00000000 PPR:04000031\n"
            "[PFAuthClient][ERROR] 0x80410131\n"
            "# A user thread receives a fatal signal\n"
            "# signal: 11 (SIGSEGV)\n"
            "# exception: 0xa0020101 (PRX_NOT_RESOLVED_FUNCTION)\n"
            "# thread name: GameMain\n"
            "# proc name: eboot.bin\n"
            "# backtrace:\n"
            "# 0000000800012345\n"
            "# dynamic libraries:\n"
            "# /app0/eboot.bin\n"
            "#   xotext: 0000000800000000:0000000800100000\n");
        const QJsonArray missing{
            QJsonObject{{QStringLiteral("nid"), QStringLiteral("La9uyZv4Kvw")}, {QStringLiteral("name"), QStringLiteral("sceKernelGetLowEnergyCpuMask")},
                        {QStringLiteral("library"), QStringLiteral("libkernel")}, {QStringLiteral("missing_from"), QStringLiteral("4.00")},
                        {QStringLiteral("missing_to"), QStringLiteral("12.60")}, {QStringLiteral("used_by"), QJsonArray{QStringLiteral("eboot.bin")}}},
            QJsonObject{{QStringLiteral("nid"), QStringLiteral("q3XgFm0vYVM")}, {QStringLiteral("name"), QStringLiteral("sceAudioOut2PortSetAttributes")},
                        {QStringLiteral("library"), QStringLiteral("libSceAudioOut2")}, {QStringLiteral("missing_from"), QStringLiteral("4.00")},
                        {QStringLiteral("missing_to"), QStringLiteral("7.61")}, {QStringLiteral("used_by"), QJsonArray{QStringLiteral("sce_module/libfmod.prx")}}}};
        bp::crash::Build b;
        b.source = QStringLiteral("this session");
        b.titleId = QStringLiteral("PPSA09232");
        b.title = QStringLiteral("Ghost Song");
        b.version = QStringLiteral("01.005.000");
        b.targetSdk = 4;
        b.missing = missing;
        const QJsonObject identity{{QStringLiteral("firmware"), QJsonObject{{QStringLiteral("value"), QStringLiteral("7.61")}}},
                                   {QStringLiteral("model"), QJsonObject{{QStringLiteral("value"), QStringLiteral("BASE")}}}};
        const QJsonArray named{QJsonObject{{QStringLiteral("member"), QStringLiteral("eboot.bin")}, {QStringLiteral("offset"), QStringLiteral("0x12345")},
                                           {QStringLiteral("nid"), QStringLiteral("La9uyZv4Kvw")}, {QStringLiteral("via"), QStringLiteral("call into the import stub")},
                                           {QStringLiteral("name"), QStringLiteral("sceKernelGetLowEnergyCpuMask")}}};
        const auto ex = bp::crash::explain({{QStringLiteral("klog.txt"), klog}}, {}, identity, named, b);
        auto* s = explanationSheet(bp::crash::reportText(ex));
        s->open();
        m_demoSheet = s;
    } else if (name == QLatin1String("extra-builds")) {
        // The chooser, with two SDK builds and the PS5 Pro build ticked.
        ExtraBuilds pick;
        pick.sdks = {9, 12};
        pick.pro = true;
        m_extra = pick;
        updateExtraButton();
        updateModeLine();
        QList<QCheckBox*> boxes;
        QCheckBox* pro = nullptr;
        auto* s = extraBuildsSheet(window(), pick, &boxes, &pro);
        s->open();
        m_demoSheet = s;
    } else if (name == QLatin1String("import-question")) {
        // The question before a game whose imports a firmware lacks is built.
        auto* s = importQuestionSheet(QStringLiteral("Ghost Song"),
                                      {{QStringLiteral("verdict"), QLatin1String(bp::importcheck::kAtRisk)},
                                       {QStringLiteral("summary"), QStringLiteral("Import check: 2 functions this game imports are missing on FW 4.00 to 7.61")},
                                       {QStringLiteral("sdk_hint"), QJsonObject{{QStringLiteral("sdk"), 8}, {QStringLiteral("possible"), true}}}},
                                      true);
        s->open();
        m_demoSheet = s;
    }
    // The Backport settings with everything in them open, or closed as usual.
    const bool showSettings = name == QLatin1String("settings");
    for (auto* d : m_settingsCard->findChildren<Disclosure*>())
        d->setExpanded(showSettings);
    if (showSettings)
        QTimer::singleShot(0, this, [this] {
            scrollArea()->verticalScrollBar()->setValue(m_settingsCard->mapTo(scrollArea()->widget(), QPoint(0, 0)).y() - space::sm);
        });
    setScanText(FW_TR("Last scan %1").arg(QTime(14, 2).toString(QStringLiteral("HH:mm")))); // the live line's words
    updateButtons();
    updateLibraryState();
    updateStats();
    emit statusContextChanged(); // the run's line, as a progress event sends it
}

// A running demo goes back to idle the way a run ends: through setRunState(),
// then the engine badge instead of "Running".
void BackportPage::leaveDemoRun()
{
    if (!m_demoRun)
        return;
    m_demoRun = false;
    setRunState(RunState::Idle);
    showEngineState();
}

void BackportPage::clearDemoState()
{
    if (auto* s = qobject_cast<Sheet*>(m_demoSheet.data()))
        s->close(-1);
    if (!m_demo)
        return;
    leaveDemoRun();
    m_extra = {}; // the chooser's demo ticked some
    updateExtraButton();
    updateModeLine();
    for (auto* d : m_settingsCard->findChildren<Disclosure*>())
        d->setExpanded(false);
    scrollArea()->verticalScrollBar()->setValue(0);
    m_model->clear();
    m_settings = mayReadSharedFiles() ? bp::loadSettings() : bp::Settings();
    m_suppressSave = true;
    m_outField->setPath(m_settings.outputDir);
    m_bakField->setPath(m_settings.backupDir);
    m_suppressSave = false;
    m_demo = false;
    showEngineState(); // every demo state shows the badge as "Ready"
    m_bar->setFraction(0);
    m_percent->clear();
    m_current->setFullText(progressPlaceholder());
    m_stage->setFullText({});
    updateButtons();
    updateLibraryState();
    updateStats();
    emit statusContextChanged();
}

} // namespace fw::pages
