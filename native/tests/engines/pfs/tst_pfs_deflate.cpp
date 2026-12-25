// The PFSC block compressor writes what zlib writes, byte for byte, at every
// level: images stay identical to Lazy_MkPFS's (tst_pfs_golden checks those).
//
// FW_DEFLATE_FILES="folder;folder" compares every block of the files there as
// well, FW_DEFLATE_BENCH=1 prints the speed of both.

#include "engines/pfs/BlockDeflate.h"

#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QTest>

#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

using fw::pfs::BlockDeflater;

namespace {

constexpr int kBlock = BlockDeflater::kBlock;

QByteArray zlibBlock(const QByteArray& in, int level)
{
    QByteArray out(qsizetype(compressBound(kBlock)), Qt::Uninitialized);
    uLongf n = uLongf(out.size());
    if (compress2(reinterpret_cast<Bytef*>(out.data()), &n, reinterpret_cast<const Bytef*>(in.constData()), kBlock, level) != Z_OK)
        return {};
    out.truncate(qsizetype(n));
    return out;
}

using Rng = std::mt19937_64;

// Random bytes in which no three in a row come twice: the compressor finds no
// repeat in them, so what is copied into them is all it finds.
QByteArray noiseWithoutRepeats(Rng& rng)
{
    std::vector<bool> seen(size_t(1) << 24);
    QByteArray b(kBlock, '\0');
    quint32 last = 0;
    for (int i = 0; i < kBlock; ++i) {
        quint32 c = quint32(rng() & 0xFF), tries = 0;
        while (i >= 2 && seen[((last << 8) | c) & 0xFFFFFF] && ++tries < 256)
            c = (c + 1) & 0xFF;
        last = ((last << 8) | c) & 0xFFFFFF;
        if (i >= 2)
            seen[last] = true;
        b[i] = char(c);
    }
    return b;
}

// Blocks that reach every corner: runs, short and long repeats at every
// distance, skewed alphabets (code lengths over the limit), incompressible
// parts, matches up to the last byte.
QByteArray makeBlock(int kind, quint64 seed)
{
    Rng rng(seed * 1000003 + quint64(kind));
    QByteArray b(kBlock, '\0');
    const auto below = [&](quint64 n) { return qint64(rng() % n); };
    const auto repeats = [&](int alphabet, int longest, int farthest, int literals) {
        qint64 at = 0;
        while (at < kBlock) {
            for (qint64 n = 1 + below(quint64(literals)); n > 0 && at < kBlock; --n)
                b[at++] = char(below(quint64(alphabet)));
            if (at < 4)
                continue;
            const qint64 dist = 1 + below(quint64(std::min<qint64>(at, farthest)));
            for (qint64 n = 3 + below(quint64(longest)); n > 0 && at < kBlock; --n, ++at)
                b[at] = b[at - dist];
        }
    };
    switch (kind) {
    case 0: // all the same byte
        b.fill(char(seed));
        break;
    case 1: // random
        for (char& c : b)
            c = char(rng());
        break;
    case 2: // few symbols
        for (char& c : b)
            c = char(below(2 + seed % 20));
        break;
    case 3: // very uneven frequencies: long codes
        for (char& c : b)
            c = char(std::min<int>(255, std::countr_zero(rng() | (1ULL << 40)) * (1 + int(seed % 6))));
        break;
    case 4: repeats(256, 300, 65535, 40); break;
    case 5: repeats(4 + int(seed % 60), 12, 6000, 6); break;
    case 6: repeats(256, 4, 40000, 3); break;
    case 7: repeats(3, 600, 200, 2); break;
    case 8: { // words
        QList<QByteArray> words;
        for (int i = 0; i < 300; ++i) {
            QByteArray w;
            for (qint64 n = 2 + below(9); n > 0; --n)
                w += char('a' + below(26));
            words << w + (below(8) ? " " : ".\n");
        }
        QByteArray t;
        while (t.size() < kBlock)
            t += words[std::min(below(300), below(300))];
        b = t.left(kBlock);
        break;
    }
    case 9: // tables of numbers, as in game data
        for (int i = 0; i + 4 <= kBlock; i += 4) {
            const quint32 v = quint32(i * (1 + seed % 7)) + quint32(below(1 + seed % 300));
            std::memcpy(b.data() + i, &v, 4);
        }
        break;
    case 10: // parts of different kinds
        for (int at = 0; at < kBlock;) {
            const int n = int(std::min<qint64>(kBlock - at, 1 + below(20000)));
            const QByteArray other = makeBlock(int(below(10)), rng());
            std::memcpy(b.data() + at, other.constData() + below(quint64(kBlock - n + 1)), size_t(n));
            at += n;
        }
        break;
    case 11: // zeros with a few bytes
        for (int i = int(seed % 200); i > 0; --i)
            b[below(kBlock)] = char(rng());
        break;
    case 12: // a repeat across the whole window, matches near its far end
        for (int i = 0; i < 32600; ++i)
            b[i] = char(rng());
        for (int i = 32600; i < kBlock; ++i)
            b[i] = b[i - (32500 + int(seed % 14))];
        break;
    case 13: // a short last block of a file: the rest is zeros
        b = makeBlock(int(seed % 13), seed + 5);
        std::memset(b.data() + below(kBlock), 0, 0);
        for (qint64 i = below(kBlock); i < kBlock; ++i)
            b[i] = '\0';
        break;
    case 14: // short repeats from as far back as a match may start, and a little farther
        for (int at = 0; at < kBlock;) {
            for (qint64 n = 1 + below(3); n > 0 && at < kBlock; --n)
                b[at++] = char(below(seed % 2 ? 256 : 12));
            const int dist = 32501 + int(below(10));
            for (qint64 n = 3 + below(9); n > 0 && at < kBlock && at >= dist; --n, ++at)
                b[at] = b[at - dist];
        }
        break;
    case 15: { // the symbol that fills zlib's buffer is the block's last, or one next to it
        b = noiseWithoutRepeats(rng);
        const int length = 3 + int(seed % 6); // one repeat: 65536 - length + 1 symbols, and 4 * 16383 = 65532 (length 5)
        const int at = seed % 12 < 6 ? kBlock - length : 100 + int(below(kBlock - 200));
        for (int i = at; i < at + length; ++i)
            b[i] = b[i - 50];
        break;
    }
    case 16: { // repeats exactly at the farthest distances the format's rules allow, and one past them
        b = noiseWithoutRepeats(rng);
        constexpr int distances[] = {4095, 4096, 4097, 32505, 32506, 32507};
        int n = int(seed);
        for (int at = 4200; at + 10 < kBlock; at += 60 + int(below(40)), ++n) {
            const int dist = distances[n % 6], length = 3 + (n / 6) % 3;
            if (dist > at)
                continue;
            for (int i = at; i < at + length; ++i)
                b[i] = b[i - dist];
        }
        break;
    }
    default:
        break;
    }
    return b;
}
constexpr int kKinds = 17;

struct Wrong {
    std::mutex mutex;
    QString first;
    void add(const QString& what)
    {
        std::lock_guard lock(mutex);
        if (first.isEmpty())
            first = what;
    }
};

void compareAll(const std::function<QByteArray(int)>& block, const std::function<QString(int)>& name, int count, Wrong& wrong)
{
    std::atomic<int> next{0};
    std::vector<std::thread> pool;
    for (unsigned t = 0; t < std::clamp(std::thread::hardware_concurrency(), 2u, 12u); ++t)
        pool.emplace_back([&] {
            std::vector<std::unique_ptr<BlockDeflater>> fast; // used again for every block
            for (int level = 1; level <= 9; ++level)
                fast.push_back(std::make_unique<BlockDeflater>(level));
            QByteArray out(BlockDeflater::kOutputRoom + 8, '\x5A');
            for (int i; (i = next++) < count;) {
                const QByteArray in = block(i);
                for (int level = 1; level <= 9; ++level) {
                    const int n = fast[size_t(level - 1)]->compress(in.constData(), out.data());
                    const QByteArray want = zlibBlock(in, level);
                    if (n != want.size() || std::memcmp(out.constData(), want.constData(), size_t(n)) != 0)
                        wrong.add(QStringLiteral("%1, level %2: %3 bytes, zlib has %4").arg(name(i)).arg(level).arg(n).arg(want.size()));
                    if (!out.endsWith(QByteArray(8, '\x5A')))
                        wrong.add(QStringLiteral("%1, level %2: wrote past its room").arg(name(i)).arg(level));
                }
            }
        });
    for (std::thread& t : pool)
        t.join();
}

} // namespace

class TestPfsDeflate : public QObject {
    Q_OBJECT

private slots:
    void sameAsZlib()
    {
        const int seeds = std::max(1, qEnvironmentVariableIntValue("FW_DEFLATE_SEEDS") > 0 ? qEnvironmentVariableIntValue("FW_DEFLATE_SEEDS") : 60);
        Wrong wrong;
        compareAll([](int i) { return makeBlock(i % kKinds, quint64(i / kKinds)); },
                   [](int i) { return QStringLiteral("kind %1, seed %2").arg(i % kKinds).arg(i / kKinds); }, seeds * kKinds, wrong);
        QVERIFY2(wrong.first.isEmpty(), qPrintable(wrong.first));
    }

    void sameAsZlibOnFiles()
    {
        const QStringList folders = qEnvironmentVariable("FW_DEFLATE_FILES").split(u';', Qt::SkipEmptyParts);
        if (folders.isEmpty())
            QSKIP("FW_DEFLATE_FILES names no folders.");
        std::vector<std::pair<QString, qint64>> blocks;
        for (const QString& folder : folders)
            for (QDirIterator it(folder, QDir::Files, QDirIterator::Subdirectories); it.hasNext();) {
                const QFileInfo fi(it.next());
                for (qint64 at = 0; at < fi.size(); at += kBlock)
                    blocks.emplace_back(fi.filePath(), at);
            }
        const int count = int(std::min<size_t>(blocks.size(), size_t(std::max(1, qEnvironmentVariableIntValue("FW_DEFLATE_BLOCKS") > 0
                                                                                      ? qEnvironmentVariableIntValue("FW_DEFLATE_BLOCKS") : 20000))));
        const size_t step = std::max<size_t>(1, blocks.size() / size_t(count));
        Wrong wrong;
        compareAll([&](int i) {
            QFile f(blocks[size_t(i) * step].first);
            QByteArray b;
            if (f.open(QIODevice::ReadOnly) && f.seek(blocks[size_t(i) * step].second))
                b = f.read(kBlock);
            b.append(QByteArray(kBlock - b.size(), '\0'));
            return b;
        }, [&](int i) { return QStringLiteral("%1 at %2").arg(blocks[size_t(i) * step].first).arg(blocks[size_t(i) * step].second); }, count, wrong);
        qInfo("%d of %d blocks compared", count, int(blocks.size()));
        QVERIFY2(wrong.first.isEmpty(), qPrintable(wrong.first));
    }

    void speed()
    {
        if (qEnvironmentVariable("FW_DEFLATE_BENCH") != u"1")
            QSKIP("FW_DEFLATE_BENCH is not 1.");
        QList<std::pair<QByteArray, int>> sets{{"random", 1}, {"words", 8}, {"numbers", 9}, {"mixed", 10}, {"repeats", 5}, {"zeros", 11}};
        const QStringList folders = qEnvironmentVariable("FW_DEFLATE_FILES").split(u';', Qt::SkipEmptyParts);
        for (int i = 0; i < folders.size(); ++i)
            sets.append({QFileInfo(folders[i]).fileName().toLatin1(), -1 - i});
        for (const auto& [name, kind] : std::as_const(sets)) {
            std::vector<QByteArray> blocks;
            if (kind >= 0) {
                for (int i = 0; i < 40; ++i)
                    blocks.push_back(makeBlock(kind, quint64(i)));
            } else { // some blocks of every file there
                for (QDirIterator it(folders[-1 - kind], QDir::Files, QDirIterator::Subdirectories); it.hasNext() && blocks.size() < 200;) {
                    QFile f(it.next());
                    for (qint64 at = 0; f.open(QIODevice::ReadOnly) && at + kBlock <= f.size() && at < 3 * (f.size() / 3); at += std::max<qint64>(kBlock, f.size() / 3)) {
                        f.seek(at);
                        blocks.push_back(f.read(kBlock));
                        f.close();
                    }
                }
            }
            if (blocks.empty())
                continue;
            for (int level : {1, 6, 9}) {
                double seconds[2] = {1e9, 1e9};
                BlockDeflater fast(level);
                QByteArray out(BlockDeflater::kOutputRoom, Qt::Uninitialized);
                for (int round = 0; round < 2; ++round) {
                    QElapsedTimer t;
                    t.start();
                    for (const QByteArray& b : blocks)
                        zlibBlock(b, level);
                    seconds[0] = std::min(seconds[0], double(t.nsecsElapsed()) / 1e9);
                    t.restart();
                    for (const QByteArray& b : blocks)
                        fast.compress(b.constData(), out.data());
                    seconds[1] = std::min(seconds[1], double(t.nsecsElapsed()) / 1e9);
                }
                const double mib = double(blocks.size()) * kBlock / 1048576.0;
                qInfo("%-8s level %d: zlib %6.1f MiB/s, here %6.1f MiB/s, %.2f times", name.constData(), level, mib / seconds[0], mib / seconds[1],
                      seconds[0] / seconds[1]);
            }
        }
    }
};

QTEST_APPLESS_MAIN(TestPfsDeflate)
#include "tst_pfs_deflate.moc"
