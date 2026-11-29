#include "engines/fpkg/DlcInclude.h"

#include "core/FileUtil.h"
#include "engines/fpkg/ContentNaming.h"
#include "engines/fpkg/DumpRules.h"
#include "engines/fpkg/ParamJson.h"
#include "engines/fpkg/SourceScanner.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>

namespace fw::fpkg {

namespace {

QString native(const QString& p) { return QDir::toNativeSeparators(p); }

// addcont<N> -> N; -1 for any other name.
int addcontNumber(const QString& name)
{
    static const QRegularExpression re(QStringLiteral("^addcont([0-9]+)$"), QRegularExpression::CaseInsensitiveOption);
    const auto m = re.match(name);
    if (!m.hasMatch())
        return -1;
    bool ok = false;
    const int n = m.captured(1).toInt(&ok);
    return ok ? n : -1;
}

} // namespace

Result<std::vector<DlcFolder>> readDlcFolders(const QStringList& folders)
{
    std::vector<DlcFolder> out;
    for (const QString& raw : folders) {
        const QString f = raw.trimmed();
        if (f.isEmpty())
            continue;
        const QFileInfo fi(f);
        if (!fi.isDir())
            return Error(ErrorCode::NotFound, QStringLiteral("The DLC folder %1 does not exist.").arg(native(f)));
        const QString abs = QDir::cleanPath(fi.absoluteFilePath());
        for (const DlcFolder& d : out)
            if (isSameOrInside(abs, d.folder) || isSameOrInside(d.folder, abs))
                return Error(ErrorCode::InvalidArgument,
                             isSameOrInside(abs, d.folder) && isSameOrInside(d.folder, abs)
                                 ? QStringLiteral("The DLC folder %1 is listed twice.").arg(native(abs))
                                 : QStringLiteral("The DLC folders %1 and %2 contain one another. Choose each DLC's own folder.")
                                       .arg(native(d.folder), native(abs)));
        const QString pj = findPathCaseInsensitive(abs, QStringLiteral("sce_sys/param.json"), false);
        if (pj.isEmpty())
            return Error(ErrorCode::NotFound,
                         QStringLiteral("The DLC folder %1 has no sce_sys/param.json, so its Content ID is not known. Choose "
                                        "the DLC's own folder (the one that holds sce_sys), as Image tools extracts it "
                                        "from the DLC package.").arg(native(abs)));
        auto prm = readParamJson(pj);
        if (!prm.ok())
            return Error(ErrorCode::CorruptData,
                         QStringLiteral("The param.json of the DLC folder %1 cannot be read: %2").arg(native(abs), prm.error().message));
        const QString cid = prm->value(QStringLiteral("contentId")).toString().trimmed();
        if (cid.isEmpty())
            return Error(ErrorCode::CorruptData,
                         QStringLiteral("The param.json of the DLC folder %1 names no Content ID (contentId).").arg(native(abs)));
        if (!isValidContentId(cid))
            return Error(ErrorCode::CorruptData,
                         QStringLiteral("\"%1\" in the param.json of the DLC folder %2 is not a DLC Content ID (for example "
                                        "UP0000-PPSA00000_00-DLCNAME000000001).").arg(cid, native(abs)));
        for (const DlcFolder& d : out)
            if (d.contentId == cid)
                return Error(ErrorCode::AlreadyExists,
                             QStringLiteral("The DLC folders %1 and %2 are the same DLC (%3). Keep one of them.")
                                 .arg(native(d.folder), native(abs), cid));
        out.push_back({abs, cid, paramTitle(prm.value())});
    }
    return out;
}

bool hasDlcEmulatorModules(const QString& gameRoot)
{
    for (const QString& dir : {QStringLiteral("fakelib"), QStringLiteral("fakelib2")})
        for (const QString& name : {QStringLiteral("libSceAppContent.sprx"), QStringLiteral("libSceAppContent.prx")})
            if (!findPathCaseInsensitive(gameRoot, dir + u'/' + name, false).isEmpty())
                return true;
    return false;
}

Result<DlcPlan> planDlcMounts(const QString& gameRoot, const QString& gameContentId, const std::vector<DlcFolder>& dlc,
                              bool keepDlcEmulator)
{
    DlcPlan plan;
    if (dlc.empty())
        return plan;
    if (!keepDlcEmulator)
        return Error(ErrorCode::InvalidArgument,
                     QStringLiteral("DLC folders are packed through the DLC emulator, but \"Keep the DLC emulator\" is off "
                                    "for this build, so dlc_emu.ini and its modules would be left out. Turn it on (Settings "
                                    "› FPKG › Files, or this build's options), or remove the DLC folders."));
    const QString game = QDir::cleanPath(QFileInfo(gameRoot).absoluteFilePath());
    if (!hasDlcEmulatorModules(game))
        return Error(ErrorCode::DependencyMissing,
                     QStringLiteral("The game has no DLC emulator modules in fakelib (libSceAppContent.sprx), so it would not "
                                    "see the DLC. Add them first: the Backport tab's Add DLC… adds the dlc_emu libraries, "
                                    "or copy the dump's own dlc_emu files into the game's fakelib folder. Then build again."));
    for (const DlcFolder& d : dlc) {
        if (isSameOrInside(d.folder, game))
            return Error(ErrorCode::InvalidArgument,
                         QStringLiteral("The DLC folder %1 is inside the game folder, so it is packed with the game already. "
                                        "List it in dlc_emu.ini instead (Library › DLC emulator), or move it out of the "
                                        "game folder.").arg(native(d.folder)));
        if (isSameOrInside(game, d.folder))
            return Error(ErrorCode::InvalidArgument,
                         QStringLiteral("The DLC folder %1 contains the game. Choose the DLC's own folder.").arg(native(d.folder)));
        if (!gameContentId.isEmpty() && d.contentId == gameContentId)
            return Error(ErrorCode::InvalidArgument,
                         QStringLiteral("The folder %1 is the game itself (%2), not a DLC.").arg(native(d.folder), d.contentId));
        const QString gameTitle = titleIdOf(gameContentId);
        if (!gameTitle.isEmpty() && titleIdOf(d.contentId) != gameTitle)
            plan.warnings << QStringLiteral("The DLC %1 (%2) belongs to %3, not to this game (%4). The game may not see it.")
                                 .arg(d.contentId, native(d.folder), titleIdOf(d.contentId), gameTitle);
    }

    // The game's own dlc_emu.ini (kept, the new entries go after it).
    QByteArray existing;
    int next = 0;
    const QString iniPath = findPathCaseInsensitive(game, QStringLiteral("dlc_emu.ini"), false);
    if (!iniPath.isEmpty()) {
        QFile f(toLongPath(iniPath));
        if (!f.open(QIODevice::ReadOnly))
            return Error(ErrorCode::IoError, QStringLiteral("The game's dlc_emu.ini cannot be read."), f.errorString());
        if (f.size() > kDlcEmuIniLimitBytes)
            return Error(ErrorCode::Unsupported,
                         QStringLiteral("The game's dlc_emu.ini is larger than 32 KiB, the DLC emulator's limit; no DLC can be "
                                        "added to it."));
        existing = f.readAll();
        plan.gameHasDlcEmuIni = true;
        const DlcEmuIni ini = parseDlcEmuIni(existing);
        for (const DlcEmuEntry& e : ini.allEntries) {
            for (const DlcFolder& d : dlc)
                if (e.contentId.compare(d.contentId, Qt::CaseInsensitive) == 0)
                    return Error(ErrorCode::AlreadyExists,
                                 QStringLiteral("The game's dlc_emu.ini already lists %1%2. Remove the DLC folder %3 from the "
                                                "list, or that entry from dlc_emu.ini (Library › DLC emulator).")
                                     .arg(d.contentId,
                                          e.mountPoint.isEmpty() ? QString() : QStringLiteral(" (mount point %1)").arg(e.mountPoint),
                                          native(d.folder)));
            next = std::max(next, addcontNumber(e.mountFolder()) + 1);
        }
    }
    // Every addcont<N> at the game's top (a folder, or a file of that name).
    for (const QString& n : QDir(game).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System))
        next = std::max(next, addcontNumber(n) + 1);

    for (const DlcFolder& d : dlc) {
        if (next > kMaxDlcMountNumber)
            return Error(ErrorCode::Unsupported,
                         QStringLiteral("The DLC folder %1 would be addcont%2, but the DLC emulator's mount points end at "
                                        "addcont%3 (15 characters). Pack fewer DLC with this game.")
                             .arg(native(d.folder))
                             .arg(next)
                             .arg(kMaxDlcMountNumber));
        DlcMount m;
        m.folder = d.folder;
        m.contentId = d.contentId;
        m.title = d.title;
        m.mountFolder = QStringLiteral("addcont%1").arg(next++);
        plan.mounts.push_back(m);
    }
    plan.dlcEmuIni = dlcEmuIniWith(existing, plan.mounts);
    if (plan.dlcEmuIni.size() > kDlcEmuIniLimitBytes)
        return Error(ErrorCode::Unsupported,
                     QStringLiteral("dlc_emu.ini with the added DLC would be %1 bytes, over the DLC emulator's 32 KiB limit.")
                         .arg(plan.dlcEmuIni.size()));
    return plan;
}

QByteArray dlcEmuIniWith(const QByteArray& existing, const std::vector<DlcMount>& mounts)
{
    QByteArray out = existing;
    if (mounts.empty())
        return out;
    const bool lfOnly = existing.contains('\n') && !existing.contains("\r\n");
    const QByteArray nl = lfOnly ? QByteArray("\n") : QByteArray("\r\n");
    // Only blank space (or a BOM) so far: nothing to keep apart from.
    QByteArray body = existing;
    if (body.startsWith("\xEF\xBB\xBF"))
        body.remove(0, 3);
    if (!body.trimmed().isEmpty()) {
        if (!out.endsWith('\n'))
            out += nl;
        if (!out.endsWith(nl + nl) && !out.endsWith("\n\n"))
            out += nl;
    }
    QList<QByteArray> blocks;
    for (const DlcMount& m : mounts)
        blocks << QByteArray("[PSAC]") + nl + "content_id=" + m.contentId.toUtf8() + nl + "download_status=INSTALLED" + nl
                      + "mount_point=" + m.mountPoint().toUtf8() + nl;
    out += blocks.join(nl);
    return out;
}

} // namespace fw::fpkg
