// Streaming I/O for the PFS builder. GPL-3.0-or-later (part of the Lazy_MkPFS port).

#include "engines/pfs/PfsIo.h"

#include "core/FileUtil.h"
#include "core/WorkLoad.h"

#include <QFileInfo>

#include <algorithm>
#include <cstring>

namespace fw::pfs {

// ---- FileSeqSource ------------------------------------------------------------------------

FileSeqSource::FileSeqSource(QString path, qint64 expectedSize)
    : m_path(std::move(path)), m_file(toLongPath(m_path)), m_size(expectedSize)
{
}

Status FileSeqSource::open()
{
    if (!m_file.isOpen() && !m_file.open(QIODevice::ReadOnly))
        return Error(ErrorCode::IoError,
                     QStringLiteral("Could not open %1.").arg(QFileInfo(m_path).fileName()), m_file.errorString());
    const qint64 actual = m_file.size();
    if (m_size < 0)
        m_size = actual;
    else if (actual != m_size)
        return Error(ErrorCode::IoError,
                     QStringLiteral("%1 changed while the image was being built. Close any program using the "
                                    "source and try again.")
                         .arg(QFileInfo(m_path).fileName()),
                     QStringLiteral("%1: expected %2 bytes, found %3").arg(m_path).arg(m_size).arg(actual));
    m_pos = 0;
    return success();
}

Result<qint64> FileSeqSource::read(char* dst, qint64 n)
{
    if (!m_file.isOpen())
        FW_TRY(open());
    const qint64 want = std::min(n, m_size - m_pos);
    qint64 got = 0;
    while (got < want) {
        const qint64 r = m_file.read(dst + got, want - got);
        if (r < 0)
            return Error(ErrorCode::IoError, QStringLiteral("Could not read %1.").arg(QFileInfo(m_path).fileName()),
                         m_file.errorString());
        if (r == 0)
            return Error(ErrorCode::IoError,
                         QStringLiteral("%1 became shorter while it was being read. Close programs that change it and try again.")
                             .arg(QFileInfo(m_path).fileName()),
                         m_path);
        got += r;
    }
    m_pos += got;
    return got;
}

Status FileSeqSource::rewind()
{
    if (!m_file.isOpen())
        return open();
    if (!m_file.seek(0))
        return Error(ErrorCode::IoError, QStringLiteral("Could not read %1.").arg(QFileInfo(m_path).fileName()),
                     m_file.errorString());
    m_pos = 0;
    return success();
}

// ---- MemorySeqSource ----------------------------------------------------------------------

Result<qint64> MemorySeqSource::read(char* dst, qint64 n)
{
    const qint64 take = std::min(n, qint64(m_data.size()) - m_pos);
    if (take > 0)
        std::memcpy(dst, m_data.constData() + m_pos, size_t(take));
    m_pos += std::max<qint64>(0, take);
    return std::max<qint64>(0, take);
}

std::unique_ptr<SeqSource> openPlanFile(const SourceFile& f)
{
    if (f.generated)
        return std::make_unique<MemorySeqSource>(f.content, QString::fromLatin1(f.relPath));
    return std::make_unique<FileSeqSource>(f.absPath, f.size);
}

namespace {

// One file of a zipped dump, or of an image that is converted, from its start.
Result<std::unique_ptr<zip::EntryStream>> openArchived(const ArchiveFiles& files, const SourceFile& f)
{
    const archive::GameListing& g = files.game;
    const QString name = QFileInfo(g.archive).fileName();
    if (!g.zip && !g.feed)
        return Error(ErrorCode::Internal, QStringLiteral("%1 cannot be read file by file.").arg(name));
    if (f.archiveItem < 0 || size_t(f.archiveItem) >= g.items.size())
        return Error(ErrorCode::Internal, QStringLiteral("The plan of %1 is inconsistent.").arg(name));
    const archive::GameItem& it = g.items[size_t(f.archiveItem)];
    if (g.feed)
        return g.feed->open(it.source);
    if (it.source < 0 || size_t(it.source) >= files.zipEntries.size() || files.zipEntries[size_t(it.source)].name != it.entry
        || qint64(files.zipEntries[size_t(it.source)].uncompressedSize) != f.size)
        return Error(ErrorCode::CorruptData, QStringLiteral("%1 changed while the image was being built.").arg(name));
    return zip::openEntryStream(g.archive, files.zipEntries[size_t(it.source)]);
}

// One file of a zipped dump (or of an image that is converted), read out of it
// as it is needed, or from `ahead`, where it is entry `index`.
class ArchivedSeqSource final : public SeqSource {
public:
    ArchivedSeqSource(std::shared_ptr<const ArchiveFiles> files, const SourceFile& f, zip::EntriesAhead* ahead = nullptr,
                      size_t index = 0)
        : m_files(std::move(files)), m_file(f), m_ahead(ahead), m_index(index)
    {
    }
    qint64 size() const override { return m_file.size; }
    QString describe() const override { return QString::fromLatin1(m_file.relPath); }
    Status rewind() override
    {
        m_reader.reset();
        m_ahead = nullptr; // it only goes forward
        m_pos = 0;
        return success();
    }
    Result<qint64> read(char* dst, qint64 n) override
    {
        if (!m_reader && !m_ahead) {
            FW_TRY_ASSIGN(m_reader, openArchived(*m_files, m_file));
        }
        const qint64 want = std::min(n, m_file.size - m_pos);
        qint64 got = 0;
        while (got < want) {
            FW_TRY_ASSIGN(const qint64 r, readEntry(dst + got, want - got));
            if (r == 0)
                return Error(ErrorCode::CorruptData, QStringLiteral("%1 is shorter in the archive than its list says.").arg(describe()));
            got += r;
        }
        m_pos += got;
        if (m_pos == m_file.size && got > 0) {
            // Read to the end: the reader has checked the CRC-32; a byte more is an error too.
            char extra;
            FW_TRY_ASSIGN(const qint64 more, readEntry(&extra, 1));
            if (more != 0)
                return Error(ErrorCode::CorruptData, QStringLiteral("%1 is larger than the archive says.").arg(describe()));
        }
        return got;
    }

private:
    Result<qint64> readEntry(char* dst, qint64 max) { return m_ahead ? m_ahead->read(m_index, dst, max) : m_reader->read(dst, max); }

    std::shared_ptr<const ArchiveFiles> m_files;
    const SourceFile& m_file;
    zip::EntriesAhead* m_ahead;
    size_t m_index;
    std::unique_ptr<zip::EntryStream> m_reader;
    qint64 m_pos = 0;
};

} // namespace

std::unique_ptr<SeqSource> openPlanFile(const SourceFile& f, const SourcePlan& plan)
{
    if (f.archiveItem >= 0 && !f.generated)
        return std::make_unique<ArchivedSeqSource>(plan.archive, f);
    return openPlanFile(f);
}

// ---- FolderImageSource ----------------------------------------------------------------

std::vector<FileReadAhead::Item> readAheadList(const SourcePlan& plan)
{
    std::vector<FileReadAhead::Item> items;
    items.reserve(plan.files.size());
    for (const SourceFile& f : plan.files)
        items.push_back({f.generated ? QString() : f.absPath, f.size});
    return items;
}

FolderImageSource::FolderImageSource(const FolderLayout& L, const SourcePlan& plan, int readAhead)
    : m_plan(plan)
    , m_threads(readAhead)
    , m_ahead(readAhead > 1 ? std::make_unique<FileReadAhead>(readAheadList(plan), readAhead) : nullptr)
{
    const qint64 bs = L.options.blockSize;
    auto add = [&](qint64 block, qint64 blocks, QByteArray mem, int file) {
        Segment s;
        s.offset = block * bs;
        s.length = blocks * bs;
        s.mem = std::move(mem);
        s.file = file;
        m_segments.push_back(std::move(s));
    };
    add(0, 1, layoutHeader(L), -1);
    add(1, L.inodeBlockCount, inodeTableBytes(L.inodes, int(bs), L.inodeBlockCount), -1);
    const Inode& sr = L.inodes[size_t(L.superInode)];
    add(sr.db[0], sr.blocks, L.superBlob, -1);
    const Inode& fpt = L.inodes[size_t(L.fptInode)];
    add(fpt.db[0], fpt.blocks, L.fptBlob, -1);
    if (L.collisionInode >= 0) {
        const Inode& col = L.inodes[size_t(L.collisionInode)];
        add(col.db[0], col.blocks, L.collisionBlob, -1);
    } else {
        add(fpt.db[0] + fpt.blocks, 1, QByteArray(), -1); // reserved empty block
    }
    for (const FolderLayout::Dir& d : L.dirs) {
        const Inode& ino = L.inodes[size_t(d.inode)];
        add(ino.db[0], ino.blocks, d.blob, -1);
    }
    for (size_t i = 0; i < plan.files.size(); ++i) {
        const Inode& ino = L.inodes[size_t(L.fileInode[i])];
        add(ino.db[0], ino.blocks, QByteArray(), int(i));
    }
    m_size = L.ndblock * bs;
}

Status FolderImageSource::rewind()
{
    m_pos = 0;
    m_seg = 0;
    m_open.reset();
    m_openRead = 0;
    m_zipAhead.reset();
    return success();
}

// Opens a file of the plan for one reading from its start to its end.
Result<std::unique_ptr<SeqSource>> FolderImageSource::openFile(size_t file)
{
    const SourceFile& f = m_plan.files[file];
    if (f.archiveItem < 0 || f.generated || !m_plan.archive)
        return openPlanFile(f, m_plan);
    if (!m_zipAhead) {
        // This file and every later one, in the image's order.
        std::vector<zip::EntriesAhead::Item> order;
        std::vector<size_t> files;
        m_zipIndex.assign(m_plan.files.size(), 0);
        for (size_t s = m_seg; s < m_segments.size(); ++s) {
            const int i = m_segments[s].file;
            if (i < 0 || m_plan.files[size_t(i)].archiveItem < 0 || m_plan.files[size_t(i)].generated || m_plan.files[size_t(i)].size == 0)
                continue;
            const SourceFile& later = m_plan.files[size_t(i)];
            m_zipIndex[size_t(i)] = order.size();
            order.push_back({QString::fromLatin1(later.relPath), quint64(later.size)});
            files.push_back(size_t(i));
        }
        m_zipAhead = std::make_unique<zip::EntriesAhead>(
            std::move(order),
            [this, files = std::move(files)](size_t k) { return openArchived(*m_plan.archive, m_plan.files[files[k]]); }, m_threads,
            false);
    }
    return std::unique_ptr<SeqSource>(std::make_unique<ArchivedSeqSource>(m_plan.archive, f, m_zipAhead.get(), m_zipIndex[file]));
}

Result<qint64> FolderImageSource::read(char* dst, qint64 n)
{
    qint64 done = 0;
    while (done < n && m_pos < m_size && m_seg < m_segments.size()) {
        const Segment& s = m_segments[m_seg];
        if (m_pos < s.offset) { // gap (never expected): zeros
            const qint64 take = std::min(n - done, s.offset - m_pos);
            std::memset(dst + done, 0, size_t(take));
            done += take;
            m_pos += take;
            continue;
        }
        const qint64 within = m_pos - s.offset;
        const qint64 take = std::min(n - done, s.length - within);
        char* out = dst + done;
        if (s.file < 0) {
            const qint64 memAvail = std::max<qint64>(0, qint64(s.mem.size()) - within);
            const qint64 fromMem = std::min(take, memAvail);
            if (fromMem > 0)
                std::memcpy(out, s.mem.constData() + within, size_t(fromMem));
            if (take > fromMem)
                std::memset(out + fromMem, 0, size_t(take - fromMem));
        } else {
            const SourceFile& f = m_plan.files[size_t(s.file)];
            const qint64 dataAvail = std::max<qint64>(0, f.size - within);
            const qint64 fromFile = std::min(take, dataAvail);
            if (fromFile > 0) {
                if (!m_open) {
                    if (m_ahead)
                        m_ahead->reached(size_t(s.file));
                    FW_TRY_ASSIGN(m_open, openFile(size_t(s.file)));
                    m_openRead = 0;
                }
                FW_TRY_ASSIGN(const qint64 got, m_open->read(out, fromFile));
                if (got != fromFile)
                    return Error(ErrorCode::IoError,
                                 QStringLiteral("%1 became shorter while it was being read. Close programs that change it and try again.")
                                     .arg(QString::fromLatin1(f.relPath)));
                m_openRead += got;
                if (onSourceBytes)
                    onSourceBytes(got);
            }
            if (take > fromFile)
                std::memset(out + fromFile, 0, size_t(take - fromFile));
        }
        done += take;
        m_pos += take;
        if (m_pos >= s.offset + s.length) {
            m_open.reset();
            m_openRead = 0;
            ++m_seg;
        }
    }
    return done;
}

// ---- ImageWriter --------------------------------------------------------------------------

ImageWriter::ImageWriter(QString path, qint64 bufferBytes) : m_path(std::move(path)), m_file(toLongPath(m_path))
{
    m_buf.resize(qsizetype(bufferBytes));
}

ImageWriter::~ImageWriter()
{
    if (m_file.isOpen())
        m_file.close();
}

Status ImageWriter::open()
{
    if (!m_file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Unbuffered))
        return Error(ErrorCode::IoError, QStringLiteral("Could not create %1.").arg(QFileInfo(m_path).fileName()),
                     m_file.errorString());
    hintFileForWorkLoad(m_file);
    m_bufStart = 0;
    m_bufLen = 0;
    m_fileEnd = 0;
    return success();
}

Status ImageWriter::flushBuffer()
{
    if (m_bufLen == 0)
        return success();
    if (m_file.pos() != m_bufStart && !m_file.seek(m_bufStart))
        return fileError(QStringLiteral("Could not write the image."), m_file);
    qint64 off = 0;
    while (off < m_bufLen) {
        const qint64 w = m_file.write(m_buf.constData() + off, m_bufLen - off);
        if (w <= 0)
            return fileError(QStringLiteral("Could not write the image. The drive may be full or disconnected."), m_file);
        off += w;
    }
    m_bufStart += m_bufLen;
    m_bufLen = 0;
    return success();
}

Status ImageWriter::writeAt(qint64 offset, const char* data, qint64 len)
{
    if (len <= 0)
        return success();
    // Never leave a gap past the end of the file: its content is undefined on
    // some platforms, and PFS padding must be zero.
    if (offset > m_fileEnd)
        FW_TRY(writeZeros(m_fileEnd, offset - m_fileEnd));
    m_fileEnd = std::max(m_fileEnd, offset + len);
    const qint64 cap = m_buf.size();
    if (m_bufLen > 0 && offset == m_bufStart + m_bufLen && m_bufLen + len <= cap) {
        std::memcpy(m_buf.data() + m_bufLen, data, size_t(len));
        m_bufLen += len;
        return success();
    }
    FW_TRY(flushBuffer());
    if (len >= cap) {
        if (!m_file.seek(offset))
            return fileError(QStringLiteral("Could not write the image."), m_file);
        qint64 off = 0;
        while (off < len) {
            const qint64 w = m_file.write(data + off, len - off);
            if (w <= 0)
                return fileError(QStringLiteral("Could not write the image. The drive may be full or disconnected."), m_file);
            off += w;
        }
        m_bufStart = offset + len;
        return success();
    }
    m_bufStart = offset;
    std::memcpy(m_buf.data(), data, size_t(len));
    m_bufLen = len;
    return success();
}

Status ImageWriter::writeZeros(qint64 offset, qint64 len)
{
    static const QByteArray zeros(1 << 20, '\0');
    while (len > 0) {
        const qint64 take = std::min<qint64>(len, zeros.size());
        FW_TRY(writeAt(offset, zeros.constData(), take));
        offset += take;
        len -= take;
    }
    return success();
}

Status ImageWriter::flush()
{
    FW_TRY(flushBuffer());
    if (!m_file.flush())
        return fileError(QStringLiteral("Could not write the image."), m_file);
    return success();
}

Status ImageWriter::resize(qint64 size)
{
    if (size > m_fileEnd)
        FW_TRY(writeZeros(m_fileEnd, size - m_fileEnd));
    FW_TRY(flushBuffer());
    if (!m_file.resize(size))
        return fileError(QStringLiteral("Could not set the image size. The drive may be full."), m_file, size);
    m_fileEnd = size;
    return success();
}

Status ImageWriter::close()
{
    FW_TRY(flushBuffer());
    // On the drive, not only in the system's cache, before the image is
    // checked or replaces anything (as the exFAT and FFPKG writers do): a power
    // cut after the final rename cannot leave a damaged image under that name.
    FW_TRY(flushToDisk(m_file, QStringLiteral("the image")));
    m_file.close();
    if (m_file.error() != QFileDevice::NoError)
        return fileError(QStringLiteral("Could not write the image."), m_file);
    return success();
}

} // namespace fw::pfs
