// Source scan for PFS folder builds.
//
// Ordering and the ASCII-only rule follow Lazy_MkPFS lazy_mkpfs/build.py
// scan_source_tree; the AMPR index rule follows lazy_mkpfs/ampr_index.py
// ensure_ampr_index; empty-folder markers follow the legacy PFS tab
// (_seed_empty_dir_markers). GPL-3.0-or-later.

#include "engines/pfs/PfsSource.h"

#include "engines/pfs/AmprIndex.h"
#include "core/FolderAccess.h"
#include "core/Zip.h"
#include "engines/pfs/PfsIo.h"
#include "engines/pfs/PfsFormat.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>

#include <algorithm>
#include <functional>
#include <map>
#include <set>

namespace fw::pfs {

QByteArray SourceFile::name() const
{
    const qsizetype slash = relPath.lastIndexOf('/');
    return slash < 0 ? relPath : relPath.mid(slash + 1);
}

bool skipExecutableCompression(const QByteArray& name, const QByteArray& relPath)
{
    const QByteArray n = asciiLower(name);
    const QByteArray p = asciiLower(relPath);
    return (n.startsWith("eboot") && n.endsWith(".bin")) || (n.startsWith("param") && n.endsWith(".sfx"))
        || n.endsWith(".prx") || n.endsWith(".sprx") || n.endsWith(".json") || n.endsWith(".txt")
        || n.endsWith(".png") || n.endsWith("keystone") || p.contains("sce_module") || p.contains("sce_sys");
}

QStringList normalizeExcludes(const QStringList& patterns)
{
    QStringList out;
    for (QString p : patterns) {
        p = p.trimmed();
        p.replace(u'\\', u'/');
        while (p.startsWith(QStringLiteral("./")))
            p.remove(0, 2);
        while (p.startsWith(u'/'))
            p.remove(0, 1);
        while (p.endsWith(u'/'))
            p.chop(1);
        if (!p.isEmpty() && !out.contains(p, Qt::CaseInsensitive))
            out << p;
    }
    return out;
}

namespace {

struct Exclude {
    bool wildcard = false;
    bool anchored = false; // contains '/': matched against the relative path
    QString literal;
    QRegularExpression re;
};

std::vector<Exclude> compileExcludes(const QStringList& patterns)
{
    std::vector<Exclude> out;
    for (const QString& p : normalizeExcludes(patterns)) {
        Exclude e;
        e.anchored = p.contains(u'/');
        e.wildcard = p.contains(u'*') || p.contains(u'?') || p.contains(u'[');
        e.literal = p;
        if (e.wildcard)
            e.re = QRegularExpression::fromWildcard(p, Qt::CaseInsensitive);
        out.push_back(std::move(e));
    }
    return out;
}

bool isExcluded(const std::vector<Exclude>& ex, const QString& rel, const QString& name)
{
    for (const Exclude& e : ex) {
        const QString& subject = e.anchored ? rel : name;
        if (e.wildcard) {
            if (e.re.match(subject).hasMatch())
                return true;
        } else if (subject.compare(e.literal, Qt::CaseInsensitive) == 0) {
            return true;
        }
    }
    return false;
}

struct RawFile {
    QString rel;
    QString abs;
    qint64 size = 0;
    qint64 mtime = 0;
    int archiveItem = -1; // planArchive(): the item in GameListing::items
};

// What a walk of the source found, before the plan is made of it.
struct Walked {
    std::vector<RawFile> files;
    QStringList emptyDirs; // relative paths of folders with nothing included
    QStringList nonAscii;
    int excludedFiles = 0;
    int excludedFolders = 0;
    QStringList excludedSamples;
    int leftOutLinks = 0; // links with nothing new behind them (see SourcePlan)
    QStringList leftOutLinkSamples;

    void noteLink(const QString& rel)
    {
        ++leftOutLinks;
        if (leftOutLinkSamples.size() < 3)
            leftOutLinkSamples << rel;
    }
    void noteExcluded(const QString& rel)
    {
        if (excludedSamples.size() < 10)
            excludedSamples << rel;
    }
};

struct Walker : Walked {
    Walker(const CancellationToken& t, std::vector<Exclude> ex) : token(t), excludes(std::move(ex)) {}

    const CancellationToken& token;
    std::vector<Exclude> excludes;
    std::set<QString> visited; // canonical paths (symlink loops)
    qint64 seen = 0;
    std::set<QString> ancestors; // identities of the folders being walked (junction loops)

    Status walk(const QString& absDir, const QString& relDir)
    {
        const QFileInfo dirInfo(absDir);
        if (!dirInfo.isReadable())
            return Error(ErrorCode::PermissionDenied,
                         QStringLiteral("The folder %1 cannot be read. Check its permissions.")
                             .arg(QDir::toNativeSeparators(absDir)));
        const QString canonical = dirInfo.canonicalFilePath();
        if (!canonical.isEmpty() && !visited.insert(canonical).second) {
            noteLink(relDir);
            return success(); // symlink loop or second link to the same folder
        }
        // A junction's canonical path is its own, so a junction that leads
        // back into the folders above it is recognised by the folder's identity.
        const QString identity = folderIdentity(absDir);
        if (!identity.isEmpty() && !ancestors.insert(identity).second) {
            noteLink(relDir);
            return success();
        }
        struct Leave {
            std::set<QString>& set;
            const QString& id;
            ~Leave() { set.erase(id); }
        } leave{ancestors, identity};
        const QFileInfoList entries = QDir(absDir).entryInfoList(
            QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDir::Name);
        if (entries.isEmpty())
            FW_TRY(ensureFolderListable(absDir)); // empty, or not allowed to look?
        int included = 0;
        for (const QFileInfo& fi : entries) {
            if ((++seen & 0xFF) == 0 && !token.checkpoint())
                return Error::cancelled();
            const QString name = fi.fileName();
            const QString rel = relDir.isEmpty() ? name : relDir + u'/' + name;
            // A Windows shortcut (.lnk) is a file like any other; QFileInfo
            // describes what it points at.
            const bool shortcut = fi.isShortcut();
            if (!shortcut && fi.isDir()) {
                if (isExcluded(excludes, rel, name)) {
                    ++excludedFolders;
                    noteExcluded(rel + u'/');
                    continue;
                }
                ++included;
                FW_TRY(walk(fi.absoluteFilePath(), rel));
            } else if (shortcut || fi.isFile()) {
                if (isExcluded(excludes, rel, name)) {
                    ++excludedFiles;
                    noteExcluded(rel);
                    continue;
                }
                ++included;
                if (!isAscii(rel)) {
                    nonAscii << rel;
                    continue;
                }
                if (shortcut) {
                    FW_TRY_ASSIGN(const ShortcutFile own, shortcutFile(fi.absoluteFilePath()));
                    files.push_back({rel, fi.absoluteFilePath(), own.size, own.modified.toSecsSinceEpoch()});
                    continue;
                }
                files.push_back({rel, fi.absoluteFilePath(), fi.size(), fi.lastModified().toSecsSinceEpoch()});
            } else if (!isExcluded(excludes, rel, name)) {
                // Anything else (broken links, devices) is skipped, as os.scandir's
                // is_file()/is_dir() do in Lazy_MkPFS.
                noteLink(rel);
            }
        }
        if (included == 0)
            emptyDirs << relDir;
        return success();
    }
};

// The walk of Walker over the game an archive lists: the folder the game
// unpacks to holds exactly these files and folders (links are never
// unpacked), in the same folders, so the same rules give the same result.
struct ArchiveWalker : Walked {
    ArchiveWalker(const archive::GameListing& g, const CancellationToken& t, std::vector<Exclude> ex, qint64 time)
        : game(g), token(t), excludes(std::move(ex)), noTime(time)
    {
        for (size_t i = 0; i < game.items.size(); ++i) {
            const QString& p = game.items[i].path;
            const qsizetype slash = p.lastIndexOf(u'/');
            children[slash < 0 ? QString() : p.left(slash).toLower()].push_back(int(i));
        }
        // A folder's entries in name order, as a folder lists them.
        for (auto& [dir, list] : children)
            std::sort(list.begin(), list.end(), [&](int a, int b) { return nameOf(a) < nameOf(b); });
    }

    QString nameOf(int i) const { return game.items[size_t(i)].path.section(u'/', -1); }

    Status walk(const QString& relDir)
    {
        int included = 0;
        const auto it = children.find(relDir.toLower());
        if (it != children.end()) {
            for (const int i : it->second) {
                if ((++seen & 0xFF) == 0 && !token.checkpoint())
                    return Error::cancelled();
                const archive::GameItem& item = game.items[size_t(i)];
                const QString name = nameOf(i);
                const QString& rel = item.path;
                if (isExcluded(excludes, rel, name)) {
                    if (item.isDir) {
                        ++excludedFolders;
                        noteExcluded(rel + u'/');
                    } else {
                        ++excludedFiles;
                        noteExcluded(rel);
                    }
                    continue;
                }
                ++included;
                if (item.isDir) {
                    FW_TRY(walk(rel));
                    continue;
                }
                if (!isAscii(rel)) {
                    nonAscii << rel;
                    continue;
                }
                RawFile f;
                f.rel = rel;
                f.size = item.size;
                f.mtime = item.modified.isValid() ? item.modified.toSecsSinceEpoch() : noTime;
                f.archiveItem = i;
                files.push_back(std::move(f));
            }
        }
        if (included == 0)
            emptyDirs << relDir;
        return success();
    }

    const archive::GameListing& game;
    const CancellationToken& token;
    std::vector<Exclude> excludes;
    qint64 noTime = 0;
    std::map<QString, std::vector<int>> children; // folder (lower case) -> items in it
    qint64 seen = 0;
};

// The AMPR runtime's own names, compared without regard to letter case on
// every computer, as the exFAT and FFPKG builds do: a dump unpacked from an
// exFAT image or a Windows copy on Linux or macOS may spell them in other
// letters, and the console's file system does not tell them apart.
bool samePath(const QByteArray& a, const char* b)
{
    return asciiLower(a) == asciiLower(QByteArray(b));
}

// The dump's own ampr_emu.index (the plan's entry for it), read when the
// AMPR decision needs its bytes.
using IndexReader = std::function<Result<QByteArray>(const SourceFile& existing)>;

Result<SourcePlan> finishPlan(const QString& root, const QString& shownRoot, Walked w, const PlanOptions& options,
                              const IndexReader& readIndex)
{
    if (!w.nonAscii.isEmpty()) {
        QStringList shown = w.nonAscii.mid(0, 8);
        for (QString& s : shown)
            s = QStringLiteral("  ") + QDir::toNativeSeparators(s);
        return Error(ErrorCode::InvalidArgument,
                     QStringLiteral("PFS images only support plain ASCII file names. Rename or exclude these %1 "
                                    "item(s):\n%2")
                         .arg(w.nonAscii.size())
                         .arg(shown.join(u'\n')),
                     w.nonAscii.join(QStringLiteral("; ")));
    }
    if (w.files.empty())
        return Error(ErrorCode::InvalidArgument,
                     QStringLiteral("%1 contains no files to pack.").arg(shownRoot));

    SourcePlan plan;
    plan.root = root;
    plan.excludedFiles = w.excludedFiles;
    plan.excludedFolders = w.excludedFolders;
    plan.excludedSamples = w.excludedSamples;
    plan.leftOutLinks = w.leftOutLinks;
    plan.leftOutLinkSamples = w.leftOutLinkSamples;
    plan.files.reserve(w.files.size() + size_t(w.emptyDirs.size()) + 1);
    for (const RawFile& r : w.files) {
        SourceFile f;
        f.relPath = r.rel.toLatin1();
        f.absPath = r.abs;
        f.size = r.size;
        f.mtime = r.mtime;
        f.archiveItem = r.archiveItem;
        plan.files.push_back(std::move(f));
    }

    if (options.keepEmptyFolders) {
        for (const QString& dir : std::as_const(w.emptyDirs)) {
            if (dir.isEmpty())
                continue; // the root has files (checked above)
            const QString rel = dir + QStringLiteral("/.pfskeep");
            if (!isAscii(rel))
                return Error(ErrorCode::InvalidArgument,
                             QStringLiteral("PFS images only support plain ASCII file names. Rename or exclude the "
                                            "empty folder %1.")
                                 .arg(QDir::toNativeSeparators(dir)));
            SourceFile f;
            f.relPath = rel.toLatin1();
            f.generated = true;
            f.mtime = options.time;
            plan.files.push_back(std::move(f));
            ++plan.emptyFolderMarkers;
        }
    }

    std::sort(plan.files.begin(), plan.files.end(),
              [](const SourceFile& a, const SourceFile& b) { return lessCaseInsensitive(a.relPath, b.relPath); });

    // The dump's own index: the exact name first (a folder that tells letter
    // case apart may hold both).
    auto existing = std::find_if(plan.files.begin(), plan.files.end(),
                                 [](const SourceFile& f) { return f.relPath == "ampr_emu.index"; });
    if (existing == plan.files.end())
        existing = std::find_if(plan.files.begin(), plan.files.end(),
                                [](const SourceFile& f) { return samePath(f.relPath, "ampr_emu.index"); });
    const bool hasLibrary = std::any_of(plan.files.begin(), plan.files.end(), [](const SourceFile& f) {
        return samePath(f.relPath, "fakelib/libSceAmpr.sprx");
    });
    bool ownIndexKept = existing != plan.files.end();
    if (options.ampr != AmprMode::Off) {
        AmprIndexState state;
        state.hasLibrary = hasLibrary;
        state.hasIndex = existing != plan.files.end();
        state.indexSize = state.hasIndex ? existing->size : 0;
        state.hasAssetPacks = std::any_of(plan.files.begin(), plan.files.end(), [](const SourceFile& f) {
            return !f.relPath.contains('/') && isAmprPackIndexName(QString::fromLatin1(f.relPath));
        });
        // The rows the AMPR index tool and the exFAT and FFPKG builds write for
        // the game's files (amprToolRows): the .pfskeep markers are this
        // image's, not the game's, and stay out, as the emulator's own files do.
        QStringList leftOut;
        const auto fresh = [&plan, &leftOut] {
            std::vector<AmprFile> files;
            files.reserve(plan.files.size());
            for (const SourceFile& f : plan.files)
                if (!f.generated)
                    files.push_back({f.relPath, f.size, f.mtime});
            AmprToolRows rows = amprToolRows(std::move(files));
            leftOut = rows.skippedRuntime;
            return buildAmprIndex(rows.rows);
        };
        const auto dumpIndex = [&]() -> Result<QByteArray> { return readIndex(*existing); };
        AmprIndexDecision decision = decideAmprIndex(options.ampr, state, fresh, dumpIndex);
        plan.amprAction = decision.action;
        plan.amprStale = decision.stale;
        if (amprActionChangesImage(decision.action)) {
            ownIndexKept = false;
            if (existing != plan.files.end())
                plan.files.erase(existing);
            SourceFile idx;
            idx.relPath = QByteArrayLiteral("ampr_emu.index");
            idx.generated = true;
            idx.content = std::move(decision.index);
            idx.size = idx.content.size();
            idx.mtime = options.time;
            plan.files.push_back(std::move(idx));
            plan.amprGenerated = true;
            plan.amprLeftOut = leftOut;
            std::sort(plan.files.begin(), plan.files.end(), [](const SourceFile& a, const SourceFile& b) {
                return lessCaseInsensitive(a.relPath, b.relPath);
            });
        }
    }
    if (ownIndexKept && hasLibrary && existing->relPath != "ampr_emu.index") {
        // The dump's own index, kept (with "off" too, as a conversion builds),
        // under the one name the runtime opens (/app0/ampr_emu.index): a dump
        // on Windows may spell it in other letters, which an image marked
        // case-sensitive would not find. Only the letters' case changes.
        existing->relPath = QByteArrayLiteral("ampr_emu.index"); // the same place in the sorted list
    }

    for (const SourceFile& f : plan.files)
        plan.totalBytes += f.size;
    return plan;
}

} // namespace

Result<SourcePlan> planFolder(const QString& root, const PlanOptions& options, const CancellationToken& token)
{
    const QFileInfo rootInfo(root);
    if (!rootInfo.exists() || !rootInfo.isDir())
        return Error(ErrorCode::NotFound,
                     QStringLiteral("The folder %1 does not exist.").arg(QDir::toNativeSeparators(root)));

    Walker w(token, compileExcludes(options.excludes));
    FW_TRY(w.walk(rootInfo.absoluteFilePath(), QString()));
    return finishPlan(rootInfo.absoluteFilePath(), QDir::toNativeSeparators(root), std::move(w), options,
                      [](const SourceFile& existing) -> Result<QByteArray> {
                          QFile f(existing.absPath);
                          if (!f.open(QIODevice::ReadOnly))
                              return Error(ErrorCode::IoError,
                                           QStringLiteral("Could not read %1.").arg(QDir::toNativeSeparators(existing.absPath)),
                                           f.errorString());
                          return f.read(existing.size + 1);
                      });
}

Result<SourcePlan> planArchive(const archive::GameListing& game, const PlanOptions& options, const CancellationToken& token)
{
    ArchiveWalker w(game, token, compileExcludes(options.excludes), options.time);
    FW_TRY(w.walk(QString()));
    FW_TRY_ASSIGN(SourcePlan plan, finishPlan(game.archive, QFileInfo(game.archive).fileName(), std::move(w), options,
                                              [&game, &token](const SourceFile& existing) -> Result<QByteArray> {
                                                  // In a 7z or RAR archive what is stored before it is decoded too.
                                                  return archive::readGameFile(game, QString::fromLatin1(existing.relPath),
                                                                               existing.size + 1, token);
                                              }));
    auto files = std::make_shared<ArchiveFiles>();
    files->game = game;
    if (game.zip) {
        zip::Reader r;
        FW_TRY(r.open(game.archive));
        files->zipEntries = r.entries();
    }
    plan.archive = std::move(files);
    return plan;
}

} // namespace fw::pfs
