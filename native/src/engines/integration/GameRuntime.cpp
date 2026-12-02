#include "engines/integration/GameRuntime.h"

#include "core/FileUtil.h"
#include "engines/exfat/ExfatEdit.h"
#include "engines/exfat/ExfatReader.h"
#include "engines/exfat/Module.h"
#include "engines/general/Module.h"
#include "engines/integration/ImageFiles.h"
#include "engines/integration/ZstdImage.h"
#include "engines/pfs/AmprIndex.h"
#include "engines/ufs2/Module.h"
#include "engines/ufs2/Ufs2Edit.h"
#include "engines/ufs2/Ufs2Reader.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QtEndian>

#include <algorithm>
#include <cstring>
#include <mutex>

namespace fw::integration {

namespace {

constexpr qint64 kMaxRuntimeBytes = 64LL * 1024 * 1024; // the bundled one is under 1 MiB
constexpr qint64 kMaxIndexBytes = 300LL * 1024 * 1024;  // the runtime refuses a path blob over 256 MiB
const QString kFakelib = QStringLiteral("fakelib");
const QString kRuntimeName = QStringLiteral("libSceAmpr.sprx");

QString native(const QString& p) { return QDir::toNativeSeparators(p); }

QByteArray asciiLowerBytes(QByteArray b)
{
    for (char& c : b)
        if (c >= 'A' && c <= 'Z')
            c = char(c - 'A' + 'a');
    return b;
}

// ---- ampr_emu.index rows ------------------------------------------------------------------
//
// AMPRIDX3 as pfs/AmprIndex.h describes it: a 48-byte header, then 24-byte
// records (path offset into the blob, path length, size, time), then the
// path blob. Only a record's size and time are written here; the paths, the
// row order and the hash table do not depend on them.

struct IndexRows {
    quint64 rows = 0;
    qint64 blob = 0; // where the path blob starts
    quint64 blobLength = 0;
};

Result<IndexRows> indexRows(const QByteArray& index)
{
    const auto bad = [] { return Error(ErrorCode::CorruptData, QStringLiteral("ampr_emu.index is not an AMPRIDX3 index.")); };
    if (index.size() < 48 || std::memcmp(index.constData(), "AMPRIDX3", 8) != 0)
        return bad();
    const uchar* d = reinterpret_cast<const uchar*>(index.constData());
    if (qFromLittleEndian<quint32>(d + 8) != 3 || qFromLittleEndian<quint32>(d + 12) != 24)
        return bad();
    IndexRows r;
    r.rows = qFromLittleEndian<quint64>(d + 16);
    r.blobLength = qFromLittleEndian<quint64>(d + 24);
    if (r.rows > quint64(index.size() - 48) / 24)
        return bad();
    r.blob = 48 + qint64(r.rows) * 24;
    if (r.blobLength > quint64(index.size() - r.blob))
        return bad();
    return r;
}

// The record offset of the row for "/app0/<relPath>", -1 when there is none.
Result<qint64> findRow(const QByteArray& index, const QByteArray& relPath)
{
    FW_TRY_ASSIGN(const IndexRows r, indexRows(index));
    const QByteArray wanted = asciiLowerBytes(QByteArrayLiteral("/app0/") + relPath);
    const uchar* d = reinterpret_cast<const uchar*>(index.constData());
    for (quint64 i = 0; i < r.rows; ++i) {
        const qint64 rec = 48 + qint64(i) * 24;
        const quint64 off = qFromLittleEndian<quint32>(d + rec), len = qFromLittleEndian<quint32>(d + rec + 4);
        if (off + len > r.blobLength)
            return Error(ErrorCode::CorruptData, QStringLiteral("ampr_emu.index is not an AMPRIDX3 index."));
        if (len == quint64(wanted.size())
            && asciiLowerBytes(QByteArray(index.constData() + r.blob + qint64(off), qsizetype(len))) == wanted)
            return rec;
    }
    return qint64(-1);
}

// ---- reading a game -----------------------------------------------------------------------

// The child of `dir` called `name` without regard to case (the exact name first).
QString childNamed(const QString& dir, const QString& name, bool wantDir)
{
    const QDir d(dir);
    if (d.exists(name) && QFileInfo(d.filePath(name)).isDir() == wantDir)
        return name;
    const QDir::Filters f = (wantDir ? QDir::Dirs : QDir::Files) | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot;
    for (const QFileInfo& fi : d.entryInfoList(f))
        if (fi.fileName().compare(name, Qt::CaseInsensitive) == 0)
            return fi.fileName();
    return {};
}

Result<QByteArray> readLocal(const QString& path, qint64 limit)
{
    QFile f(toLongPath(path));
    if (!f.open(QIODevice::ReadOnly))
        return Error(ErrorCode::IoError, QStringLiteral("Could not read %1.").arg(native(path)), f.errorString());
    if (f.size() > limit)
        return Error(ErrorCode::Unsupported, QStringLiteral("%1 is too large (%2).").arg(native(path), formatBytes(f.size())));
    QByteArray b = f.readAll();
    if (b.size() != f.size())
        return Error(ErrorCode::IoError, QStringLiteral("Could not read %1.").arg(native(path)), f.errorString());
    return b;
}

Result<QByteArray> readTreeFile(FileTree& tree, int item, qint64 limit)
{
    const TreeItem& it = tree.items()[size_t(item)];
    if (it.size > limit)
        return Error(ErrorCode::Unsupported, QStringLiteral("%1 is too large (%2).").arg(it.path, formatBytes(it.size)));
    QByteArray b(qsizetype(it.size), '\0');
    qint64 got = 0;
    while (got < it.size) {
        FW_TRY_ASSIGN(const qint64 n, tree.read(item, got, b.data() + got, it.size - got));
        if (n <= 0)
            return Error(ErrorCode::CorruptData, QStringLiteral("%1 ends early inside the image.").arg(it.path));
        got += n;
    }
    return b;
}

QString formatOf(const QString& path)
{
    if (QFileInfo(path).isDir())
        return QStringLiteral("folder");
    return imageFormatByName(path);
}

bool isPfs(const QString& format) { return format == u"ffpfs" || format == u"ffpfsc"; }

// The state with the runtime's and the index's bytes.
struct Inspected {
    GameRuntimeState state;
    QByteArray runtime;
    QByteArray index;
    bool indexIsFolder = false; // a folder called ampr_emu.index is in the way
};

Result<Inspected> inspectFolder(const QString& folder)
{
    Inspected in;
    GameRuntimeState& s = in.state;
    s.format = QStringLiteral("folder");
    const QDir root(folder);
    if (const QString fl = childNamed(folder, kFakelib, true); !fl.isEmpty()) {
        const QString dir = root.filePath(fl);
        if (const QString rt = childNamed(dir, kRuntimeName, false); !rt.isEmpty()) {
            s.runtimePath = fl + u'/' + rt;
            FW_TRY_ASSIGN(in.runtime, readLocal(root.filePath(s.runtimePath), kMaxRuntimeBytes));
            s.runtimeBytes = in.runtime.size();
            s.runtime = ampr::identifyRuntime(in.runtime);
            s.fakelibEntries = int(QDir(dir).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot).size());
        }
    }
    if (const QString ix = childNamed(folder, pfs::kAmprIndexName, false); !ix.isEmpty()) {
        s.indexPath = ix;
        FW_TRY_ASSIGN(in.index, readLocal(root.filePath(ix), kMaxIndexBytes));
    }
    in.indexIsFolder = !childNamed(folder, pfs::kAmprIndexName, true).isEmpty();
    if (!childNamed(folder, QStringLiteral("ampr_zstd.index"), false).isEmpty())
        s.packs = ampr::PackKind::Zstd;
    else if (!childNamed(folder, QStringLiteral("ampr_assets.index"), false).isEmpty()
             || !childNamed(folder, QStringLiteral("ampr_assets.index.runtime"), false).isEmpty())
        s.packs = ampr::PackKind::Lz4;
    return in;
}

// The item whose path is `path` without regard to case (the exact one first), or -1.
int findNoCase(const FileTree& tree, const QString& path, bool wantDir)
{
    if (const int i = tree.find(path); i >= 0 && tree.items()[size_t(i)].isDir == wantDir)
        return i;
    for (size_t i = 0; i < tree.items().size(); ++i)
        if (tree.items()[i].isDir == wantDir && tree.items()[i].path.compare(path, Qt::CaseInsensitive) == 0)
            return int(i);
    return -1;
}

Result<Inspected> inspectTree(FileTree& tree, const QString& format)
{
    Inspected in;
    GameRuntimeState& s = in.state;
    s.format = format;
    if (const int rt = findNoCase(tree, kFakelib + u'/' + kRuntimeName, false); rt >= 0) {
        s.runtimePath = tree.items()[size_t(rt)].path;
        FW_TRY_ASSIGN(in.runtime, readTreeFile(tree, rt, kMaxRuntimeBytes));
        s.runtimeBytes = in.runtime.size();
        s.runtime = ampr::identifyRuntime(in.runtime);
        const QString dir = s.runtimePath.section(u'/', 0, 0) + u'/';
        for (const TreeItem& it : tree.items())
            if (it.path.startsWith(dir, Qt::CaseInsensitive) && !it.path.mid(dir.size()).contains(u'/'))
                ++s.fakelibEntries;
    }
    if (const int ix = findNoCase(tree, pfs::kAmprIndexName, false); ix >= 0) {
        s.indexPath = tree.items()[size_t(ix)].path;
        FW_TRY_ASSIGN(in.index, readTreeFile(tree, ix, kMaxIndexBytes));
    }
    in.indexIsFolder = findNoCase(tree, pfs::kAmprIndexName, true) >= 0;
    if (findNoCase(tree, QStringLiteral("ampr_zstd.index"), false) >= 0)
        s.packs = ampr::PackKind::Zstd;
    else if (findNoCase(tree, QStringLiteral("ampr_assets.index"), false) >= 0
             || findNoCase(tree, QStringLiteral("ampr_assets.index.runtime"), false) >= 0)
        s.packs = ampr::PackKind::Lz4;
    return in;
}

Result<Inspected> inspect(const QString& path, const CancellationToken& token)
{
    const QString format = formatOf(path);
    if (format.isEmpty())
        return Error(ErrorCode::InvalidArgument, QStringLiteral("Choose a game folder or an .exfat, .zstd, .ffpkg, .ffpfs or .ffpfsc image."));
    if (format == u"folder")
        return inspectFolder(QFileInfo(path).absoluteFilePath());
    if (isZstdImageName(path))
        FW_TRY(checkZstdImage(path));
    FW_TRY_ASSIGN(auto tree, openFileTree(path, token));
    return inspectTree(*tree, format);
}

// Every file of an image with its time, for an index made afresh (the times
// the image's own build gave its index: the entries' modification times).
Result<std::vector<pfs::AmprFile>> imageFiles(const QString& image, const QString& format, const CancellationToken& token)
{
    std::vector<pfs::AmprFile> files;
    if (format == u"exfat") {
        FW_TRY_ASSIGN(auto reader, exfat::ExfatReader::open(image));
        FW_TRY_ASSIGN(const exfat::ImageTree tree, reader->readTree(token, false));
        for (const exfat::ImageEntry& e : tree.entries)
            if (!e.isDir && !e.path.isEmpty())
                files.push_back({e.path.toUtf8(), e.size, e.modified.toSecsSinceEpoch()});
        return files;
    }
    FW_TRY_ASSIGN(auto reader, ufs2::Ufs2Reader::open(image));
    FW_TRY_ASSIGN(const ufs2::SourceTree tree, reader->loadTree(token));
    std::vector<std::pair<int, QByteArray>> stack{{0, QByteArray()}};
    while (!stack.empty()) {
        const auto [dir, prefix] = stack.back();
        stack.pop_back();
        for (int c : tree.liveChildren(dir)) {
            const ufs2::TreeNode& n = tree.nodes[size_t(c)];
            const QByteArray rel = prefix + n.rawName;
            if (n.isDir())
                stack.emplace_back(c, rel + '/');
            else if (n.kind == ufs2::NodeKind::File)
                files.push_back({rel, n.size, n.mtime});
        }
    }
    return files;
}

// Writes `data` to the job's temporary folder as `name`, with the time `mtime`.
Result<QString> stageFile(const QString& tempDir, const QString& sub, const QString& name, const QByteArray& data, qint64 mtime)
{
    const QString dir = QDir(tempDir).filePath(sub);
    if (!QDir().mkpath(dir))
        return Error(ErrorCode::IoError, QStringLiteral("Could not create the folder %1.").arg(native(dir)));
    const QString path = QDir(dir).filePath(name);
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate) || f.write(data) != data.size())
        return Error(ErrorCode::IoError, QStringLiteral("Could not write %1.").arg(native(path)), f.errorString());
    f.flush();
    if (mtime > 0)
        f.setFileTime(QDateTime::fromSecsSinceEpoch(mtime), QFileDevice::FileModificationTime);
    f.close();
    return path;
}

// A new file for a game folder: written next to its final name, flushed,
// given its time and read back before it takes that name.
Result<std::unique_ptr<PartFile>> stageInFolder(const QString& finalPath, const QByteArray& data, qint64 mtime)
{
    auto part = std::make_unique<PartFile>(finalPath);
    QFile f(toLongPath(part->partPath()));
    if (!f.open(QIODevice::WriteOnly | QIODevice::NewOnly))
        return Error(ErrorCode::IoError, QStringLiteral("Could not write %1.").arg(native(part->partPath())), f.errorString());
    if (f.write(data) != data.size())
        return Error(ErrorCode::IoError, QStringLiteral("Could not write %1.").arg(native(part->partPath())), f.errorString());
    FW_TRY(flushToDisk(f, QFileInfo(finalPath).fileName()));
    if (mtime > 0)
        f.setFileTime(QDateTime::fromSecsSinceEpoch(mtime), QFileDevice::FileModificationTime);
    f.close();
    FW_TRY_ASSIGN(const QByteArray back, readLocal(part->partPath(), data.size() + 1));
    if (back != data)
        return Error(ErrorCode::VerificationFailed,
                     QStringLiteral("%1 did not read back as written; nothing was changed.").arg(QFileInfo(finalPath).fileName()));
    return part;
}

// ---- the job ------------------------------------------------------------------------------

// Like integration's ChildStage (Module.cpp), for the one child here: the edit
// job's whole progress is the Changing stage, its stage and item the item.
class EditStage {
public:
    EditStage(ProgressReporter* parent, int phase)
        : m_parent(parent), m_reporter([this](const ProgressSnapshot& s) { forward(s); }, 100)
    {
        m_parent->beginMappedPhase(phase, kUnits);
    }
    ProgressReporter* reporter() { return &m_reporter; }

private:
    static constexpr qint64 kUnits = 1000;
    void forward(const ProgressSnapshot& s)
    {
        std::lock_guard lock(m_mutex);
        if (s.sequence != 0 && s.sequence <= m_sequence)
            return;
        m_sequence = s.sequence;
        m_parent->showFiguresOf(s);
        const qint64 at = qint64(std::clamp(s.overallFraction, 0.0, 1.0) * double(kUnits));
        if (at > m_done) {
            m_done = at;
            m_parent->setDone(at);
        }
        m_parent->setCurrentItem(s.currentItem.isEmpty() ? s.phase : s.phase + QStringLiteral(" · ") + s.currentItem);
    }
    ProgressReporter* m_parent;
    std::mutex m_mutex;
    qint64 m_done = 0;
    quint64 m_sequence = 0;
    ProgressReporter m_reporter;
};

class RuntimeJob final : public Job {
public:
    RuntimeJob(QJsonObject p, const JobFactory* factory) : m_p(std::move(p)), m_factory(factory) {}
    QString kind() const override { return kRuntimeJob; }
    QString title() const override { return QFileInfo(target()).fileName(); }
    QString subtitle() const override
    {
        if (removing())
            return QStringLiteral("Remove the AMPR runtime");
        return sprx().isEmpty() ? QStringLiteral("Update the AMPR runtime → bundled ampr-emu-ng %1").arg(QString::fromLatin1(ampr::kBundledRuntimeVersion))
                                : QStringLiteral("Update the AMPR runtime → %1").arg(QFileInfo(sprx()).fileName());
    }
    QStringList phases() const override { return {QStringLiteral("Reading"), QStringLiteral("Changing"), QStringLiteral("Checking")}; }
    QList<double> phaseWeights() const override { return {0.1, 0.8, 0.1}; }
    QJsonObject parameters() const override { return m_p; }
    QStringList busyPaths() const override { return {QDir::cleanPath(QFileInfo(target()).absoluteFilePath())}; }

    Status validate(const SettingsValues&) const override
    {
        const QString t = target();
        if (t.trimmed().isEmpty() || !QFileInfo::exists(t))
            return Error(ErrorCode::NotFound, QStringLiteral("Choose an existing game folder or image."));
        if (const QString why = runtimeEditProblem(t); !why.isEmpty())
            return Error(ErrorCode::Unsupported, why);
        if (isZstdImageName(t) && QFileInfo(t).isFile())
            FW_TRY(checkZstdImage(t));
        const QString mode = m_p.value(QStringLiteral("mode")).toString();
        if (mode != u"update" && mode != u"remove")
            return Error(ErrorCode::InvalidArgument, QStringLiteral("Unknown runtime action \"%1\".").arg(mode));
        if (!removing()) {
            if (!sprx().isEmpty() && !QFileInfo(sprx()).isFile())
                return Error(ErrorCode::NotFound, QStringLiteral("The runtime %1 does not exist.").arg(native(sprx())));
            if (sprx().isEmpty())
                if (const QString problem = ampr::bundledRuntimeProblem(); !problem.isEmpty())
                    return Error(ErrorCode::DependencyMissing, problem);
        }
        const QString f = formatOf(t);
        if (f != u"folder" && (!m_factory || !m_factory->contains(editKind(f))))
            return Error(ErrorCode::Unsupported, QStringLiteral("Editing this kind of image is not available in this build."));
        return success();
    }

    Result<JobOutcome> run(JobContext& ctx) override
    {
        FW_TRY(validate(ctx.settings));
        ctx.progress->setPhases(phases(), phaseWeights());
        ctx.progress->beginPhase(0, 0);
        ctx.progress->setCurrentItem(native(target()));
        FW_TRY_ASSIGN(Inspected in, inspect(target(), ctx.token));
        if (!ctx.token.checkpoint())
            return Error::cancelled();
        const GameRuntimeState& s = in.state;
        ctx.log.info(QStringLiteral("%1: %2%3, %4.")
                         .arg(QFileInfo(target()).fileName(),
                              s.hasRuntime() ? QStringLiteral("%1 is %2").arg(s.runtimePath, s.runtime.describe())
                                             : QStringLiteral("no fakelib/libSceAmpr.sprx"),
                              s.packed() ? QStringLiteral(", files in %1 packs").arg(ampr::packKindName(s.packs)) : QString(),
                              s.indexPath.isEmpty() ? QStringLiteral("no ampr_emu.index") : QStringLiteral("ampr_emu.index of %1").arg(formatBytes(in.index.size()))));
        return removing() ? remove(ctx, in) : update(ctx, in);
    }

private:
    QString target() const { return m_p.value(QStringLiteral("target")).toString(); }
    QString sprx() const { return m_p.value(QStringLiteral("sprx")).toString().trimmed(); }
    bool removing() const { return m_p.value(QStringLiteral("mode")).toString() == u"remove"; }
    bool allowDowngrade() const { return m_p.value(QStringLiteral("allowDowngrade")).toBool(false); }
    bool isFolder() const { return QFileInfo(target()).isDir(); }
    static QString editKind(const QString& format) { return format == u"ffpkg" ? ufs2::kinds::kEdit : exfat::kJobEdit; }

    struct Change {
        bool runtime = false;      // write `runtimeBytes`
        QByteArray runtimeBytes;
        qint64 runtimeTime = 0;
        enum class Index { Keep, Write, Delete } index = Index::Keep;
        QByteArray indexBytes;
        bool deleteRuntime = false;
        bool deleteFolder = false; // the runtime's folder, emptied
    };

    Result<JobOutcome> update(JobContext& ctx, Inspected& in)
    {
        const GameRuntimeState& s = in.state;
        const QString name = QFileInfo(target()).fileName();
        if (!s.hasRuntime())
            return Error(ErrorCode::InvalidArgument, QStringLiteral("%1 has no fakelib/libSceAmpr.sprx: it does not use the AMPR "
                                                                    "runtime, so there is nothing to update.")
                                                         .arg(name));
        QByteArray fresh;
        if (sprx().isEmpty()) {
            FW_TRY_ASSIGN(fresh, ampr::loadBundledRuntime());
        } else {
            FW_TRY_ASSIGN(fresh, readLocal(sprx(), kMaxRuntimeBytes));
            FW_TRY(checkRuntimeCandidate(fresh, QFileInfo(sprx()).fileName()));
        }
        const ampr::RuntimeInfo now = ampr::identifyRuntime(fresh);
        if (!allowDowngrade() && s.runtime.kind == ampr::RuntimeKind::AmprEmuNg && now.kind == ampr::RuntimeKind::AmprEmuNg
            && ampr::compareVersions(s.runtime.version, now.version) > 0)
            return Error(ErrorCode::InvalidArgument, QStringLiteral("%1 has ampr-emu-ng %2, newer than the chosen %3. Nothing was "
                                                                    "changed; allow replacing a newer runtime to go ahead.")
                                                         .arg(name, s.runtime.version, now.version));

        JobOutcome o;
        Change c;
        c.runtime = in.runtime != fresh;
        c.runtimeBytes = fresh;
        c.runtimeTime = QDateTime::currentSecsSinceEpoch();
        QString indexNote;
        if (s.packed()) {
            // The packs' files are in the index; only the runtime's own row changes.
            if (s.indexPath.isEmpty()) {
                o.warnings << QStringLiteral("This packed game has no ampr_emu.index; pack it again to make one.");
                indexNote = QStringLiteral("none (packed game)");
            } else if (c.runtime) {
                QByteArray patched = in.index;
                auto found = patchAmprIndexRow(patched, s.runtimePath.toUtf8(), fresh.size(), c.runtimeTime);
                if (!found.ok()) {
                    o.warnings << QStringLiteral("ampr_emu.index could not be read (%1); it was left as it is.").arg(found.error().message);
                    indexNote = QStringLiteral("kept (unreadable)");
                } else if (!found.value()) {
                    o.warnings << QStringLiteral("ampr_emu.index lists no %1; it was left as it is.").arg(s.runtimePath);
                    indexNote = QStringLiteral("kept (no row for the runtime)");
                } else {
                    c.index = Change::Index::Write;
                    c.indexBytes = patched;
                    indexNote = QStringLiteral("runtime row updated");
                }
            } else {
                indexNote = QStringLiteral("kept");
            }
        } else if (in.indexIsFolder) {
            indexNote = QStringLiteral("kept (a folder is called ampr_emu.index)");
        } else {
            // The builds' "Auto" rule, for the files as they will be.
            std::vector<pfs::AmprFile> files;
            if (isFolder()) {
                FW_TRY_ASSIGN(pfs::AmprLocalScan scan, pfs::scanAmprFolder(QFileInfo(target()).absoluteFilePath(), ctx.token));
                files = std::move(scan.files);
            } else {
                FW_TRY_ASSIGN(files, imageFiles(target(), s.format, ctx.token));
            }
            if (c.runtime)
                for (pfs::AmprFile& f : files)
                    if (QString::fromUtf8(f.relPath).compare(s.runtimePath, Qt::CaseInsensitive) == 0) {
                        f.size = fresh.size();
                        f.mtime = c.runtimeTime;
                    }
            pfs::AmprToolRows rows = pfs::amprToolRows(std::move(files));
            if (const QString w = pfs::amprLeftOutLogLine(rows.skippedRuntime); !w.isEmpty()) {
                o.warnings << w;
                ctx.log.warn(w);
            }
            const QByteArray built = pfs::buildAmprIndex(rows.rows);
            if (built == in.index || built.isEmpty()) {
                indexNote = QStringLiteral("kept (up to date)");
            } else {
                c.index = Change::Index::Write;
                c.indexBytes = built;
                indexNote = s.indexPath.isEmpty() ? QStringLiteral("added") : QStringLiteral("rebuilt");
            }
        }
        if (!ctx.token.checkpoint())
            return Error::cancelled();

        o.details.insert(QStringLiteral("mode"), QStringLiteral("update"));
        o.details.insert(QStringLiteral("format"), s.format);
        o.details.insert(QStringLiteral("previousRuntime"), s.runtime.describe());
        o.details.insert(QStringLiteral("runtime"), now.describe());
        o.details.insert(QStringLiteral("index"), indexNote);
        ctx.log.info(QStringLiteral("Runtime: %1 → %2. ampr_emu.index: %3.").arg(s.runtime.describe(), now.describe(), indexNote));
        if (s.packs == ampr::PackKind::Lz4 && c.runtime)
            o.warnings << QStringLiteral("This game's files are in LZ4 asset packs (ampr_assets.index): check on the console that the new "
                                         "runtime reads them before you delete another copy of the game.");
        if (!c.runtime && c.index == Change::Index::Keep) {
            o.verification = Verification::NotRun;
            o.verificationDetail = QStringLiteral("Nothing needed to change.");
            o.summary = QStringLiteral("%1 already has %2; ampr_emu.index %3.").arg(name, now.describe(), indexNote);
            o.outputs << target();
            return o;
        }
        FW_TRY(apply(ctx, in, c, o));
        if (o.verification != Verification::Failed)
            o.summary = c.runtime ? QStringLiteral("%1: runtime %2 → %3; ampr_emu.index %4.").arg(name, s.runtime.describe(), now.describe(), indexNote)
                                  : QStringLiteral("%1: runtime already %2; ampr_emu.index %3.").arg(name, now.describe(), indexNote);
        ctx.log.info(o.summary);
        return o;
    }

    Result<JobOutcome> remove(JobContext& ctx, Inspected& in)
    {
        const GameRuntimeState& s = in.state;
        const QString name = QFileInfo(target()).fileName();
        if (s.packed())
            return Error(ErrorCode::InvalidArgument, QStringLiteral("%1 keeps its files in %2 packs, which only the AMPR runtime can "
                                                                    "read: the game cannot run without it. Nothing was changed.")
                                                         .arg(name, ampr::packKindName(s.packs)));
        JobOutcome o;
        o.details.insert(QStringLiteral("mode"), QStringLiteral("remove"));
        o.details.insert(QStringLiteral("format"), s.format);
        o.details.insert(QStringLiteral("previousRuntime"), s.runtime.describe());
        if (!s.hasRuntime() && s.indexPath.isEmpty()) {
            o.verification = Verification::NotRun;
            o.verificationDetail = QStringLiteral("Nothing needed to change.");
            o.summary = QStringLiteral("%1 has no AMPR runtime to remove.").arg(name);
            o.outputs << target();
            return o;
        }
        Change c;
        c.deleteRuntime = s.hasRuntime();
        c.deleteFolder = s.hasRuntime() && s.fakelibEntries == 1;
        c.index = s.indexPath.isEmpty() ? Change::Index::Keep : Change::Index::Delete;
        ctx.log.info(QStringLiteral("Removing %1%2%3.")
                         .arg(s.hasRuntime() ? s.runtimePath + QStringLiteral(" (") + s.runtime.describe() + u')' : QString(),
                              s.hasRuntime() && !s.indexPath.isEmpty() ? QStringLiteral(" and ") : QString(),
                              s.indexPath.isEmpty() ? QString() : s.indexPath));
        FW_TRY(apply(ctx, in, c, o));
        QStringList removed;
        if (s.hasRuntime())
            removed << s.runtimePath;
        if (!s.indexPath.isEmpty())
            removed << s.indexPath;
        if (o.verification != Verification::Failed)
            o.summary = QStringLiteral("%1: the AMPR runtime was removed (%2).").arg(name, removed.join(QStringLiteral(", ")));
        ctx.log.info(o.summary);
        return o;
    }

    Status apply(JobContext& ctx, Inspected& in, const Change& c, JobOutcome& o)
    {
        return isFolder() ? applyToFolder(ctx, in, c, o) : applyToImage(ctx, in, c, o);
    }

    Status applyToFolder(JobContext& ctx, Inspected& in, const Change& c, JobOutcome& o)
    {
        const GameRuntimeState& s = in.state;
        const QDir root(QFileInfo(target()).absoluteFilePath());
        const QString runtimeFile = root.filePath(s.runtimePath);
        const QString indexFile = root.filePath(s.indexPath.isEmpty() ? pfs::kAmprIndexName : s.indexPath);
        const qint64 bytes = (c.runtime ? c.runtimeBytes.size() : 0) + (c.index == Change::Index::Write ? c.indexBytes.size() : 0);
        ctx.progress->beginPhase(1, bytes);
        FW_TRY(ensureFreeSpace(root.absolutePath(), bytes, general::freeSpaceMarginBytes(ctx.settings)));
        // Both new files are written and read back before either takes its
        // name: a failure or a cancel up to here changes nothing.
        std::unique_ptr<PartFile> rt, ix;
        if (c.runtime) {
            FW_TRY_ASSIGN(rt, stageInFolder(runtimeFile, c.runtimeBytes, c.runtimeTime));
            ctx.progress->advance(c.runtimeBytes.size());
        }
        if (c.index == Change::Index::Write) {
            FW_TRY_ASSIGN(ix, stageInFolder(indexFile, c.indexBytes, 0));
            ctx.progress->advance(c.indexBytes.size());
        }
        if (!ctx.token.checkpoint())
            return Error::cancelled();
        // From here on the change is made whole: no cancel between the two.
        if (rt)
            FW_TRY(rt->commit(true));
        if (ix) {
            if (auto done = ix->commit(true); !done.ok())
                return Error(done.error().code, QStringLiteral("The runtime was replaced, but ampr_emu.index could not be: %1 Make it again "
                                                               "with the AMPR index tool.")
                                                    .arg(done.error().message));
        }
        if (c.deleteRuntime) {
            QFile f(toLongPath(runtimeFile));
            if (!f.remove())
                return Error(ErrorCode::IoError, QStringLiteral("Could not remove %1.").arg(native(runtimeFile)), f.errorString());
            if (c.deleteFolder)
                (void)root.rmdir(QFileInfo(runtimeFile).absolutePath()); // only when empty
        }
        if (c.index == Change::Index::Delete) {
            QFile f(toLongPath(indexFile));
            if (!f.remove())
                return Error(ErrorCode::IoError, QStringLiteral("Could not remove %1.").arg(native(indexFile)), f.errorString());
        }
        return check(ctx, c, o);
    }

    Status applyToImage(JobContext& ctx, Inspected& in, const Change& c, JobOutcome& o)
    {
        const GameRuntimeState& s = in.state;
        const QString runtimeInImage = u'/' + s.runtimePath;
        const QString indexInImage = u'/' + (s.indexPath.isEmpty() ? pfs::kAmprIndexName : s.indexPath);
        QString runtimeLocal, indexLocal;
        if (c.runtime) {
            FW_TRY_ASSIGN(runtimeLocal, stageFile(ctx.tempDir, QStringLiteral("runtime"), kRuntimeName, c.runtimeBytes, c.runtimeTime));
        }
        if (c.index == Change::Index::Write) {
            FW_TRY_ASSIGN(indexLocal, stageFile(ctx.tempDir, QStringLiteral("index"), pfs::kAmprIndexName, c.indexBytes, c.runtimeTime));
        }
        const bool hadIndex = !s.indexPath.isEmpty();
        QJsonArray ops;
        if (s.format == u"ffpkg") {
            std::vector<ufs2::EditOp> e;
            const auto add = [&e](ufs2::EditOp::Kind k, const QString& path, const QString& source = {}) {
                ufs2::EditOp op;
                op.kind = k;
                op.path = path;
                op.source = source;
                e.push_back(op);
            };
            if (c.runtime)
                add(ufs2::EditOp::Kind::Replace, runtimeInImage, runtimeLocal);
            if (c.deleteRuntime)
                add(ufs2::EditOp::Kind::Delete, c.deleteFolder ? u'/' + s.runtimePath.section(u'/', 0, 0) : runtimeInImage);
            if (c.index == Change::Index::Write)
                add(hadIndex ? ufs2::EditOp::Kind::Replace : ufs2::EditOp::Kind::Add, indexInImage, indexLocal);
            if (c.index == Change::Index::Delete)
                add(ufs2::EditOp::Kind::Delete, indexInImage);
            ops = ufs2::editOpsToJson(e);
        } else {
            std::vector<exfat::EditOp> e;
            const auto add = [&e](exfat::EditOp::Kind k, const QString& path, const QString& local = {}) {
                exfat::EditOp op;
                op.kind = k;
                op.imagePath = path;
                op.localPath = local;
                e.push_back(op);
            };
            if (c.runtime)
                add(exfat::EditOp::Kind::Replace, runtimeInImage, runtimeLocal);
            if (c.deleteRuntime)
                add(exfat::EditOp::Kind::Delete, c.deleteFolder ? u'/' + s.runtimePath.section(u'/', 0, 0) : runtimeInImage);
            if (c.index == Change::Index::Write)
                add(hadIndex ? exfat::EditOp::Kind::Replace : exfat::EditOp::Kind::Add, indexInImage, indexLocal);
            if (c.index == Change::Index::Delete)
                add(exfat::EditOp::Kind::Delete, indexInImage);
            ops = exfat::editOpsToJson(e);
        }
        // The image's edit job: it keeps the original until the edited image
        // has verified (and undoes the edit when it does not).
        FW_TRY_ASSIGN(auto job, m_factory->create(editKind(s.format), QJsonObject{{QStringLiteral("image"), target()}, {QStringLiteral("operations"), ops}}));
        FW_TRY(job->validate(ctx.settings));
        EditStage stage(ctx.progress, 1);
        JobContext sub = ctx;
        sub.progress = stage.reporter();
        sub.progress->setPhases(job->phases(), job->phaseWeights(ctx.settings));
        auto edited = job->run(sub);
        sub.progress->flush();
        if (!edited.ok())
            return edited.error();
        o.warnings << edited->warnings;
        if (edited->verification == Verification::Failed) {
            o.verification = Verification::Failed;
            o.verificationDetail = edited->verificationDetail;
            o.summary = QStringLiteral("Not changed: the edited image did not verify. %1").arg(edited->summary);
            return success();
        }
        if (edited->details.value(QStringLiteral("verificationCancelled")).toBool()) {
            // Cancelled while the edited image was verified (GitHub #97): the
            // edit job kept it after its quick check; it is not verified.
            o.verification = Verification::Skipped;
            o.verificationDetail = edited->verificationDetail;
            o.details.insert(QStringLiteral("verificationCancelled"), true);
            o.outputs << target();
            return success();
        }
        return check(ctx, c, o, edited->verificationDetail);
    }

    // Reads the game again: the runtime and the index are what was written,
    // or gone. Only then is the job done.
    Status check(JobContext& ctx, const Change& c, JobOutcome& o, const QString& imageDetail = {})
    {
        ctx.progress->beginPhase(2, 0);
        FW_TRY_ASSIGN(const Inspected after, inspect(target(), ctx.token.untilShutdown()));
        QStringList problems;
        if (c.runtime && after.runtime != c.runtimeBytes)
            problems << QStringLiteral("fakelib/libSceAmpr.sprx does not hold the new runtime");
        if (c.deleteRuntime && after.state.hasRuntime())
            problems << QStringLiteral("%1 is still there").arg(after.state.runtimePath);
        if (c.index == Change::Index::Write && after.index != c.indexBytes)
            problems << QStringLiteral("ampr_emu.index does not hold the new index");
        if (c.index == Change::Index::Delete && !after.state.indexPath.isEmpty())
            problems << QStringLiteral("ampr_emu.index is still there");
        o.outputs << target();
        if (!problems.isEmpty()) {
            o.verification = Verification::Failed;
            o.verificationDetail = problems.join(QStringLiteral("; "));
            o.summary = QStringLiteral("The change did not read back as expected: %1.").arg(o.verificationDetail);
            ctx.log.error(o.summary);
            return success();
        }
        o.verification = Verification::Passed;
        QStringList read;
        if (c.runtime)
            read << QStringLiteral("runtime read back");
        if (c.index == Change::Index::Write)
            read << QStringLiteral("ampr_emu.index read back");
        if (c.deleteRuntime || c.index == Change::Index::Delete)
            read << QStringLiteral("removed files are gone");
        o.verificationDetail = imageDetail.isEmpty() ? read.join(QStringLiteral(", ")) : imageDetail + QStringLiteral("; ") + read.join(QStringLiteral(", "));
        return success();
    }

    QJsonObject m_p;
    const JobFactory* m_factory;
};

} // namespace

Result<GameRuntimeState> inspectGameRuntime(const QString& path, const CancellationToken& token)
{
    FW_TRY_ASSIGN(Inspected in, inspect(path, token));
    return in.state;
}

QString runtimeEditProblem(const QString& path)
{
    const QString f = formatOf(path);
    if (f.isEmpty())
        return QStringLiteral("%1 is not a game folder or an .exfat, .zstd or .ffpkg image.").arg(QFileInfo(path).fileName());
    if (isPfs(f))
        return QStringLiteral("%1 is a PFS image (.%2), which cannot be changed in place. Convert it to .exfat or .ffpkg (Image tools › "
                              "Convert), change the runtime there, and convert it back if you need to.")
            .arg(QFileInfo(path).fileName(), f);
    return {};
}

Result<ampr::RuntimeInfo> checkRuntimeCandidate(const QByteArray& bytes, const QString& name)
{
    const bool self = bytes.startsWith(QByteArray::fromHex("4f153d1d"));
    const bool elf = bytes.startsWith(QByteArray::fromHex("7f454c46"));
    const ampr::RuntimeInfo info = ampr::identifyRuntime(bytes);
    if ((!self && !elf) || (info.kind != ampr::RuntimeKind::AmprEmuNg && info.kind != ampr::RuntimeKind::AmprEmu))
        return Error(ErrorCode::InvalidArgument, QStringLiteral("%1 is not a libSceAmpr.sprx of ampr-emu-ng or ampr_emu. Choose the "
                                                                "libSceAmpr.sprx of an ampr-emu-ng release.")
                                                     .arg(name));
    return info;
}

Result<bool> patchAmprIndexRow(QByteArray& index, const QByteArray& relPath, qint64 size, qint64 mtime)
{
    FW_TRY_ASSIGN(const qint64 rec, findRow(index, relPath));
    if (rec < 0)
        return false;
    uchar* d = reinterpret_cast<uchar*>(index.data());
    qToLittleEndian<quint64>(quint64(size), d + rec + 8);
    qToLittleEndian<qint64>(mtime, d + rec + 16);
    return true;
}

Result<std::pair<qint64, qint64>> amprIndexRow(const QByteArray& index, const QByteArray& relPath)
{
    FW_TRY_ASSIGN(const qint64 rec, findRow(index, relPath));
    if (rec < 0)
        return Error(ErrorCode::NotFound, QStringLiteral("ampr_emu.index lists no %1.").arg(QString::fromUtf8(relPath)));
    const uchar* d = reinterpret_cast<const uchar*>(index.constData());
    return std::pair<qint64, qint64>(qint64(qFromLittleEndian<quint64>(d + rec + 8)), qFromLittleEndian<qint64>(d + rec + 16));
}

void registerRuntimeJob(ModuleContext& ctx)
{
    const JobFactory* factory = &ctx.jobs;
    ctx.jobs.add(kRuntimeJob, QStringLiteral("Update or remove the AMPR runtime"),
                 [factory](const QJsonObject& p) -> Result<std::unique_ptr<Job>> { return std::unique_ptr<Job>(new RuntimeJob(p, factory)); });
}

} // namespace fw::integration
