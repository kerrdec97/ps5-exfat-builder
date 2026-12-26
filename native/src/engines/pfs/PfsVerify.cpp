// Verification and extraction of PFS / FFPFSC images. Extraction follows
// Lazy_MkPFS lazy_mkpfs/inspect.py extract_pfs_image; verification follows
// validate_source_match but is strict about sizes. GPL-3.0-or-later.

#include "engines/pfs/PfsVerify.h"

#include "core/ArchiveStream.h"
#include "core/FileUtil.h"
#include "core/ParallelWork.h"
#include "core/PathSafety.h"
#include "engines/pfs/AmprIndex.h"
#include "engines/pfs/PfsIo.h"
#include "engines/pfs/PfsReader.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSet>

#include <algorithm>
#include <atomic>
#include <map>
#include <set>

namespace fw::pfs {

namespace {

constexpr int kMaxListed = 50;
const char* const kExtractMarker = ".fw-pfs-extract";

struct Opened {
    std::shared_ptr<FileByteSource> file;
    std::unique_ptr<PfsImage> outer;
    std::unique_ptr<PfsImage> inner; // nested image, refers to `outer`
    const PfsEntry* nestedEntry = nullptr;

    const PfsImage& target() const { return inner ? *inner : *outer; }
};

// A container holds one file: its only reader gets all of the read-ahead.
void setThreads(PfsImage& image, const ReadThreads& threads)
{
    image.setDecodeThreads(threads.decode, int(std::min<size_t>(size_t(std::max(1, threads.files)), image.files().size())));
}

Result<std::unique_ptr<PfsImage>> openPath(const QString& path, std::shared_ptr<FileByteSource>& keep, const ReadThreads& threads = {})
{
    keep = std::make_shared<FileByteSource>(path);
    FW_TRY(keep->open());
    auto image = PfsImage::open(keep);
    if (image.ok())
        setThreads(*image.value(), threads);
    return image;
}

// A container holding one nested PFS image.
bool looksNested(const PfsImage& outer, bool probeContent)
{
    if (outer.files().size() != 1 || !outer.dirs().empty())
        return false;
    const PfsEntry& e = outer.files().front();
    const QByteArray low = asciiLower(e.path);
    if (low == kNestedImageName || low.endsWith(".ffpfs"))
        return true;
    if (!probeContent)
        return false;
    auto src = outer.openFile(outer.inodes()[e.inode]);
    if (!src.ok() || (*src)->size() < 0x400)
        return false;
    char head[16];
    if (!(*src)->readAt(0, head, 16).ok())
        return false;
    return getI64(head + 8) == kPfsMagic;
}

Status openNested(Opened& o, const ReadThreads& threads = {})
{
    o.nestedEntry = &o.outer->files().front();
    FW_TRY_ASSIGN(auto src, o.outer->openFile(o.outer->inodes()[o.nestedEntry->inode]));
    FW_TRY_ASSIGN(o.inner, PfsImage::open(src));
    setThreads(*o.inner, threads); // for files compressed inside it, too
    return success();
}

QString rel(const QByteArray& p) { return QString::fromLatin1(p); }

// Compares one image file with its source. `content` false: size only.
Status compareFile(const PfsImage& img, const PfsEntry& e, const SourceFile& src, const SourcePlan& plan, bool content,
                   VerifyReport& rep, const CancellationToken& token, const ProgressHooks& hooks)
{
    const Inode& ino = img.inodes()[e.inode];
    const qint64 logical = ino.logicalSize();
    const qint64 bs = img.header().blockSize;
    bool padded = false;
    if (logical != src.size) {
        if (ino.isCompressed() && logical == ceilDiv(src.size, bs) * bs) {
            padded = true;
        } else {
            rep.fail(QStringLiteral("Different size: %1 (image %2 bytes, source %3 bytes)")
                         .arg(rel(e.path))
                         .arg(logical)
                         .arg(src.size));
            return success();
        }
    }
    ++rep.filesChecked;
    if (padded)
        ++rep.paddedFiles;
    if (!content)
        return success();

    if (src.hasDigest) {
        // Streamed from an archive (no folder to compare with): the file's
        // bytes in the image against the digest taken while it was written.
        if (hooks.item)
            hooks.item(rel(e.path));
        archive::ContentDigest digest;
        qint64 pos = 0;
        bool dirtyPadding = false;
        const Status st = img.readFile(ino, [&](const char* d, qint64 len) -> Status {
            const qint64 inSrc = std::clamp<qint64>(src.size - pos, 0, len);
            digest.add(d, inSrc);
            for (qint64 i = inSrc; i < len; ++i)
                if (d[i] != 0) {
                    dirtyPadding = true;
                    return Error(ErrorCode::VerificationFailed, QStringLiteral("padding"));
                }
            pos += len;
            if (hooks.advance && inSrc > 0)
                hooks.advance(inSrc);
            return success();
        }, token);
        if (!st.ok() && st.error().code != ErrorCode::VerificationFailed)
            return st;
        if (dirtyPadding)
            rep.fail(QStringLiteral("Different content: %1 (bytes after the end of the file are not zero)").arg(rel(e.path)));
        else if (digest.value() != src.digest)
            rep.fail(QStringLiteral("Different content: %1 (not what was read from the archive)").arg(rel(e.path)));
        else
            rep.bytesChecked += std::min(pos, src.size);
        return success();
    }

    std::unique_ptr<SeqSource> in;
    if (src.generated) {
        in = std::make_unique<MemorySeqSource>(src.content);
    } else if (src.archiveItem >= 0) {
        // A zipped dump: the file out of the ZIP again (its CRC-32 checked as well).
        in = openPlanFile(src, plan);
    } else {
        auto f = std::make_unique<FileSeqSource>(src.absPath);
        const Status st = f->open();
        if (!st.ok()) {
            rep.fail(QStringLiteral("Could not read the source of %1: %2").arg(rel(e.path), st.error().message));
            return success();
        }
        if (f->size() != src.size) {
            rep.fail(QStringLiteral("Source changed since the build: %1").arg(rel(e.path)));
            return success();
        }
        in = std::move(f);
    }
    if (hooks.item)
        hooks.item(rel(e.path));
    qint64 pos = 0;
    qint64 diffAt = -1;
    bool dirtyPadding = false;
    QByteArray buf;
    const Status st = img.readFile(ino, [&](const char* d, qint64 len) -> Status {
        const qint64 inSrc = std::clamp<qint64>(src.size - pos, 0, len);
        if (inSrc > 0) {
            buf.resize(qsizetype(inSrc));
            FW_TRY_ASSIGN(const qint64 got, in->read(buf.data(), inSrc));
            if (got != inSrc || std::memcmp(buf.constData(), d, size_t(inSrc)) != 0) {
                qint64 i = 0;
                while (i < got && buf[qsizetype(i)] == d[i])
                    ++i;
                diffAt = pos + i;
                return Error(ErrorCode::VerificationFailed, QStringLiteral("difference"));
            }
        }
        for (qint64 i = inSrc; i < len; ++i)
            if (d[i] != 0) {
                dirtyPadding = true;
                return Error(ErrorCode::VerificationFailed, QStringLiteral("padding"));
            }
        pos += len;
        if (hooks.advance && inSrc > 0)
            hooks.advance(inSrc);
        return success();
    }, token);
    if (!st.ok()) {
        if (st.error().code != ErrorCode::VerificationFailed)
            return st;
        if (diffAt >= 0 && src.generated && asciiLower(e.path) == "ampr_emu.index") {
            // The generated index stores every file's modification time. A
            // source that was copied or touched since the build gives other
            // times; the index is still right when nothing else differs.
            QByteArray stored;
            FW_TRY(img.readFile(ino, [&](const char* d, qint64 len) -> Status {
                stored.append(d, qsizetype(len));
                return success();
            }, token));
            stored.truncate(qsizetype(src.size));
            if (amprIndexesDifferOnlyInTimes(stored, src.content)) {
                rep.warnings << QStringLiteral("ampr_emu.index in the image holds other file times than the source has now "
                                               "(its paths and sizes match).");
                rep.bytesChecked += src.size;
                return success();
            }
        }
        if (diffAt >= 0)
            rep.fail(QStringLiteral("Different content: %1 (first difference at byte %2)").arg(rel(e.path)).arg(diffAt));
        else if (dirtyPadding)
            rep.fail(QStringLiteral("Different content: %1 (bytes after the end of the file are not zero)")
                         .arg(rel(e.path)));
        return success();
    }
    rep.bytesChecked += std::min(pos, src.size);
    return success();
}

// Adds what was found about one file.
void addTo(VerifyReport& rep, const VerifyReport& part)
{
    rep.passed = rep.passed && part.passed;
    for (const QString& p : part.problems)
        if (rep.problems.size() < kMaxListed)
            rep.problems << p;
    rep.problemCount += part.problemCount;
    rep.filesChecked += part.filesChecked;
    rep.bytesChecked += part.bytesChecked;
    rep.paddedFiles += part.paddedFiles;
    rep.warnings << part.warnings;
}

Status compareTree(const PfsImage& img, const SourcePlan& plan, bool content, VerifyReport& rep,
                   const CancellationToken& token, const ProgressHooks& hooks, int threads)
{
    std::set<QByteArray> planned;
    std::set<QByteArray> plannedDirs;
    for (const SourceFile& f : plan.files) {
        planned.insert(f.relPath);
        QByteArray p = f.relPath;
        for (qsizetype slash = p.lastIndexOf('/'); slash > 0; slash = p.lastIndexOf('/')) {
            p.truncate(slash);
            plannedDirs.insert(p);
        }
    }
    std::vector<const PfsEntry*> entries(plan.files.size(), nullptr);
    for (size_t i = 0; i < plan.files.size(); ++i) {
        const SourceFile& f = plan.files[i];
        const PfsEntry* e = img.findFile(f.relPath);
        // The dump's own index is planned under the name the runtime opens; an
        // image made before that has the folder's spelling (AMPR_EMU.INDEX).
        if (!e && !f.generated && f.relPath == "ampr_emu.index") {
            const QByteArray own = QFileInfo(f.absPath).fileName().toLatin1();
            if (own != f.relPath && (e = img.findFile(own)))
                planned.insert(own);
        }
        entries[i] = e;
    }
    // Each file has a report of its own; together they read as if the files
    // had been compared one after another.
    std::vector<VerifyReport> parts(plan.files.size());
    Status compared = forEachParallel(plan.files.size(), content ? threads : 1, token, [&](size_t i, int) -> Status {
        const SourceFile& f = plan.files[i];
        if (!entries[i]) {
            parts[i].fail(QStringLiteral("Missing from the image: %1").arg(rel(f.relPath)));
            return success();
        }
        return compareFile(img, *entries[i], f, plan, content, parts[i], token, hooks);
    });
    for (const VerifyReport& part : parts)
        addTo(rep, part);
    FW_TRY(compared);
    for (const PfsEntry& e : img.files())
        if (!planned.count(e.path))
            rep.fail(QStringLiteral("Not in the source: %1").arg(rel(e.path)));
    for (const PfsEntry& d : img.dirs())
        if (!plannedDirs.count(d.path))
            rep.fail(QStringLiteral("Folder not in the source: %1").arg(rel(d.path)));
    return success();
}

Status decodeAll(const PfsImage& img, VerifyReport& rep, const CancellationToken& token, const ProgressHooks& hooks, int threads)
{
    std::atomic<qint64> bytes{0};
    const Status st = forEachParallel(img.files().size(), threads, token, [&](size_t i, int) -> Status {
        const PfsEntry& e = img.files()[i];
        if (hooks.item)
            hooks.item(rel(e.path));
        return img.readFile(img.inodes()[e.inode], [&](const char*, qint64 len) {
            bytes += len;
            if (hooks.advance)
                hooks.advance(len);
            return success();
        }, token);
    });
    rep.bytesChecked += bytes;
    return st;
}

Result<Opened> openForVerify(const QString& image, const VerifyExpectation& expect, VerifyReport& rep, const ReadThreads& threads)
{
    Opened o;
    FW_TRY_ASSIGN(o.outer, openPath(image, o.file, threads));
    rep.warnings << o.outer->warnings();
    const bool wantNested = expect.kind == VerifyExpectation::Kind::Folder && expect.format == OutputFormat::Container;
    if (wantNested) {
        if (o.outer->files().size() != 1 || !o.outer->dirs().empty()
            || o.outer->files().front().path != kNestedImageName) {
            rep.fail(QStringLiteral("The container does not hold exactly one %1.").arg(rel(kNestedImageName)));
            return o;
        }
        FW_TRY(openNested(o, threads));
    } else if (expect.kind == VerifyExpectation::Kind::None && looksNested(*o.outer, true)) {
        FW_TRY(openNested(o, threads));
    }
    if (o.inner) {
        rep.nested = true;
        rep.warnings << o.inner->warnings();
    }
    for (const PfsImage* img : {o.outer.get(), o.inner.get()})
        if (img && !img->cutOffProblem().isEmpty())
            rep.fail(img->cutOffProblem());
    return o;
}

QString summaryFor(const VerifyReport& rep, VerifyDepth depth)
{
    if (!rep.passed && rep.cancelled)
        return QStringLiteral("%1 problem(s) found before verification was cancelled; first: %2")
            .arg(rep.problemCount)
            .arg(rep.problems.value(0));
    if (!rep.passed)
        return QStringLiteral("%1 problem(s) found; first: %2").arg(rep.problemCount).arg(rep.problems.value(0));
    QString s = depth == VerifyDepth::Full && rep.contentCompared
        ? QStringLiteral("%1 file(s) compared byte for byte, all identical").arg(formatCount(rep.filesChecked))
        : QStringLiteral("%1 file(s) checked, structure and compressed blocks intact").arg(formatCount(rep.filesChecked));
    if (rep.paddedFiles > 0)
        s += QStringLiteral(" (%1 compressed file(s) zero-padded to the block size)").arg(rep.paddedFiles);
    return s;
}

} // namespace

void VerifyReport::fail(const QString& what)
{
    passed = false;
    ++problemCount;
    if (problems.size() < kMaxListed)
        problems << what;
}

Result<ImageSummary> inspectImage(const QString& image)
{
    ImageSummary sum;
    Opened o;
    FW_TRY_ASSIGN(o.outer, openPath(image, o.file));
    sum.imageBytes = o.file->size();
    sum.warnings << o.outer->warnings();
    if (o.outer->files().size() == 1 && o.outer->dirs().empty())
        sum.singleFile = o.outer->files().front().path;
    sum.outerFiles = qint64(o.outer->files().size());
    for (const PfsEntry& e : o.outer->files())
        sum.outerBytes += o.outer->inodes()[e.inode].logicalSize();
    if (looksNested(*o.outer, true)) {
        FW_TRY(openNested(o));
        sum.nested = true;
        sum.warnings << o.inner->warnings();
    }
    const PfsImage& t = o.target();
    sum.timestamp = t.inodes().empty() ? 0 : t.inodes().front().time;
    sum.files = qint64(t.files().size());
    sum.dirs = qint64(t.dirs().size());
    for (const PfsEntry& e : t.files())
        sum.logicalBytes += t.inodes()[e.inode].logicalSize();
    sum.blockSize = t.header().blockSize;
    sum.caseInsensitive = t.header().caseInsensitive();
    return sum;
}

Result<qint64> verifyWorkBytes(const QString& image, const VerifyExpectation& expect, VerifyDepth depth)
{
    if (depth == VerifyDepth::Full) {
        if (expect.kind == VerifyExpectation::Kind::Folder && expect.plan)
            return expect.plan->totalBytes;
        if (expect.kind == VerifyExpectation::Kind::File)
            return QFileInfo(expect.file).size();
    }
    // Structure: the logical size of the outer image's files.
    std::shared_ptr<FileByteSource> keep;
    FW_TRY_ASSIGN(auto img, openPath(image, keep));
    qint64 total = 0;
    for (const PfsEntry& e : img->files())
        total += img->inodes()[e.inode].logicalSize();
    return total;
}

Result<VerifyReport> verifyImage(const QString& image, const VerifyExpectation& expect, VerifyDepth depth,
                                 const CancellationToken& token, const ProgressHooks& hooks, const ReadThreads& threads)
{
    VerifyReport rep;
    FW_TRY_ASSIGN(Opened o, openForVerify(image, expect, rep, threads));
    if (!rep.passed) {
        rep.summary = summaryFor(rep, depth);
        return rep;
    }
    const bool full = depth == VerifyDepth::Full;
    // A cancel ends the check; a problem it found before still fails it.
    const auto stopped = [](const Status& st, const VerifyReport& found) {
        return !st.ok() && (!st.error().isCancelled() || found.passed);
    };
    switch (expect.kind) {
    case VerifyExpectation::Kind::Folder:
        if (!expect.plan)
            return Error(ErrorCode::InvalidArgument, QStringLiteral("No source to compare with."));
        if (!full)
            FW_TRY(decodeAll(*o.outer, rep, token, hooks, threads.files));
        {
            VerifyReport tree;
            const Status compared = compareTree(o.target(), *expect.plan, full, tree, token, full ? hooks : ProgressHooks{}, threads.files);
            if (stopped(compared, tree))
                return compared.error();
            rep.cancelled = !compared.ok();
            rep.passed = tree.passed;
            rep.problems = tree.problems;
            rep.problemCount = tree.problemCount;
            rep.filesChecked = tree.filesChecked;
            rep.paddedFiles = tree.paddedFiles;
            rep.warnings << tree.warnings;
            if (full)
                rep.bytesChecked = tree.bytesChecked;
        }
        rep.contentCompared = full;
        break;
    case VerifyExpectation::Kind::File: {
        if (o.outer->files().size() != 1 || !o.outer->dirs().empty()
            || o.outer->files().front().path != expect.fileName) {
            rep.fail(QStringLiteral("The image does not hold exactly one file named %1.").arg(rel(expect.fileName)));
            break;
        }
        SourceFile src;
        src.relPath = expect.fileName;
        src.absPath = expect.file;
        src.size = QFileInfo(expect.file).size();
        if (!full)
            FW_TRY(decodeAll(*o.outer, rep, token, hooks, threads.files));
        const qint64 bytesBefore = rep.bytesChecked;
        const Status compared = compareFile(*o.outer, o.outer->files().front(), src, SourcePlan(), full, rep, token,
                                            full ? hooks : ProgressHooks{});
        if (stopped(compared, rep))
            return compared.error();
        rep.cancelled = !compared.ok();
        if (!full)
            rep.bytesChecked = bytesBefore;
        rep.contentCompared = full;
        break;
    }
    case VerifyExpectation::Kind::None:
        FW_TRY(decodeAll(*o.outer, rep, token, hooks, threads.files));
        rep.filesChecked = qint64(o.target().files().size());
        break;
    }
    rep.summary = summaryFor(rep, depth);
    return rep;
}

// ---- extraction ----------------------------------------------------------------------------

Result<ExtractReport> extractImage(const QString& image, const QString& outputDir, const ExtractOptions& options,
                                   const CancellationToken& token, const ProgressHooks& hooks)
{
    ExtractReport rep;
    Opened o;
    FW_TRY_ASSIGN(o.outer, openPath(image, o.file, options.threads));
    rep.warnings << o.outer->warnings();
    if (options.deep && looksNested(*o.outer, true)) {
        FW_TRY(openNested(o, options.threads));
        rep.nested = true;
        rep.warnings << o.inner->warnings();
    } else if (options.deep && o.outer->files().size() == 1 && o.outer->dirs().empty()) {
        rep.warnings << QStringLiteral("The container holds %1, which is not a PFS image; it was extracted as a file.")
                            .arg(rel(o.outer->files().front().path));
    }
    const PfsImage& img = o.target();
    if (const QString cut = img.cutOffProblem(); !cut.isEmpty())
        rep.warnings << cut;

    const QString out = QDir::cleanPath(QFileInfo(outputDir).absoluteFilePath());
    rep.output = out;
    const QFileInfo outInfo(out);
    if (outInfo.exists() && !outInfo.isDir())
        return Error(ErrorCode::AlreadyExists,
                     QStringLiteral("%1 exists and is not a folder.").arg(QDir::toNativeSeparators(out)));
    const bool outEmpty =
        !outInfo.exists() || QDir(out).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System).isEmpty();
    if (!outEmpty && !options.overwrite)
        return Error(ErrorCode::AlreadyExists,
                     QStringLiteral("%1 is not empty. Choose an empty folder or allow replacing its files.")
                         .arg(QDir::toNativeSeparators(out)));

    qint64 total = 0;
    for (const PfsEntry& e : img.files())
        total += img.inodes()[e.inode].logicalSize();
    QDir().mkpath(QFileInfo(out).absolutePath());
    FW_TRY(ensureFreeSpace(QFileInfo(out).absolutePath(), total, options.freeSpaceMargin));

    // A new or empty folder is filled through "<out>.part" and renamed at the end.
    const bool staged = outEmpty;
    const QString root = staged ? out + QStringLiteral(".part") : out;
    // The marker that says a leftover "<out>.part" is ours lives next to the
    // staged folder, not in it: an image may hold a file of any name.
    const QString markerPath = root + QStringLiteral(".extracting");
    if (staged) {
        if (QFileInfo::exists(root)) {
            // (Older versions kept the marker inside the staged folder.)
            if (!QFileInfo::exists(markerPath) && !QFileInfo::exists(root + u'/' + QLatin1String(kExtractMarker)))
                return Error(ErrorCode::AlreadyExists,
                             QStringLiteral("%1 already exists. Move or delete it and try again.")
                                 .arg(QDir::toNativeSeparators(root)));
            FW_TRY(removeTreeSafely(root));
        }
        QFile marker(markerPath);
        if (!marker.open(QIODevice::WriteOnly))
            return Error(ErrorCode::IoError,
                         QStringLiteral("Could not write to %1.").arg(QDir::toNativeSeparators(QFileInfo(out).absolutePath())));
        marker.close();
        if (!QDir().mkpath(root)) {
            QFile::remove(markerPath);
            return Error(ErrorCode::IoError, QStringLiteral("Could not create %1.").arg(QDir::toNativeSeparators(root)));
        }
    }
    struct Cleanup {
        QString path, marker;
        bool staged;
        bool active;
        ~Cleanup()
        {
            if (active)
                (void)removeTreeSafely(path);
            if (staged)
                QFile::remove(marker);
        }
    } cleanup{root, markerPath, staged, staged};

    // Image names are untrusted. Each one becomes a single safe component
    // (renamed where this drive cannot store it), and every path is checked to
    // stay inside `root`. Folders come before their contents (sorted paths).
    std::map<QByteArray, QString> hostDirs{{QByteArray(), QString()}};
    std::map<QByteArray, QSet<QString>> taken;
    // In a folder that has files already, the working names of the files named
    // so far: several files are written at the same time, and a later entry
    // called like one of them ("b.bin.fw.part" beside "b.bin") would replace
    // the file that is being written, or be removed as its leftover.
    std::map<QByteArray, QSet<QString>> working;
    // A file is written as its PartFile working name ("<name>.fw.part") until
    // it is whole, and that name is removed first as a leftover: a file whose
    // working name an extracted entry already has (any letter case on
    // Windows, where the image's sorted order puts "A.BIN.FW.PART" before
    // "a.bin") takes a free name instead, so that entry is not deleted.
    const auto hostPath = [&](const QByteArray& path, bool isFile) -> Result<QString> {
        const qsizetype slash = path.lastIndexOf('/');
        const QByteArray parent = slash < 0 ? QByteArray() : path.left(slash);
        const auto dir = hostDirs.find(parent);
        if (dir == hostDirs.end())
            return Error(ErrorCode::Internal, QStringLiteral("The folder of %1 was not extracted.").arg(rel(path)));
        const QString name = rel(slash < 0 ? path : path.mid(slash + 1));
        QString local = hostEntryName(name);
        QSet<QString>& used = taken[parent];
        QSet<QString>& inWork = working[parent];
        const auto clashes = [&](const QString& n) {
            return used.contains(hostNameKey(n)) || (isFile && used.contains(hostNameKey(PartFile::partPathFor(n))))
                   || inWork.contains(hostNameKey(n));
        };
        if (clashes(local)) {
            const QString stem = local;
            for (int k = 2; clashes(local); ++k)
                local = QStringLiteral("%1 (%2)").arg(stem).arg(k);
        }
        used.insert(hostNameKey(local));
        if (isFile && !staged)
            inWork.insert(hostNameKey(PartFile::partPathFor(local)));
        if (local != name)
            rep.renamed << QStringLiteral("%1 → %2").arg(rel(path), local);
        return dir->second.isEmpty() ? local : dir->second + u'/' + local;
    };

    for (const PfsEntry& d : img.dirs()) {
        FW_TRY_ASSIGN(const QString dirRel, hostPath(d.path, false));
        hostDirs.emplace(d.path, dirRel);
        FW_TRY_ASSIGN(const QString p, childPathInside(root, dirRel));
        const QFileInfo fi(p);
        if (fi.exists() && !fi.isDir())
            return Error(ErrorCode::AlreadyExists,
                         QStringLiteral("%1 exists and is not a folder.").arg(QDir::toNativeSeparators(p)));
        if (!fi.exists()) {
            if (!QDir().mkpath(p))
                return Error(ErrorCode::IoError, QStringLiteral("Could not create %1.").arg(QDir::toNativeSeparators(p)));
            ++rep.dirs;
        }
    }
    // Every name first (a name can depend on the ones before it), then the
    // files, several at the same time.
    std::vector<QString> targets(img.files().size());
    for (size_t i = 0; i < targets.size(); ++i) {
        FW_TRY_ASSIGN(const QString fileRel, hostPath(img.files()[i].path, true));
        FW_TRY_ASSIGN(targets[i], childPathInside(root, fileRel));
    }
    std::atomic<qint64> bytes{0};
    FW_TRY(forEachParallel(targets.size(), options.threads.files, token, [&](size_t i, int) -> Status {
        const PfsEntry& e = img.files()[i];
        const QString& target = targets[i];
        const QString shown = QDir::toNativeSeparators(target);
        if (hooks.item)
            hooks.item(rel(e.path));
        const auto write = [&](const QString& path) -> Status {
            QFile f(toLongPath(path));
            if (!f.open(QIODevice::WriteOnly | QIODevice::NewOnly))
                return Error(ErrorCode::IoError, QStringLiteral("Could not create %1.").arg(shown), f.errorString());
            FW_TRY(img.readFile(img.inodes()[e.inode], [&](const char* d, qint64 len) -> Status {
                if (f.write(d, len) != len)
                    return Error(ErrorCode::IoError, QStringLiteral("Could not write %1. The drive may be full.").arg(shown),
                                 f.errorString());
                bytes += len;
                if (hooks.advance)
                    hooks.advance(len);
                return success();
            }, token));
            // The last piece may still sit in Qt's buffer: a full drive shows here.
            if (!f.flush())
                return Error(ErrorCode::IoError, QStringLiteral("Could not write %1. The drive may be full.").arg(shown),
                             f.errorString());
            f.close();
            return success();
        };
        // In a staged folder nothing has its final name yet: a file needs no
        // working name of its own there.
        if (staged)
            return write(target);
        if (QFileInfo(target).isDir())
            return Error(ErrorCode::AlreadyExists, QStringLiteral("%1 is a folder; the image has a file there.").arg(shown));
        PartFile part(target);
        FW_TRY(write(part.partPath()));
        return part.commit(options.overwrite);
    }));
    rep.files = qint64(targets.size());
    rep.bytes = bytes;
    if (staged) {
        // What is at the final name now: files may have been put into the
        // empty folder, or a file of that name created, while this ran.
        const QFileInfo now(out);
        const bool existed = now.isDir();
        const bool notEmpty =
            existed && !QDir(out).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System).isEmpty();
        const bool fileInTheWay = now.exists() && !existed;
        // A virus scanner or the search indexer that still has a file of the
        // folder open refuses a rename for a moment: renameWithoutCopying()
        // tries again.
        QString why;
        if (notEmpty || fileInTheWay || (existed && !QDir().rmdir(out)) || !renameWithoutCopying(root, out, &why)) {
            // The files are extracted: they are not deleted because the folder
            // name could not be taken. They go to a free name next to it, as
            // the other extractions keep theirs, or stay where they are.
            if (existed && !QFileInfo::exists(out))
                QDir().mkdir(out); // the user's empty folder, as it was
            cleanup.active = false;
            QString kept = uniquePath(out + QStringLiteral(".new"));
            if (!renameWithoutCopying(root, kept))
                kept = root;
            const QString shownOut = QDir::toNativeSeparators(out), shownKept = QDir::toNativeSeparators(kept);
            if (notEmpty)
                return Error(ErrorCode::AlreadyExists,
                             QStringLiteral("The files were extracted, but the folder %1 is no longer empty. They were saved in %2.")
                                 .arg(shownOut, shownKept));
            if (fileInTheWay)
                return Error(ErrorCode::AlreadyExists,
                             QStringLiteral("The files were extracted, but %1 exists and is not a folder. They were saved in %2.")
                                 .arg(shownOut, shownKept));
            // Not an IoError: a retry would only extract another full copy.
            return Error(ErrorCode::PermissionDenied,
                         QStringLiteral("The files were extracted, but the folder %1 could not be used because it is open in "
                                        "another program. They were saved in %2.")
                             .arg(shownOut, shownKept),
                         why);
        }
        cleanup.active = false;
    }
    return rep;
}

} // namespace fw::pfs
