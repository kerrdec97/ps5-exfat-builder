#include "engines/integration/BackportStage.h"

#include "core/FileUtil.h"
#include "core/FsLinks.h"
#include "core/Zip.h"
#include "engines/fpkg/BackportUpdate.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QRandomGenerator>

#include <atomic>
#include <map>
#include <memory>
#include <vector>

namespace fw::integration {

namespace {

std::atomic_bool g_noLinks{false};
QString g_noLinksIn; // tests: a folder no hard link can be made in (another drive)

QString native(const QString& p) { return QDir::toNativeSeparators(p); }

QString randomHex(int chars)
{
    QString s;
    while (s.size() < chars)
        s += QString::number(QRandomGenerator::global()->generate(), 16);
    return s.left(chars);
}

// The key two relative paths share when the file system takes them for one
// name: Windows and macOS compare names without regard to case.
QString pathKey(const QString& rel)
{
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    return rel.toLower();
#else
    return rel;
#endif
}

bool isLink(const QFileInfo& fi) { return fi.isSymLink() || isJunctionOrSymlink(fi.absoluteFilePath()); }

// A read-only file is copied, never linked, on Windows: removing a link to it
// would mean clearing the read-only attribute the original shares.
bool mustCopy(const QFileInfo& fi)
{
#ifdef Q_OS_WIN
    return !fi.isWritable();
#else
    Q_UNUSED(fi);
    return false;
#endif
}

// The first file of the game a hard link can be tried with.
QString sampleFile(const QString& game)
{
    const QString eboot = QDir(game).filePath(QStringLiteral("eboot.bin"));
    if (QFileInfo(eboot).isFile() && !mustCopy(QFileInfo(eboot)))
        return eboot;
    QDirIterator it(game, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    for (int n = 0; it.hasNext() && n < 1000; ++n) {
        it.next();
        if (!mustCopy(it.fileInfo()) && !isLink(it.fileInfo()))
            return it.filePath();
    }
    return {};
}

// The folder itself, or the nearest one above it that exists.
QString existingFolder(const QString& dir)
{
    QString p = QDir::cleanPath(QFileInfo(dir).absoluteFilePath());
    while (!p.isEmpty() && !QFileInfo(p).isDir()) {
        const QString up = QFileInfo(p).absolutePath();
        if (up == p)
            return {};
        p = up;
    }
    return p;
}

// True when a hard link from `sample` can be made in `dir` (made and removed).
bool canLinkInto(const QString& sample, const QString& dir)
{
    if (g_noLinks.load() || sample.isEmpty())
        return false;
    const QString at = existingFolder(dir);
    if (at.isEmpty())
        return false;
    if (!g_noLinksIn.isEmpty() && isSameOrInside(QDir::cleanPath(QFileInfo(dir).absoluteFilePath()), g_noLinksIn))
        return false;
    const QString probe = QDir(at).filePath(QStringLiteral(".fw-link-probe-%1").arg(randomHex(8)));
    if (!createHardLink(probe, sample).ok())
        return false;
    QFile::remove(probe);
    return true;
}

// One wrapper folder around a backport's files is skipped (as
// fpkg::resolveBackportFolder does for a folder): while every entry lies in
// one folder that is not one of a game's own top folders, go into it.
QString wrapperPrefix(const QStringList& paths)
{
    static const QStringList markers = {QStringLiteral("sce_sys"), QStringLiteral("sce_module"), QStringLiteral("fakelib"),
                                        QStringLiteral("sce_suppl"), QStringLiteral("sce_sc"), QStringLiteral("playgo-languages")};
    QString prefix;
    for (int guard = 0; guard < 32; ++guard) {
        QString top;
        bool deeper = false, same = true;
        for (const QString& p : paths) {
            if (!p.startsWith(prefix))
                continue;
            const QString rest = p.mid(prefix.size());
            const qsizetype slash = rest.indexOf(u'/');
            const QString first = slash < 0 ? rest : rest.left(slash);
            if (first.isEmpty())
                continue;
            if (slash < 0) {
                same = false; // a file at this level
                break;
            }
            if (top.isEmpty())
                top = first;
            else if (top != first) {
                same = false;
                break;
            }
            deeper = true;
        }
        if (!same || !deeper || top.isEmpty() || markers.contains(top, Qt::CaseInsensitive))
            break;
        prefix += top + u'/';
    }
    return prefix;
}

struct OverlayFile {
    zip::Reader* reader = nullptr;
    const zip::Entry* entry = nullptr;
    QString rel;
};

struct ZipList {
    QString prefix;
    std::vector<std::pair<const zip::Entry*, QString>> files; // entry, path relative to the game root
};

Result<ZipList> listZip(const zip::Reader& reader, const QString& zipPath)
{
    QStringList all;
    std::vector<std::pair<const zip::Entry*, QString>> entries;
    for (const zip::Entry& e : reader.entries()) {
        const QString rel = zip::Reader::extractedPath(e.name);
        if (rel.isEmpty())
            return Error(ErrorCode::CorruptData,
                         QStringLiteral("The backport ZIP %1 has an entry that points outside the game: %2").arg(native(zipPath), e.name));
        if (e.encrypted)
            return Error(ErrorCode::Unsupported, QStringLiteral("The backport ZIP %1 is password protected.").arg(native(zipPath)));
        QString r = rel;
        while (r.endsWith(u'/'))
            r.chop(1);
        all << (e.isDirectory() ? r + u'/' : r);
        if (!e.isDirectory())
            entries.emplace_back(&e, r);
    }
    ZipList out;
    out.prefix = wrapperPrefix(all);
    for (auto& [e, r] : entries) {
        if (!r.startsWith(out.prefix))
            continue;
        out.files.emplace_back(e, r.mid(out.prefix.size()));
    }
    return out;
}

} // namespace

void setHardLinksDisabledForTests(bool disabled) { g_noLinks = disabled; }

void setHardLinksDisabledInForTests(const QString& folder)
{
    g_noLinksIn = folder.isEmpty() ? QString() : QDir::cleanPath(QFileInfo(folder).absoluteFilePath());
}

Result<QStringList> backportZipFiles(const QString& zipPath)
{
    zip::Reader r;
    FW_TRY(r.open(zipPath));
    FW_TRY_ASSIGN(const ZipList l, listZip(r, zipPath));
    QStringList out;
    for (const auto& [e, rel] : l.files)
        out << rel;
    return out;
}

StagePlan planStage(const QString& game, const QString& tempDir, const QString& outputDir)
{
    StagePlan p;
    const QString sample = sampleFile(game);
    if (canLinkInto(sample, tempDir)) {
        p.mode = StageMode::Linked;
        p.parent = tempDir;
    } else if (!outputDir.isEmpty() && canLinkInto(sample, outputDir)) {
        p.mode = StageMode::Linked;
        p.parent = outputDir;
        p.inOutput = true;
    } else {
        p.mode = StageMode::Copied;
        p.parent = tempDir;
    }
    return p;
}

void removeStagedGame(StagedGame& s)
{
    if (s.container.isEmpty())
        return;
    if (s.tracked)
        fpkg::removeTrackedWorkFolder(s.container);
    else
        removeTreeNoFollow(s.container);
    s.container.clear();
}

Result<StagedGame> stageBackportedGame(const StageRequest& req, const CancellationToken& token, ProgressReporter* progress)
{
    const QString game = QDir::cleanPath(QFileInfo(req.game).absoluteFilePath());
    if (!QFileInfo(game).isDir())
        return Error(ErrorCode::NotFound, QStringLiteral("The game folder %1 does not exist.").arg(native(game)));
    if (progress)
        progress->beginPhase(req.phase, 0, 0, false);

    // 1. What the backport ZIPs write (a later ZIP wins over an earlier one).
    std::vector<std::unique_ptr<zip::Reader>> readers;
    std::map<QString, OverlayFile> overlay;
    qint64 overlayBytes = 0;
    for (const QString& z : req.overlays) {
        auto r = std::make_unique<zip::Reader>();
        FW_TRY(r->open(z));
        FW_TRY_ASSIGN(const ZipList l, listZip(*r, z));
        for (const auto& [e, rel] : l.files) {
            if (rel.isEmpty())
                continue;
            overlay[pathKey(rel)] = OverlayFile{r.get(), e, rel};
        }
        readers.push_back(std::move(r));
    }
    for (const auto& [key, f] : overlay)
        overlayBytes += qint64(f.entry->uncompressedSize);

    // 2. The game's tree (no link inside: a link would be followed or copied as something else).
    struct Item {
        QString rel;
        bool dir = false;
        qint64 size = 0;
        bool copy = false;
    };
    std::vector<Item> items;
    qint64 gameBytes = 0, readOnlyBytes = 0, fileCount = 0;
    {
        QDirIterator it(game, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
        qint64 n = 0;
        while (it.hasNext()) {
            it.next();
            const QFileInfo fi = it.fileInfo();
            if (isLink(fi))
                return Error(ErrorCode::Unsupported,
                             QStringLiteral("The game folder holds a link (%1). Copy the game without links, then start again.")
                                 .arg(native(fi.absoluteFilePath())));
            Item i;
            i.rel = QDir(game).relativeFilePath(fi.absoluteFilePath());
            i.dir = fi.isDir();
            if (!i.dir) {
                i.size = fi.size();
                i.copy = mustCopy(fi);
                ++fileCount;
                if (!overlay.count(pathKey(i.rel))) {
                    gameBytes += i.size;
                    if (i.copy)
                        readOnlyBytes += i.size;
                }
            }
            items.push_back(std::move(i));
            if (++n % 100 == 0 && !token.checkpoint())
                return Error::cancelled();
        }
    }

    // 3. Where: links where they work, else a copy in the temporary folder.
    const StagePlan plan = planStage(game, req.tempDir, req.outputDir);
    StagedGame s;
    s.mode = plan.mode;
    const qint64 need = overlayBytes + (plan.mode == StageMode::Copied ? gameBytes : readOnlyBytes);
    if (plan.inOutput) {
        if (!QDir().mkpath(req.outputDir))
            return Error(ErrorCode::IoError, QStringLiteral("Could not create the folder %1.").arg(native(req.outputDir)));
        FW_TRY(ensureFreeSpace(req.outputDir, need, req.marginBytes));
        s.container = QDir(req.outputDir).filePath(QStringLiteral(".fw-stage-oneshot-%1").arg(randomHex(8)));
        FW_TRY(fpkg::createTrackedWorkFolder(s.container));
        s.tracked = true;
    } else {
        if (!QDir().mkpath(req.tempDir))
            return Error(ErrorCode::IoError, QStringLiteral("Could not create the folder %1.").arg(native(req.tempDir)));
        FW_TRY(ensureFreeTempSpace(req.tempDir, need, req.marginBytes));
        s.container = QDir(req.tempDir).filePath(QStringLiteral("oneshot-stage-%1").arg(randomHex(8)));
        if (!QDir().mkpath(s.container))
            return Error(ErrorCode::IoError, QStringLiteral("Could not create the folder %1.").arg(native(s.container)));
    }
    StageGuard guard(&s); // a failure or a cancel removes what was made
    s.root = QDir(s.container).filePath(QFileInfo(game).fileName());
    if (!QDir().mkpath(s.root))
        return Error(ErrorCode::IoError, QStringLiteral("Could not create the folder %1.").arg(native(s.root)));
    s.note = plan.mode == StageMode::Copied
        ? QStringLiteral("The game is copied to %1 (%2): no hard link from the game's drive works there or in the output folder.")
              .arg(native(s.container), formatBytes(gameBytes))
        : QStringLiteral("The game is linked, not copied, in %1; only the backport's files are written there.").arg(native(s.container));

    const bool linked = plan.mode == StageMode::Linked;
    if (progress) {
        if (linked)
            progress->beginPhase(req.phase, fileCount + qint64(overlay.size()), fileCount + qint64(overlay.size()), false);
        else
            progress->beginPhase(req.phase, gameBytes + overlayBytes, fileCount + qint64(overlay.size()), true);
    }

    // 4. The tree: folders, then a link (or a copy) of every file the backport does not replace.
    qint64 n = 0;
    for (const Item& i : items) {
        const QString target = QDir(s.root).filePath(i.rel);
        if (i.dir) {
            if (!QDir().mkpath(target))
                return Error(ErrorCode::IoError, QStringLiteral("Could not create the folder %1.").arg(native(target)));
            continue;
        }
        if (++n % 100 == 0 && !token.checkpoint())
            return Error::cancelled();
        if (overlay.count(pathKey(i.rel))) {
            ++s.replaced;
            continue; // the backport's own file goes here (step 5)
        }
        const QString source = QDir(game).filePath(i.rel);
        if (progress)
            progress->setCurrentItem(i.rel);
        ++s.files;
        if (linked && !i.copy) {
            if (Status st = createHardLink(target, source); !st.ok())
                return st.takeError();
            ++s.linked;
            if (progress) {
                progress->advance(1);
                progress->advanceFiles(1);
            }
        } else {
            FW_TRY(copyFileStreaming(source, target, token, linked ? nullptr : progress));
            ++s.copied;
            s.copiedBytes += i.size;
            if (progress) {
                if (linked)
                    progress->advance(1);
                progress->advanceFiles(1);
            }
        }
    }

    // 5. The backport's files, written as new files (never through a link).
    for (const auto& [key, f] : overlay) {
        if (!token.checkpoint())
            return Error::cancelled();
        const QString target = QDir(s.root).filePath(f.rel);
        const QFileInfo existing(target);
        if (existing.exists() || existing.isSymLink())
            return Error(ErrorCode::Internal, QStringLiteral("The staging tree already has %1.").arg(native(target)));
        if (!QDir().mkpath(QFileInfo(target).absolutePath()))
            return Error(ErrorCode::IoError, QStringLiteral("Could not create the folder %1.").arg(native(QFileInfo(target).absolutePath())));
        if (progress)
            progress->setCurrentItem(f.rel);
        QFile out(target);
        if (!out.open(QIODevice::WriteOnly | QIODevice::NewOnly))
            return Error(ErrorCode::IoError, QStringLiteral("Could not write %1.").arg(native(target)), out.errorString());
        FW_TRY(f.reader->read(*f.entry, [&](const QByteArray& chunk) -> Status {
            if (out.write(chunk) != chunk.size())
                return Error(ErrorCode::IoError, QStringLiteral("Could not write %1.").arg(native(target)), out.errorString());
            if (progress && !linked)
                progress->advance(chunk.size());
            return success();
        }, token));
        FW_TRY(finishWrittenFile(out, native(target), f.entry->modified));
        if (!QFileInfo::exists(QDir(game).filePath(f.rel)))
            ++s.added;
        if (progress) {
            if (linked)
                progress->advance(1);
            progress->advanceFiles(1);
        }
    }
    s.files += qint64(overlay.size());
    if (progress)
        progress->flush();
    guard.staged = nullptr; // the caller removes it now
    return s;
}

} // namespace fw::integration
