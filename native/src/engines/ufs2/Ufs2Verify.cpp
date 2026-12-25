#include "engines/ufs2/Ufs2Verify.h"

#include "core/ArchiveStream.h"
#include "core/FileUtil.h"
#include "core/ParallelWork.h"
#include "core/PathSafety.h"
#include "core/WorkLoad.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSet>

#include <atomic>
#include <cstring>
#include <future>
#include <map>

namespace fw::ufs2 {

namespace {

constexpr qint64 kAsyncThreshold = 1024 * 1024; // overlap reads only for large chunks

QString joinPath(const QString& dir, const QString& name) { return dir.isEmpty() ? name : dir + u'/' + name; }

// Reads `n` bytes from two streams, the second one on another thread when
// the chunk is large, so both files are read at the same time.
struct PairRead {
    Result<qint64> a = qint64(0);
    Result<qint64> b = qint64(0);
};

PairRead readBoth(ContentStream& sa, char* a, ContentStream& sb, char* b, qint64 n)
{
    PairRead r;
    if (n >= kAsyncThreshold) {
        auto fut = std::async(std::launch::async, [&sb, b, n, load = currentWorkLoad()] {
            WorkLoadScope scope(load);
            return sb.read(b, n);
        });
        r.a = sa.read(a, n);
        r.b = fut.get();
    } else {
        r.a = sa.read(a, n);
        r.b = sb.read(b, n);
    }
    return r;
}

// Compares two streams of `size` bytes; returns an empty string when equal.
Result<QString> compareStreams(ContentStream& expected, ContentStream& actual, qint64 size, QByteArray& ba, QByteArray& bb,
                               const CancellationToken& token, ProgressReporter* progress, qint64* compared)
{
    qint64 done = 0;
    while (done < size) {
        if (!token.checkpoint())
            return Error::cancelled();
        const qint64 n = std::min<qint64>(ba.size(), size - done);
        PairRead r = readBoth(expected, ba.data(), actual, bb.data(), n);
        if (!r.a.ok())
            return QStringLiteral("the source could not be read (%1)").arg(r.a.error().message);
        if (!r.b.ok())
            return QStringLiteral("could not be read back (%1)").arg(r.b.error().message);
        if (r.a.value() != n || r.b.value() != n)
            return QStringLiteral("is shorter than expected");
        if (std::memcmp(ba.constData(), bb.constData(), size_t(n)) != 0) {
            qint64 at = 0;
            while (at < n && ba[qsizetype(at)] == bb[qsizetype(at)])
                ++at;
            return QStringLiteral("content differs at byte %1").arg(done + at);
        }
        done += n;
        if (compared)
            *compared += n;
        if (progress)
            progress->advance(n);
    }
    return QString();
}

QString formatList(const QStringList& items, int max = 3)
{
    QStringList head = items.mid(0, max);
    QString s = head.join(QStringLiteral(", "));
    if (items.size() > max)
        s += QStringLiteral(" and %1 more").arg(items.size() - max);
    return s;
}

// The two chunk buffers a worker keeps for all its files, made at its first one.
struct ChunkBuffers {
    QByteArray a, b;
    void make(qint64 bytes)
    {
        if (a.size() != bytes) {
            a.resize(qsizetype(bytes));
            b.resize(qsizetype(bytes));
        }
    }
};

// Compares one file of an image with the content its tree entry stands for (a
// file on disk, another image's file, or the digest of what was decoded from
// an archive). Returns what is wrong, empty when nothing is.
Result<QString> compareWithSource(const Ufs2Reader& image, const SourceTree& expected, int node, quint32 imageIno,
                                  ChunkBuffers& buf, const CancellationToken& token, ProgressReporter* progress,
                                  qint64* compared)
{
    const TreeNode& e = expected.nodes[size_t(node)];
    const auto unreadable = [](const Error& why) { return QStringLiteral("could not be read back: %1").arg(why.message); };
    if (e.hasDigest) {
        // Built from an archive: no file to read, the digest of what was written.
        auto si = image.openFile(imageIno);
        if (!si.ok())
            return unreadable(si.error());
        archive::ContentDigest d;
        for (qint64 done = 0; done < e.size;) {
            if (!token.checkpoint())
                return Error::cancelled();
            auto got = si.value()->read(buf.a.data(), std::min<qint64>(buf.a.size(), e.size - done));
            if (!got.ok())
                return QStringLiteral("could not be read back (%1)").arg(got.error().message);
            if (got.value() <= 0)
                return QStringLiteral("is shorter than expected");
            d.add(buf.a.constData(), got.value());
            done += got.value();
            *compared += got.value();
            if (progress)
                progress->advance(got.value());
        }
        return d.value() == e.digest ? QString() : QStringLiteral("content differs from what was decoded from the archive");
    }
    auto se = openContent(expected, node);
    if (!se.ok())
        return QStringLiteral("the source could not be read");
    auto si = image.openFile(imageIno);
    if (!si.ok())
        return unreadable(si.error());
    return compareStreams(*se.value(), *si.value(), e.size, buf.a, buf.b, token, progress, compared);
}

} // namespace

CompareDepth compareDepthFromSetting(const QString& mode)
{
    return mode == QLatin1String("structure") ? CompareDepth::Structure : CompareDepth::Full;
}

QString CompareReport::summary(CompareDepth depth) const
{
    if (ok()) {
        if (depth == CompareDepth::Full)
            return QStringLiteral("%1 compared byte for byte, all identical (%2).")
                .arg(counted(filesCompared, "file", "files"), formatBytes(bytesCompared));
        return QStringLiteral("%1 and %2 match by name, type and size.")
            .arg(counted(filesCompared, "file", "files"), counted(dirsCompared, "folder", "folders"));
    }
    QStringList parts;
    if (!missing.isEmpty())
        parts << QStringLiteral("%1 missing (%2)").arg(missing.size()).arg(formatList(missing));
    if (!extra.isEmpty())
        parts << QStringLiteral("%1 unexpected (%2)").arg(extra.size()).arg(formatList(extra));
    if (!changed.isEmpty())
        parts << QStringLiteral("%1 different (%2)").arg(changed.size()).arg(formatList(changed));
    QString s = parts.join(QStringLiteral("; ")) + u'.';
    if (cancelled)
        s += QStringLiteral(" Verification was cancelled after that, so there may be more.");
    return s;
}

namespace {
// A cancel ends a comparison; a difference it found before still fails it.
Result<CompareReport> cancelledWith(CompareReport& rep)
{
    if (rep.ok())
        return Error::cancelled();
    rep.cancelled = true;
    return std::move(rep);
}
} // namespace

Result<CompareReport> compareImage(const Ufs2Reader& image, const SourceTree& expected, CompareDepth depth,
                                   const CancellationToken& token, ProgressReporter* progress, qint64 bufferBytes,
                                   const QString& fsPath, int threads)
{
    CompareReport rep;
    QStringList skipped;
    FW_TRY_ASSIGN(SourceTree img, image.loadTree(token, &skipped, fsPath));
    for (const QString& s : skipped)
        rep.extra << s + QStringLiteral(" (link or special file)");
    struct Item {
        int exp, img;
        QString rel;
    };
    // First the two trees, then the content of the files that are in both.
    std::vector<Item> contents;
    std::vector<Item> stack{{0, 0, QString()}};
    qint64 n = 0;
    while (!stack.empty()) {
        const Item it = stack.back();
        stack.pop_back();
        std::map<QByteArray, int> byName;
        for (int c : img.liveChildren(it.img))
            if (!byName.emplace(img.nodes[size_t(c)].rawName, c).second)
                rep.extra << joinPath(it.rel, img.nodes[size_t(c)].name) + QStringLiteral(" (listed twice)");
        for (int ec : expected.liveChildren(it.exp)) {
            if ((++n & 0xFF) == 0 && !token.checkpoint())
                return cancelledWith(rep);
            const TreeNode& e = expected.nodes[size_t(ec)];
            const QString rel = joinPath(it.rel, e.name);
            auto found = byName.find(e.rawName);
            if (found == byName.end()) {
                rep.missing << rel;
                continue;
            }
            const int ic = found->second;
            byName.erase(found);
            const TreeNode& i = img.nodes[size_t(ic)];
            if (e.isDir() != i.isDir()) {
                rep.changed << rel + QStringLiteral(" (file/folder mismatch)");
                continue;
            }
            if (e.isDir()) {
                ++rep.dirsCompared;
                stack.push_back({ec, ic, rel});
                continue;
            }
            ++rep.filesCompared;
            // A compare of names and sizes is counted in files: one unit each.
            if (e.size != i.size) {
                rep.changed << QStringLiteral("%1 (%2 bytes, expected %3)").arg(rel).arg(i.size).arg(e.size);
                if (progress)
                    progress->advance(depth == CompareDepth::Full ? e.size : 1);
                continue;
            }
            if (depth == CompareDepth::Structure) {
                if (progress) {
                    progress->advance(1);
                    progress->advanceFiles(1);
                }
                continue;
            }
            contents.push_back({ec, int(i.imageIno), rel});
        }
        for (const auto& [raw, ic] : byName)
            rep.extra << joinPath(it.rel, img.nodes[size_t(ic)].name);
    }

    std::vector<QString> wrong(contents.size());
    std::vector<ChunkBuffers> buffers(size_t(std::max(1, threads)));
    std::atomic<qint64> bytes{0};
    Status st = forEachParallel(contents.size(), threads, token, [&](size_t k, int worker) -> Status {
        const Item& it = contents[k];
        ChunkBuffers& buf = buffers[size_t(worker)];
        buf.make(bufferBytes);
        qint64 compared = 0;
        auto diff = compareWithSource(image, expected, it.exp, quint32(it.img), buf, token, progress, &compared);
        bytes += compared;
        FW_TRY(diff);
        if (!diff->isEmpty())
            wrong[k] = QStringLiteral("%1 (%2)").arg(it.rel, *diff);
        if (progress)
            progress->advanceFiles(1);
        return success();
    });
    rep.bytesCompared = bytes;
    for (const QString& w : wrong)
        if (!w.isEmpty())
            rep.changed << w;
    if (!st.ok())
        return st.error().isCancelled() ? cancelledWith(rep) : Result<CompareReport>(st.takeError());
    return rep;
}

Result<qint64> readEveryFile(const Ufs2Reader& image, const SourceTree& tree, const CancellationToken& token,
                             ProgressReporter* progress, qint64 bufferBytes, int threads)
{
    std::vector<int> files;
    for (size_t idx = 0; idx < tree.nodes.size(); ++idx)
        if (!tree.nodes[idx].isDir() && !tree.nodes[idx].removed)
            files.push_back(int(idx));
    std::vector<QByteArray> buffers(size_t(std::max(1, threads)));
    std::atomic<qint64> total{0};
    Status st = forEachParallel(files.size(), threads, token, [&](size_t k, int worker) -> Status {
        const TreeNode& n = tree.nodes[size_t(files[k])];
        QByteArray& buf = buffers[size_t(worker)];
        if (buf.isEmpty())
            buf.resize(qsizetype(bufferBytes));
        FW_TRY_ASSIGN(auto s, image.openFile(n.imageIno));
        qint64 done = 0;
        while (done < n.size) {
            if (!token.checkpoint())
                return Error::cancelled();
            FW_TRY_ASSIGN(qint64 got, s->read(buf.data(), std::min<qint64>(buf.size(), n.size - done)));
            if (got <= 0)
                return image.corrupt(QStringLiteral("%1 is shorter than its size.").arg(tree.relativePath(files[k])));
            done += got;
            if (progress)
                progress->advance(got);
        }
        total += done;
        if (progress)
            progress->advanceFiles(1);
        return success();
    });
    FW_TRY(st);
    return total.load();
}

// ---- extraction ------------------------------------------------------------------------

namespace {

#ifdef Q_OS_WIN
constexpr bool kWindowsNames = true;
#else
constexpr bool kWindowsNames = false;
#endif

// NTFS compares names by upper-casing them (σ and ς are the same name there);
// macOS ignores letter case and Unicode normalisation (hostNameKey). Two names
// under one key get " (2)": never one file written over the other.
QString nameKey(const QString& n) { return kWindowsNames ? n.toUpper() : hostNameKey(n); }

Status writeOne(const SourceTree& tree, int node, const QString& path, QByteArray& ba, QByteArray& bb,
                const CancellationToken& token, ProgressReporter* progress)
{
    const TreeNode& n = tree.nodes[size_t(node)];
    FW_TRY_ASSIGN(auto in, openContent(tree, node));
    QFile out(toLongPath(path));
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return Error(ErrorCode::IoError, QStringLiteral("Could not create %1.").arg(QDir::toNativeSeparators(path)), out.errorString());
    qint64 done = 0;
    // Read the next chunk while the current one is written.
    QByteArray* cur = &ba;
    QByteArray* next = &bb;
    qint64 curLen = 0;
    if (n.size > 0) {
        FW_TRY_ASSIGN(curLen, in->read(cur->data(), std::min<qint64>(cur->size(), n.size)));
    }
    while (done < n.size) {
        if (!token.checkpoint())
            return Error::cancelled();
        if (curLen <= 0)
            return tree.image ? tree.image->corrupt(QStringLiteral("%1 is shorter than its size.").arg(tree.relativePath(node)))
                              : Error(ErrorCode::IoError, QStringLiteral("Could not read %1.").arg(tree.relativePath(node)));
        const qint64 remainingAfter = n.size - done - curLen;
        std::future<Result<qint64>> fut;
        const qint64 nextWant = std::min<qint64>(next->size(), remainingAfter);
        if (nextWant >= kAsyncThreshold)
            fut = std::async(std::launch::async, [&in, next, nextWant, load = currentWorkLoad()] {
                WorkLoadScope scope(load);
                return in->read(next->data(), nextWant);
            });
        qint64 w = 0;
        while (w < curLen) {
            const qint64 k = out.write(cur->constData() + w, curLen - w);
            if (k <= 0) {
                if (fut.valid())
                    fut.wait();
                return Error(ErrorCode::IoError,
                             QStringLiteral("Could not write %1. The drive may be full.").arg(QDir::toNativeSeparators(path)),
                             out.errorString());
            }
            w += k;
        }
        done += curLen;
        if (progress)
            progress->advance(curLen);
        if (remainingAfter <= 0)
            break;
        Result<qint64> r = fut.valid() ? fut.get() : in->read(next->data(), nextWant);
        if (!r.ok())
            return r.takeError();
        curLen = r.value();
        std::swap(cur, next);
    }
    // The time goes on through the handle that wrote the file. Opening it
    // again by name for that cost more than writing a small file did: a virus
    // scanner looks at every new file the moment it is opened.
    return finishWrittenFile(out, QDir::toNativeSeparators(path),
                             n.mtime > 0 ? QDateTime::fromSecsSinceEpoch(n.mtime) : QDateTime());
}

} // namespace

Result<ExtractReport> extractTree(const SourceTree& tree, const QString& dest, const CancellationToken& token,
                                  ProgressReporter* progress, qint64 bufferBytes, int threads)
{
    // First the folders and every file's name, then the files.
    ExtractReport rep;
    std::vector<std::pair<int, QString>> stack{{0, dest}};
    while (!stack.empty()) {
        const auto [dirNode, dirPath] = stack.back();
        stack.pop_back();
        QSet<QString> used;
        for (int c : tree.liveChildren(dirNode)) {
            if (!token.checkpoint())
                return Error::cancelled();
            const TreeNode& n = tree.nodes[size_t(c)];
            QString local = hostFileName(n.name, kWindowsNames);
            if (used.contains(nameKey(local))) {
                const QString stem = local;
                for (int k = 2; used.contains(nameKey(local)); ++k)
                    local = QStringLiteral("%1 (%2)").arg(stem).arg(k);
            }
            used.insert(nameKey(local));
            if (local != n.name)
                rep.renamed << QStringLiteral("%1 → %2").arg(tree.relativePath(c), local);
            // The reader already refuses '/' and '.'/'..' names; this keeps every
            // extractor on the same guard should that ever change.
            FW_TRY_ASSIGN(const QString path, childPathInside(dirPath, local));
            if (n.isDir()) {
                if (!QDir().mkpath(path))
                    return Error(ErrorCode::IoError, QStringLiteral("Could not create the folder %1.").arg(QDir::toNativeSeparators(path)));
                ++rep.dirs;
                stack.emplace_back(c, path);
            } else {
                ++rep.files;
                rep.bytes += n.size;
                rep.written.emplace_back(c, path);
            }
        }
    }
    std::vector<ChunkBuffers> buffers(size_t(std::max(1, threads)));
    FW_TRY(forEachParallel(rep.written.size(), threads, token, [&](size_t k, int worker) -> Status {
        const auto& [node, path] = rep.written[k];
        ChunkBuffers& buf = buffers[size_t(worker)];
        buf.make(bufferBytes);
        if (progress)
            progress->setCurrentItem(tree.relativePath(node));
        FW_TRY(writeOne(tree, node, path, buf.a, buf.b, token, progress));
        if (progress)
            progress->advanceFiles(1);
        return success();
    }));
    return rep;
}

namespace {

class FileStream final : public ContentStream {
public:
    explicit FileStream(const QString& p) : m_f(toLongPath(p)) {}
    bool open() { return m_f.open(QIODevice::ReadOnly); }
    Result<qint64> read(char* dst, qint64 max) override
    {
        qint64 total = 0;
        while (total < max) {
            const qint64 k = m_f.read(dst + total, max - total);
            if (k < 0)
                return Error(ErrorCode::IoError, QStringLiteral("Could not read %1.").arg(m_f.fileName()), m_f.errorString());
            if (k == 0)
                break;
            total += k;
        }
        return total;
    }

private:
    QFile m_f;
};

} // namespace

Result<CompareReport> verifyExtracted(const SourceTree& tree, const ExtractReport& report, CompareDepth depth,
                                      const CancellationToken& token, ProgressReporter* progress, qint64 bufferBytes,
                                      int threads)
{
    CompareReport rep;
    rep.dirsCompared = report.dirs;
    std::vector<QString> wrong(report.written.size());
    std::vector<char> gone(report.written.size(), 0); // not vector<bool>: several threads write it
    std::vector<ChunkBuffers> buffers(size_t(std::max(1, threads)));
    std::atomic<qint64> files{0}, bytes{0};
    Status st = forEachParallel(report.written.size(), threads, token, [&](size_t k, int worker) -> Status {
        const auto& [node, path] = report.written[k];
        const TreeNode& n = tree.nodes[size_t(node)];
        const QString rel = tree.relativePath(node);
        const QFileInfo fi(toLongPath(path));
        ++files;
        if (!fi.exists()) {
            wrong[k] = rel;
            gone[k] = 1;
            return success();
        }
        // A compare of names and sizes is counted in files: one unit each.
        if (fi.size() != n.size) {
            wrong[k] = QStringLiteral("%1 (%2 bytes, expected %3)").arg(rel).arg(fi.size()).arg(n.size);
            if (progress && depth == CompareDepth::Structure)
                progress->advance(1);
            return success();
        }
        if (depth == CompareDepth::Structure) {
            if (progress) {
                progress->advance(1);
                progress->advanceFiles(1);
            }
            return success();
        }
        FW_TRY_ASSIGN(auto img, openContent(tree, node));
        FileStream disk(path);
        if (!disk.open()) {
            wrong[k] = QStringLiteral("%1 (could not be read back)").arg(rel);
            return success();
        }
        ChunkBuffers& buf = buffers[size_t(worker)];
        buf.make(bufferBytes);
        qint64 compared = 0;
        auto diff = compareStreams(*img, disk, n.size, buf.a, buf.b, token, progress, &compared);
        bytes += compared;
        FW_TRY(diff);
        if (!diff->isEmpty())
            wrong[k] = QStringLiteral("%1 (%2)").arg(rel, *diff);
        if (progress)
            progress->advanceFiles(1);
        return success();
    });
    rep.filesCompared = files;
    rep.bytesCompared = bytes;
    for (size_t k = 0; k < wrong.size(); ++k)
        if (!wrong[k].isEmpty())
            (gone[k] ? rep.missing : rep.changed) << wrong[k];
    if (!st.ok())
        return st.error().isCancelled() ? cancelledWith(rep) : Result<CompareReport>(st.takeError());
    return rep;
}

} // namespace fw::ufs2
