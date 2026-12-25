#include "core/ArchiveStream.h"

#include "core/ArchiveReader.h"
#include "core/FileUtil.h"
#include "core/Zip.h"
#include "core/ZipAhead.h"
#include "core/WorkLoad.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>

#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <system_error>
#include <thread>

namespace fw::archive {

void ContentDigest::add(const char* data, qint64 size)
{
    // zlib takes 32-bit lengths.
    while (size > 0) {
        const uInt n = uInt(std::min<qint64>(size, 1 << 30));
        m_crc = quint32(::crc32(m_crc, reinterpret_cast<const Bytef*>(data), n));
        m_adler = quint32(::adler32(m_adler, reinterpret_cast<const Bytef*>(data), n));
        data += n;
        size -= n;
    }
}

QString streamingLogLine(const QString& archive)
{
    return QStringLiteral("Building straight from %1 (one pass through the archive; nothing is unpacked to disk)")
        .arg(QDir::toNativeSeparators(archive));
}

QString convertingLogLine(const QString& image)
{
    return QStringLiteral("Building straight from the files in %1 (they go into the new image as they are read; no copy of them is "
                          "written to disk)")
        .arg(QDir::toNativeSeparators(image));
}

QString packingLogLine(const QString& archive, bool zip)
{
    return zip ? QStringLiteral("Building straight from %1 (one pass through the archive, read in the packs' order; nothing "
                                "is unpacked to disk: the files go straight into the zstd packs and the loose files)")
                     .arg(QDir::toNativeSeparators(archive))
               : QStringLiteral("Building straight from %1 (one pass through the archive; the game is not unpacked: the "
                                "zstd packs' compressed chunks wait in the job's temporary folder until the packs are "
                                "written in their own order)")
                     .arg(QDir::toNativeSeparators(archive));
}

QString unpackFirstLogLine(const QString& archive, const QString& why)
{
    return QStringLiteral("Unpacking %1 into the job's temporary folder first: %2")
        .arg(QDir::toNativeSeparators(archive), why);
}

namespace {

constexpr qint64 kHoleMin = 1024 * 1024; // as the image writers: shorter zero runs are written

bool allZero(const char* p, qint64 n)
{
    qint64 i = 0;
    for (; i + 8 <= n; i += 8) {
        quint64 v;
        std::memcpy(&v, p + i, 8);
        if (v)
            return false;
    }
    for (; i < n; ++i)
        if (p[i])
            return false;
    return true;
}

// Gathers consecutive bytes and writes them at their offset in one call.
class ImageWriter {
public:
    ImageWriter(QFile& f, qint64 bufferBytes) : m_f(f) { m_buf.resize(size_t(std::max<qint64>(64 * 1024, bufferBytes))); }

    Status put(qint64 at, const char* p, qint64 n)
    {
        const qint64 cap = qint64(m_buf.size());
        while (n > 0) {
            if (m_len > 0 && at != m_start + m_len)
                FW_TRY(flush());
            if (m_len == 0)
                m_start = at;
            const qint64 take = std::min(n, cap - m_len);
            std::memcpy(m_buf.data() + m_len, p, size_t(take));
            m_len += take;
            at += take;
            p += take;
            n -= take;
            if (m_len == cap)
                FW_TRY(flush());
        }
        return success();
    }

    Status flush()
    {
        if (m_len == 0)
            return success();
        const qint64 n = m_len;
        m_len = 0;
        if (n >= kHoleMin && allZero(m_buf.data(), n))
            return success(); // a new image reads zeros there already
        if (!m_f.seek(m_start))
            return failed();
        for (qint64 done = 0; done < n;) {
            const qint64 w = m_f.write(m_buf.data() + done, n - done);
            if (w <= 0)
                return failed();
            done += w;
        }
        return success();
    }

private:
    Error failed() const
    {
        return fileError(QStringLiteral("Could not write the image."), m_f);
    }

    QFile& m_f;
    std::vector<char> m_buf;
    qint64 m_start = 0;
    qint64 m_len = 0;
};

// One file on its way into the image.
struct Current {
    int item = -1;
    const GameItem* listed = nullptr;
    const Placement* place = nullptr;
    qint64 produced = 0;
    size_t extent = 0;
};

Status checkPlacements(const GameListing& game, const std::vector<Placement>& placements)
{
    const auto bad = [](const QString& why) {
        return Error(ErrorCode::Internal, QStringLiteral("The image layout is inconsistent."), why);
    };
    if (placements.size() != game.items.size())
        return bad(QStringLiteral("%1 placements for %2 items").arg(placements.size()).arg(game.items.size()));
    for (size_t i = 0; i < placements.size(); ++i) {
        const Placement& p = placements[i];
        if (!p.write)
            continue;
        const GameItem& it = game.items[i];
        if (it.isDir)
            return bad(QStringLiteral("folder %1 placed as a file").arg(it.path));
        qint64 at = 0;
        for (const Extent& e : p.extents) {
            if (e.fileOffset != at || e.length <= 0 || e.imageOffset < 0)
                return bad(QStringLiteral("%1: extent at %2").arg(it.path).arg(e.fileOffset));
            at += e.length;
        }
        if (at != it.size)
            return bad(QStringLiteral("%1: %2 of %3 bytes placed").arg(it.path).arg(at).arg(it.size));
    }
    return success();
}

} // namespace

Status visitGameFiles(const GameListing& game, const std::vector<int>& wanted, const GameFileVisitor& visitor,
                      const CancellationToken& token, int threads)
{
    const QString archiveName = QFileInfo(game.archive).fileName();
    std::vector<char> want(game.items.size(), 0);
    for (const int i : wanted) {
        if (i < 0 || size_t(i) >= game.items.size() || game.items[size_t(i)].isDir || want[size_t(i)])
            return Error(ErrorCode::Internal, QStringLiteral("The list of files to read is inconsistent."));
        want[size_t(i)] = 1;
    }
    std::vector<bool> done(game.items.size(), false);
    int item = -1;
    qint64 produced = 0;
    qint64 files = 0;
    const auto begin = [&](int i) -> Status {
        if (done[size_t(i)])
            return Error(ErrorCode::CorruptData, QStringLiteral("%1 lists %2 twice.").arg(archiveName, game.items[size_t(i)].entry));
        item = i;
        produced = 0;
        return visitor.begin(i);
    };
    const auto feed = [&](const char* data, qint64 n) -> Status {
        const GameItem& listed = game.items[size_t(item)];
        if (n > listed.size - produced)
            return Error(ErrorCode::CorruptData, QStringLiteral("%1 is larger than the archive says.").arg(listed.entry));
        produced += n;
        return visitor.data(data, n);
    };
    const auto end = [&](quint64 digest) -> Status {
        const GameItem& listed = game.items[size_t(item)];
        if (produced != listed.size)
            return Error(ErrorCode::CorruptData, QStringLiteral("%1 is damaged in %2.").arg(listed.entry, archiveName),
                         QStringLiteral("%1 of %2 bytes").arg(produced).arg(listed.size));
        done[size_t(item)] = true;
        item = -1;
        if (visitor.digest)
            visitor.digest(digest);
        FW_TRY(visitor.end());
        // At least every 100 files, however small they are.
        if ((++files % 64) == 0 && !token.checkpoint())
            return Error::cancelled();
        return success();
    };

    if (game.feed) {
        // Any order, as from a ZIP.
        std::vector<zip::EntriesAhead::Item> order;
        order.reserve(wanted.size());
        for (const int i : wanted)
            order.push_back({game.items[size_t(i)].entry, quint64(game.items[size_t(i)].size)});
        std::vector<char> buf(size_t(1) << 20);
        zip::EntriesAhead ahead(
            std::move(order), [&](size_t k) { return game.feed->open(game.items[size_t(wanted[k])].source); }, threads,
            bool(visitor.digest));
        for (size_t k = 0; k < wanted.size(); ++k) {
            FW_TRY(begin(wanted[k]));
            for (;;) {
                if (!token.checkpoint())
                    return Error::cancelled();
                FW_TRY_ASSIGN(const qint64 n, ahead.read(k, buf.data(), qint64(buf.size())));
                if (n == 0)
                    break;
                FW_TRY(feed(buf.data(), n));
            }
            FW_TRY(end(ContentDigest::of(ahead.crc32(), ahead.adler32())));
        }
    } else if (game.zip) {
        // Any order: the caller's.
        zip::Reader r;
        FW_TRY(r.open(game.archive));
        std::vector<zip::Entry> order;
        order.reserve(wanted.size());
        for (const int i : wanted) {
            const GameItem& it = game.items[size_t(i)];
            if (it.source < 0 || size_t(it.source) >= r.entries().size() || r.entries()[size_t(it.source)].name != it.entry)
                return Error(ErrorCode::CorruptData, QStringLiteral("%1 changed while the image was being built.").arg(archiveName));
            const zip::Entry& e = r.entries()[size_t(it.source)];
            if (qint64(e.uncompressedSize) != it.size)
                return Error(ErrorCode::CorruptData, QStringLiteral("%1 changed while the image was being built.").arg(archiveName));
            order.push_back(e);
        }
        std::vector<char> buf(size_t(1) << 20);
        zip::EntriesAhead ahead(game.archive, order, threads);
        for (size_t k = 0; k < order.size(); ++k) {
            FW_TRY(begin(wanted[k]));
            // The reader checks the CRC-32 and the size at the end of the entry.
            for (;;) {
                if (!token.checkpoint())
                    return Error::cancelled();
                FW_TRY_ASSIGN(const qint64 n, ahead.read(k, buf.data(), qint64(buf.size())));
                if (n == 0)
                    break;
                FW_TRY(feed(buf.data(), n));
            }
            FW_TRY(end(ContentDigest::of(order[k].crc32, ahead.adler32())));
        }
    } else {
        if (!game.listing)
            return Error(ErrorCode::Internal, QStringLiteral("The archive's list of files is missing."));
        QHash<QString, int> byEntry;
        for (size_t i = 0; i < game.items.size(); ++i)
            if (!game.items[i].isDir)
                byEntry.insert(game.items[i].entry, int(i));
        ContentDigest digest;
        ArchiveVisitor v;
        v.begin = [&](const ArchiveEntry& listed, const QDateTime&) -> Result<bool> {
            const auto it = byEntry.constFind(listed.name);
            if (it == byEntry.cend() || !want[size_t(*it)])
                return false;
            FW_TRY(begin(*it));
            digest = ContentDigest();
            return true;
        };
        v.data = [&](const char* data, qint64 n) -> Status {
            if (visitor.digest)
                digest.add(data, n);
            return feed(data, n);
        };
        v.end = [&]() { return end(digest.value()); };
        FW_TRY(visitArchive(*game.listing, game.rootPrefix, v, token));
    }
    for (const int i : wanted)
        if (!done[size_t(i)])
            return Error(ErrorCode::CorruptData, QStringLiteral("%1 does not match its own list of files (%2 is missing).")
                                                     .arg(archiveName, game.items[size_t(i)].path));
    return success();
}

struct SecondReading::Impl {
    const GameListing& game;
    std::vector<quint64> digests;
    CancellationToken token;
    int threads = 1;
    bool wanted = false;
    std::atomic_bool stop{false};
    std::thread worker;
    Status result;

    Status read(ProgressReporter* progress)
    {
        std::vector<int> items;
        qint64 bytes = 0;
        for (size_t i = 0; i < game.items.size() && i < digests.size(); ++i)
            if (digests[i] != 0 && !game.items[i].isDir) {
                items.push_back(int(i));
                bytes += game.items[i].size;
            }
        if (progress)
            progress->beginStep(QStringLiteral("Reading the source again"), bytes, qint64(items.size()));
        int item = -1;
        GameFileVisitor v;
        v.begin = [&](int i) -> Status {
            item = i;
            if (progress)
                progress->setCurrentItem(game.items[size_t(i)].path);
            return success();
        };
        v.data = [&](const char*, qint64 n) -> Status {
            if (progress)
                progress->advance(n);
            return stop ? Status(Error::cancelled()) : success();
        };
        bool same = true;
        v.digest = [&](quint64 digest) { same = digest == digests[size_t(item)]; };
        v.end = [&]() -> Status {
            if (progress)
                progress->advanceFiles(1);
            if (same)
                return success();
            return Error(ErrorCode::VerificationFailed,
                         QStringLiteral("%1 did not read the same twice from %2, so the new image cannot be trusted and was not "
                                        "kept. The drive, its cable or the computer's memory may be faulty.")
                             .arg(game.items[size_t(item)].path, QFileInfo(game.archive).fileName()));
        };
        return visitGameFiles(game, items, v, token, threads);
    }
};

SecondReading::SecondReading(const GameListing& game, std::vector<quint64> digests, bool wanted, const CancellationToken& token,
                             int threads)
    : d(new Impl{game, std::move(digests), token, threads})
{
    d->wanted = wanted && game.feed;
    if (!d->wanted || threads <= 1)
        return;
    try {
        d->worker = std::thread([impl = d.get(), load = currentWorkLoad()] {
            WorkLoadScope scope(load);
            try { // no exception may leave the thread
                impl->result = impl->read(nullptr);
            } catch (const std::exception& e) {
                impl->result = Error(ErrorCode::Internal, QStringLiteral("Not enough memory to read the source again. Close other programs, then try again."),
                                     QString::fromLocal8Bit(e.what()));
            }
        });
    } catch (const std::system_error&) {
        // readFirst() reads it.
    }
}

SecondReading::~SecondReading()
{
    d->stop = true;
    if (d->worker.joinable())
        d->worker.join();
}

Status SecondReading::readFirst(ProgressReporter* progress)
{
    if (!d->wanted || d->worker.joinable())
        return success();
    d->wanted = false;
    return d->read(progress);
}

Status SecondReading::finish()
{
    if (!d->wanted)
        return success();
    d->wanted = false;
    if (!d->worker.joinable())
        return d->read(nullptr);
    d->worker.join();
    return std::move(d->result);
}

Status SecondReading::giveUp()
{
    d->stop = true;
    if (!d->worker.joinable())
        return success();
    d->wanted = false;
    d->worker.join();
    if (!d->result.ok() && d->result.error().code == ErrorCode::VerificationFailed)
        return std::move(d->result);
    return success();
}

Result<StreamStats> streamGameInto(const GameListing& game, const std::vector<Placement>& placements, const QString& image,
                                   qint64 bufferBytes, const CancellationToken& token, ProgressReporter* progress,
                                   int threads)
{
    FW_TRY(checkPlacements(game, placements));
    QElapsedTimer timer;
    timer.start();
    QFile out(toLongPath(image));
    if (!out.exists() || !out.open(QIODevice::ReadWrite))
        return Error(ErrorCode::IoError, QStringLiteral("Could not open %1.").arg(QDir::toNativeSeparators(image)),
                     out.errorString());
    hintFileForWorkLoad(out);
    ImageWriter writer(out, bufferBytes);
    StreamStats stats;
    stats.digests.assign(game.items.size(), 0);
    Current cur;

    // A ZIP, which can be read in any order, is read in the image's, so the
    // image is written front to back; a 7z or RAR in its own.
    std::vector<int> order;
    for (size_t i = 0; i < placements.size(); ++i)
        if (placements[i].write)
            order.push_back(int(i));
    const auto firstByte = [&](int i) {
        const auto& x = placements[size_t(i)].extents;
        return x.empty() ? qint64(-1) : x.front().imageOffset;
    };
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return firstByte(a) < firstByte(b); });

    GameFileVisitor v;
    v.begin = [&](int item) -> Status {
        cur = Current();
        cur.item = item;
        cur.listed = &game.items[size_t(item)];
        cur.place = &placements[size_t(item)];
        if (progress)
            progress->setCurrentItem(cur.listed->path);
        return success();
    };
    v.data = [&](const char* data, qint64 n) -> Status {
        const qint64 total = n;
        while (n > 0) {
            const Extent& e = cur.place->extents[cur.extent];
            const qint64 inside = cur.produced - e.fileOffset;
            const qint64 take = std::min(n, e.length - inside);
            FW_TRY(writer.put(e.imageOffset + inside, data, take));
            cur.produced += take;
            data += take;
            n -= take;
            if (inside + take == e.length)
                ++cur.extent;
        }
        stats.bytes += total;
        if (progress)
            progress->advance(total);
        return success();
    };
    v.digest = [&](quint64 digest) { stats.digests[size_t(cur.item)] = digest; };
    v.end = [&]() -> Status {
        ++stats.files;
        if (progress)
            progress->advanceFiles(1);
        cur = Current();
        return success();
    };
    FW_TRY(visitGameFiles(game, order, v, token, threads));
    FW_TRY(writer.flush());
    if (!out.flush())
        return fileError(QStringLiteral("Could not write the image."), out);
    out.close();
    if (out.error() != QFileDevice::NoError)
        return fileError(QStringLiteral("Could not write the image."), out);
    stats.elapsedMs = timer.elapsed();
    return stats;
}

} // namespace fw::archive
