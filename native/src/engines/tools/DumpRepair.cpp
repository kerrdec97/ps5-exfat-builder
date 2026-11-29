#include "engines/tools/DumpRepair.h"

#include "core/FileUtil.h"
#include "engines/tools/DumpCheck.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QRegularExpression>

#include <algorithm>

namespace fw::tools {

namespace {

// Files the dump needs again from the original: the game cannot be backported
// (or started) without them.
const QStringList& blockingCodes()
{
    static const QStringList c = {QStringLiteral("eboot-missing"),   QStringLiteral("eboot-empty"),     QStringLiteral("param-missing"),
                                  QStringLiteral("param-unreadable"), QStringLiteral("param-incomplete"), QStringLiteral("exec-encrypted"),
                                  QStringLiteral("exec-compressed"), QStringLiteral("exec-truncated"),  QStringLiteral("exec-malformed"),
                                  QStringLiteral("exec-empty"),      QStringLiteral("exec-unreadable")};
    return c;
}
// Files worth taking again that do not stop a backport.
const QStringList& optionalCopyCodes()
{
    static const QStringList c = {QStringLiteral("icon-missing")};
    return c;
}
// Names and folders only the user can put right (renaming a game's files would break it).
const QStringList& byHandCodes()
{
    static const QStringList c = {QStringLiteral("bad-name"), QStringLiteral("case-collision"), QStringLiteral("folder-unreadable")};
    return c;
}

bool unfinishedLedgerState(const QString& s)
{
    return s == QLatin1String("IN_PROGRESS") || s == QLatin1String("ROLLBACK_INCOMPLETE") || s == QLatin1String("RESTORING");
}

// "9.00" -> (9, 0); (-1, -1) when it is not a version.
std::pair<int, int> majorMinor(const QString& v)
{
    static const QRegularExpression re(QStringLiteral("^\\s*(\\d+)(?:\\.(\\d+))?"));
    const auto m = re.match(v);
    if (!m.hasMatch())
        return {-1, -1};
    return {m.captured(1).toInt(), m.captured(2).isEmpty() ? 0 : m.captured(2).toInt()};
}

QJsonArray pairsToJson(const QList<QPair<QString, QString>>& pairs)
{
    QJsonArray a;
    for (const auto& [path, why] : pairs)
        a.append(QJsonObject{{QStringLiteral("path"), path}, {QStringLiteral("why"), why}});
    return a;
}

QStringList strings(const QJsonValue& v)
{
    QStringList out;
    for (const QJsonValue& x : v.toArray())
        out << x.toString();
    return out;
}

TrashFunction& trashOverride()
{
    static TrashFunction fn;
    return fn;
}

bool systemTrash(const QString& path, QString* error)
{
    // Never a deletion: on Windows Qt stops the shell operation when the item
    // would be deleted rather than recycled (a drive without a Recycle Bin,
    // an item too large for it); elsewhere only renames and links are used.
    QFile f(path);
    if (f.moveToTrash())
        return true;
    if (error)
        *error = f.errorString();
    return false;
}

} // namespace

QJsonObject RepairIssue::toJson() const
{
    QJsonObject o{{QStringLiteral("code"), code}, {QStringLiteral("message"), message}, {QStringLiteral("count"), count},
                  {QStringLiteral("blocking"), blocking}};
    if (!path.isEmpty())
        o.insert(QStringLiteral("path"), path);
    return o;
}

RepairIssue RepairIssue::fromJson(const QJsonObject& o)
{
    RepairIssue i;
    i.code = o.value(QStringLiteral("code")).toString();
    i.path = o.value(QStringLiteral("path")).toString();
    i.message = o.value(QStringLiteral("message")).toString();
    i.count = o.value(QStringLiteral("count")).toInteger(1);
    i.blocking = o.value(QStringLiteral("blocking")).toBool();
    return i;
}

bool DumpRepairPlan::blocked() const
{
    return std::any_of(needsCopy.begin(), needsCopy.end(), [](const RepairIssue& i) { return i.blocking; });
}

QJsonObject DumpRepairPlan::toJson() const
{
    QJsonArray copy, hand;
    for (const RepairIssue& i : needsCopy)
        copy.append(i.toJson());
    for (const RepairIssue& i : byHand)
        hand.append(i.toJson());
    return QJsonObject{{QStringLiteral("folder"), folder},
                       {QStringLiteral("gameFolder"), gameFolder},
                       {QStringLiteral("title"), title},
                       {QStringLiteral("ps5"), ps5},
                       {QStringLiteral("severalGames"), severalGames},
                       {QStringLiteral("junk"), QJsonArray::fromStringList(junk)},
                       {QStringLiteral("junkCount"), junkCount},
                       {QStringLiteral("junkComplete"), junkComplete},
                       {QStringLiteral("restore"), restore},
                       {QStringLiteral("backupRun"), backupRun},
                       {QStringLiteral("backport"), backport},
                       {QStringLiteral("firmware"), firmware},
                       {QStringLiteral("targetSdk"), targetSdk},
                       {QStringLiteral("gameSdk"), gameSdk},
                       {QStringLiteral("requiredFirmware"), requiredFirmware},
                       {QStringLiteral("backportNote"), backportNote},
                       {QStringLiteral("needsCopy"), copy},
                       {QStringLiteral("byHand"), hand}};
}

DumpRepairPlan DumpRepairPlan::fromJson(const QJsonObject& o)
{
    DumpRepairPlan p;
    p.folder = o.value(QStringLiteral("folder")).toString();
    p.gameFolder = o.value(QStringLiteral("gameFolder")).toString();
    p.title = o.value(QStringLiteral("title")).toString();
    p.ps5 = o.value(QStringLiteral("ps5")).toBool();
    p.severalGames = o.value(QStringLiteral("severalGames")).toBool();
    p.junk = strings(o.value(QStringLiteral("junk")));
    p.junkCount = o.value(QStringLiteral("junkCount")).toInteger();
    p.junkComplete = o.value(QStringLiteral("junkComplete")).toBool(true);
    p.restore = o.value(QStringLiteral("restore")).toBool();
    p.backupRun = o.value(QStringLiteral("backupRun")).toString();
    p.backport = o.value(QStringLiteral("backport")).toBool();
    p.firmware = o.value(QStringLiteral("firmware")).toInt(kRepairMinSdk);
    p.targetSdk = o.value(QStringLiteral("targetSdk")).toInt(kRepairMinSdk);
    p.gameSdk = o.value(QStringLiteral("gameSdk")).toString();
    p.requiredFirmware = o.value(QStringLiteral("requiredFirmware")).toString();
    p.backportNote = o.value(QStringLiteral("backportNote")).toString();
    for (const QJsonValue& v : o.value(QStringLiteral("needsCopy")).toArray())
        p.needsCopy.push_back(RepairIssue::fromJson(v.toObject()));
    for (const QJsonValue& v : o.value(QStringLiteral("byHand")).toArray())
        p.byHand.push_back(RepairIssue::fromJson(v.toObject()));
    return p;
}

int repairTargetSdk(int firmware, const QString& gameSdk)
{
    int target = std::clamp(firmware, kRepairMinSdk, kRepairMaxSdk);
    if (const int own = majorMinor(gameSdk).first; own > 0 && own < target)
        target = std::max(kRepairMinSdk, own);
    return target;
}

bool runsOnFirmware(const QString& required, int firmware)
{
    const auto [major, minor] = majorMinor(required);
    if (major <= 0)
        return false;
    // The console is on firmware.xx, which may be firmware.00.
    return major < firmware || (major == firmware && minor == 0);
}

DumpRepairPlan planDumpRepair(const QJsonObject& d, const RepairContext& context)
{
    DumpRepairPlan p;
    const QJsonObject facts = d.value(QStringLiteral("facts")).toObject();
    const QJsonObject byCode = d.value(QStringLiteral("counts")).toObject().value(QStringLiteral("byCode")).toObject();
    const QJsonObject repair = d.value(QStringLiteral("repair")).toObject();
    p.folder = QDir::fromNativeSeparators(d.value(QStringLiteral("folder")).toString());
    const QString gameRel = facts.value(QStringLiteral("gameFolder")).toString();
    p.gameFolder = gameRel.isEmpty() ? p.folder : QDir::cleanPath(p.folder + u'/' + gameRel);
    p.title = facts.value(QStringLiteral("title")).toString().trimmed();
    if (p.title.isEmpty())
        p.title = facts.value(QStringLiteral("titleId")).toString().trimmed();
    if (p.title.isEmpty())
        p.title = QFileInfo(p.gameFolder).fileName();
    p.ps5 = facts.value(QStringLiteral("platform")).toString() == QLatin1String("PS5");
    p.firmware = std::clamp(context.firmware, kRepairMinSdk, kRepairMaxSdk);
    p.gameSdk = facts.value(QStringLiteral("paramSdk")).toString();
    p.requiredFirmware = facts.value(QStringLiteral("requiredFirmware")).toString();
    p.targetSdk = repairTargetSdk(p.firmware, p.gameSdk);
    if (byCode.value(QStringLiteral("several-games")).toInteger() > 0) {
        p.severalGames = true;
        p.backportNote = QStringLiteral("This folder holds several games: check and repair each game by itself.");
        return p;
    }

    // 1. Junk: exactly the paths the check kept.
    p.junk = strings(repair.value(QStringLiteral("junk")));
    p.junkCount = std::max<qint64>(byCode.value(QStringLiteral("junk-files")).toInteger(), p.junk.size());
    p.junkComplete = repair.value(QStringLiteral("junkComplete")).toBool(true) && p.junkCount == p.junk.size();

    // 3. What the repair cannot do, as the check listed it.
    for (const QJsonValue& v : d.value(QStringLiteral("findings")).toArray()) {
        const QJsonObject f = v.toObject();
        const QString code = f.value(QStringLiteral("code")).toString();
        const bool blocking = blockingCodes().contains(code);
        const bool hand = byHandCodes().contains(code);
        if (!blocking && !hand && !optionalCopyCodes().contains(code))
            continue;
        RepairIssue i;
        i.code = code;
        i.path = f.value(QStringLiteral("path")).toString();
        i.message = f.value(QStringLiteral("message")).toString();
        i.count = std::max<qint64>(1, byCode.value(code).toInteger());
        i.blocking = blocking;
        (hand ? p.byHand : p.needsCopy).push_back(i);
    }

    // 2. Backport state. A dump this app's engine changed is put back from
    // its backup first; one another tool changed (or this app without a
    // backup) needs its original files again.
    const QString state = facts.value(QStringLiteral("backportState")).toString();
    const bool halfDone = byCode.value(QStringLiteral("fakelib-eboot-not-signed")).toInteger() > 0 || unfinishedLedgerState(context.ledgerState);
    const bool modified = p.ps5 && (state == QLatin1String("backported") || state == QLatin1String("retagged") || halfDone || !context.ledgerState.isEmpty());
    if (modified) {
        if (!context.backupRun.isEmpty()) {
            p.restore = true;
            p.backupRun = context.backupRun;
        } else {
            RepairIssue i;
            i.code = QStringLiteral("backport-no-backup");
            i.blocking = true;
            i.message = state == QLatin1String("retagged")
                ? QStringLiteral("The executables were re-tagged by another tool and this app holds no backup of the originals: take "
                                 "eboot.bin, the other executables and sce_sys/param.json again from the original dump.")
                : QStringLiteral("The dump carries a backport (or part of one) that this app holds no backup of: take eboot.bin, the "
                                 "other executables and sce_sys/param.json again from the original dump, and remove the fakelib folder.");
            p.needsCopy.insert(p.needsCopy.begin(), i);
        }
    }
    if (!p.ps5)
        p.backportNote = QStringLiteral("Only PS5 games are backported.");
    else if (p.blocked())
        p.backportNote = QStringLiteral("Not backported: the dump needs new copies of the files listed first.");
    else if (!context.backport)
        p.backportNote = QStringLiteral("Backport left out.");
    else if (runsOnFirmware(p.requiredFirmware, p.firmware))
        p.backportNote = QStringLiteral("No backport needed: the game needs firmware %1, a console on %2.xx runs it as it is.")
                             .arg(p.requiredFirmware)
                             .arg(p.firmware);
    else
        p.backport = true;
    return p;
}

void setTrashFunctionForTests(TrashFunction fn) { trashOverride() = std::move(fn); }

QJsonObject TidyResult::toJson() const
{
    return QJsonObject{{QStringLiteral("moved"), QJsonArray::fromStringList(moved)},
                       {QStringLiteral("left"), pairsToJson(left)},
                       {QStringLiteral("skipped"), pairsToJson(skipped)}};
}

Result<TidyResult> moveJunkToTrash(const QString& folderIn, const QStringList& paths, const CancellationToken& token,
                                   ProgressReporter* progress, const Log& log)
{
    const QString root = QDir::cleanPath(QFileInfo(folderIn).absoluteFilePath());
    if (folderIn.trimmed().isEmpty() || !QFileInfo(root).isDir())
        return Error(ErrorCode::NotFound, QStringLiteral("The folder %1 does not exist.").arg(QDir::toNativeSeparators(folderIn)));
    const TrashFunction trash = trashOverride() ? trashOverride() : TrashFunction(systemTrash);
    if (progress)
        progress->begin(QStringLiteral("Tidying"), qint64(paths.size()), 0, false);
    TidyResult r;
    const auto skip = [&](const QString& rel, const QString& why) {
        r.skipped.append({rel, why});
        log.info(QStringLiteral("Left alone: %1 (%2)").arg(rel, why));
    };
    for (const QString& relIn : paths) {
        if (!token.checkpoint())
            return Error::cancelled();
        if (progress) {
            progress->setCurrentItem(relIn);
            progress->advance(1);
        }
        const QString rel = QDir::cleanPath(QDir::fromNativeSeparators(relIn));
        // Inside the folder, by a path the check could have written.
        bool outside = rel.isEmpty() || rel == QLatin1String(".") || QDir::isAbsolutePath(rel) || rel == QLatin1String("..")
            || rel.startsWith(QLatin1String("../"));
#ifdef Q_OS_WIN
        outside = outside || rel.contains(u':'); // a drive or an alternate data stream
#endif
        if (outside) {
            skip(relIn, QStringLiteral("not a path inside the dump"));
            continue;
        }
        const QStringList parts = rel.split(u'/');
        const QString name = parts.last();
        const QString abs = root + u'/' + rel;
        const QFileInfo fi(abs);
        if (!fi.exists() && !fi.isSymLink()) {
            skip(rel, QStringLiteral("no longer there"));
            continue;
        }
        // Never through a link or junction: what it points at is not the dump's.
        bool linked = false;
        QString walk = root;
        for (const QString& part : parts) {
            walk += u'/' + part;
            if (isJunctionOrSymlink(walk)) {
                linked = true;
                break;
            }
        }
        if (linked) {
            skip(rel, QStringLiteral("a link or junction, or inside one"));
            continue;
        }
        const bool junkName = fi.isDir() ? isJunkFolderName(name) : isJunkFileName(name);
        if (!junkName) {
            skip(rel, QStringLiteral("not junk"));
            continue;
        }
        QString why;
        if (!trash(QDir::toNativeSeparators(abs), &why)) {
            if (why.isEmpty())
                why = QStringLiteral("the system did not move it");
            r.left.append({rel, why});
            log.warn(QStringLiteral("Left in place: %1 could not be moved to the trash (%2)").arg(rel, why));
            continue;
        }
        if (QFileInfo::exists(abs)) { // reported moved, yet still there
            r.left.append({rel, QStringLiteral("it is still in the folder")});
            log.warn(QStringLiteral("Left in place: %1 is still in the folder after it was moved to the trash").arg(rel));
            continue;
        }
        r.moved << rel;
        log.info(QStringLiteral("Moved to the trash: %1").arg(rel));
    }
    if (progress)
        progress->flush();
    return r;
}

} // namespace fw::tools
