#include "engines/integration/ImageFeed.h"

#include "core/PathSafety.h"
#include "core/ZipAhead.h"

#include <QFileInfo>
#include <QSet>

#include <algorithm>
#include <mutex>

namespace fw::integration {

namespace {

// Hands out the readers of one image. A tree is for one thread at a time, so
// every stream that is open has one of its own; closed ones leave theirs here.
class TreeFeed final : public archive::GameFeed {
public:
    TreeFeed(std::unique_ptr<FileTree> tree, CancellationToken token, int threads)
        : m_image(tree->rootPath()), m_items(tree->items()), m_token(std::move(token)), m_threads(threads)
    {
        m_idle.push_back(tree.get());
        m_all.push_back(std::move(tree));
    }

    Result<std::unique_ptr<zip::EntryStream>> open(int source) const override
    {
        if (source < 0 || size_t(source) >= m_items.size() || m_items[size_t(source)].isDir)
            return Error(ErrorCode::Internal, QStringLiteral("The list of files in %1 is inconsistent.").arg(name()));
        FileTree* reader = nullptr;
        const FileTree* first = nullptr;
        {
            std::lock_guard lock(m_mutex);
            if (m_all.empty()) { // after letGo(); other threads wait for it here
                FW_TRY_ASSIGN(std::unique_ptr<FileTree> tree, openFileTree(m_image, m_token, m_threads));
                const auto same = [](const TreeItem& a, const TreeItem& b) { return a.path == b.path && a.size == b.size && a.isDir == b.isDir; };
                if (!std::equal(tree->items().begin(), tree->items().end(), m_items.begin(), m_items.end(), same))
                    return Error(ErrorCode::CorruptData, QStringLiteral("%1 changed while it was read.").arg(name()));
                m_idle.push_back(tree.get());
                m_all.push_back(std::move(tree));
            }
            first = m_all.front().get();
            if (!m_idle.empty()) {
                reader = m_idle.back();
                m_idle.pop_back();
            }
        }
        if (!reader) {
            FW_TRY_ASSIGN(std::unique_ptr<FileTree> more, first->another(m_token));
            if (!more)
                return Error(ErrorCode::Internal, QStringLiteral("%1 cannot be read by several threads.").arg(name()));
            std::lock_guard lock(m_mutex);
            reader = more.get();
            m_all.push_back(std::move(more));
        }
        return std::unique_ptr<zip::EntryStream>(new Stream(*this, reader, source));
    }

    bool letGo() const override
    {
        std::lock_guard lock(m_mutex);
        if (m_idle.size() != m_all.size())
            return false;
        m_idle.clear();
        m_all.clear();
        return true;
    }

private:
    class Stream final : public zip::EntryStream {
    public:
        Stream(const TreeFeed& feed, FileTree* reader, int index) : m_feed(feed), m_reader(reader), m_index(index) {}
        ~Stream() override
        {
            std::lock_guard lock(m_feed.m_mutex);
            m_feed.m_idle.push_back(m_reader);
        }
        Result<qint64> read(char* dst, qint64 max) override
        {
            const TreeItem& it = m_reader->items()[size_t(m_index)];
            const qint64 want = std::min(max, it.size - m_pos);
            if (want <= 0)
                return qint64(0);
            FW_TRY_ASSIGN(const qint64 n, m_reader->read(m_index, m_pos, dst, want));
            if (n <= 0)
                return Error(ErrorCode::CorruptData,
                             QStringLiteral("%1 is damaged: %2 is shorter than its size.").arg(m_feed.name(), it.path));
            m_pos += n;
            return n;
        }

    private:
        const TreeFeed& m_feed;
        FileTree* m_reader;
        const int m_index;
        qint64 m_pos = 0;
    };

    QString name() const { return QFileInfo(m_image).fileName(); }

    const QString m_image;
    const std::vector<TreeItem> m_items;
    const CancellationToken m_token;
    const int m_threads;
    mutable std::mutex m_mutex;
    mutable std::vector<std::unique_ptr<FileTree>> m_all;
    mutable std::vector<FileTree*> m_idle;
};

} // namespace

QString imageFeedProblem(const FileTree& tree)
{
    if (const Status intact = tree.requireIntact(); !intact.ok())
        return intact.error().message;
    QSet<QString> seen;
    seen.reserve(qsizetype(tree.items().size()));
    for (const TreeItem& it : tree.items()) {
        const QString name = it.path.section(u'/', -1);
        if (!isSafeEntryName(name) || hostFileName(name, true) != name)
            return QStringLiteral("the name of %1 cannot be stored on Windows").arg(it.path);
        // Both ways of comparing: a drive's (upper case) and the image builds' (lower case).
        const QString upper = it.path.toUpper(), lower = it.path.toLower();
        if (seen.contains(upper) || (upper != lower && seen.contains(lower)))
            return QStringLiteral("%1 and another name differ only in upper/lower case").arg(it.path);
        seen.insert(upper);
        seen.insert(lower);
        if (it.padBlock > 0)
            return QStringLiteral("its files are compressed one by one");
    }
    return {};
}

Result<archive::GameListing> listImageFiles(const QString& image, const CancellationToken& token, int threads)
{
    FW_TRY_ASSIGN(std::unique_ptr<FileTree> tree, openFileTree(image, token, threads));
    FW_TRY(tree->requireIntact());
    if (const QString why = imageFeedProblem(*tree); !why.isEmpty())
        return Error(ErrorCode::Unsupported,
                     QStringLiteral("The files of %1 cannot go straight into another image: %2.").arg(QFileInfo(image).fileName(), why));
    archive::GameListing out;
    out.archive = image;
    out.items.reserve(tree->items().size());
    for (size_t i = 0; i < tree->items().size(); ++i) { // sorted by path: a folder comes before what it holds
        const TreeItem& it = tree->items()[i];
        archive::GameItem item;
        item.entry = item.path = it.path;
        item.isDir = it.isDir;
        item.size = it.size;
        item.modified = it.modified;
        item.source = int(i);
        if (!it.isDir && it.path.compare(QLatin1String("eboot.bin"), Qt::CaseInsensitive) == 0)
            out.hasEboot = true;
        out.items.push_back(std::move(item));
    }
    out.files = tree->fileCount();
    out.dirs = tree->dirCount();
    out.bytes = tree->totalBytes();
    out.feed = std::make_shared<TreeFeed>(std::move(tree), token, threads);
    return out;
}

void registerImageLister() { archive::setImageLister(listImageFiles); }

} // namespace fw::integration
