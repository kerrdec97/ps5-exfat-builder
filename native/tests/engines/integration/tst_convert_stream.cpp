// Converting an image to another format without a temporary copy
// (integration/ImageFeed.h): the files of the one image go straight into the
// other. What must hold: nothing is written to the job's temporary folder,
// the new image holds exactly what the old one does (names, contents, file
// times), nothing of the user's build settings changes that, a file that does
// not read the same twice fails the conversion, and what cannot go that way
// is still unpacked first.

#include "core/ArchiveStream.h"
#include "core/FileUtil.h"
#include "core/ParallelWork.h"
#include "core/Settings.h"
#include "core/ZipAhead.h"
#include "engines/ampr/Module.h"
#include "engines/exfat/Module.h"
#include "engines/fpkg/Module.h"
#include "core/DriveKind.h"
#include "core/FileCache.h"
#include "engines/general/Module.h"
#include "engines/integration/ImageFeed.h"
#include "engines/integration/ImageFiles.h"
#include "engines/integration/Module.h"
#include "engines/pfs/Module.h"
#include "engines/ufs2/Module.h"
#include "connect/ps5/Module.h"
#include "support/TestSupport.h"

#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>

#include <atomic>
#include <cstring>

using namespace fw;

namespace {

struct Entry {
    bool isDir = false;
    QByteArray data;
    QDateTime modified;
};

QByteArray fileBytes(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

// What an image holds, read back through its own reader.
Result<QMap<QString, Entry>> contentsOf(const QString& image, int decodeThreads = 1)
{
    FW_TRY_ASSIGN(auto tree, integration::openFileTree(image, {}, decodeThreads));
    QMap<QString, Entry> out;
    for (size_t i = 0; i < tree->items().size(); ++i) {
        const integration::TreeItem& it = tree->items()[i];
        Entry e{it.isDir, QByteArray(qsizetype(it.size), Qt::Uninitialized), it.modified};
        for (qint64 at = 0; at < it.size;) {
            FW_TRY_ASSIGN(const qint64 n, tree->read(int(i), at, e.data.data() + at, it.size - at));
            if (n <= 0)
                return Error(ErrorCode::CorruptData, QStringLiteral("%1 is short").arg(it.path));
            at += n;
        }
        out.insert(it.path, e);
    }
    return out;
}

// Files kept in memory, one of which can read differently the second time.
class MemoryFeed final : public archive::GameFeed {
public:
    std::vector<QByteArray> files;
    int unsteady = -1; // this file changes after its first reading
    int cutShort = -1; // this file ends early
    mutable std::vector<std::atomic<int>> opened;

    explicit MemoryFeed(std::vector<QByteArray> f) : files(std::move(f)), opened(files.size()) {}

    Result<std::unique_ptr<zip::EntryStream>> open(int source) const override
    {
        class Stream final : public zip::EntryStream {
        public:
            QByteArray data;
            qint64 at = 0;
            Result<qint64> read(char* dst, qint64 max) override
            {
                const qint64 n = std::min<qint64>({max, data.size() - at, 70001});
                std::memcpy(dst, data.constData() + at, size_t(n));
                at += n;
                return n;
            }
        };
        auto s = std::make_unique<Stream>();
        s->data = files[size_t(source)];
        if (opened[size_t(source)]++ > 0 && source == unsteady)
            s->data[s->data.size() / 2] = char(s->data[s->data.size() / 2] ^ 0x10);
        if (source == cutShort)
            s->data.chop(1);
        return std::unique_ptr<zip::EntryStream>(std::move(s));
    }
};

QByteArray noise(qint64 n, quint32 seed)
{
    QByteArray b(qsizetype(n), Qt::Uninitialized);
    quint32 x = seed * 2654435761u + 1;
    for (char& c : b) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        c = char(x & 0x3F);
    }
    return b;
}

} // namespace

class TstConvertStream : public QObject {
    Q_OBJECT

    QTemporaryDir m_root;
    std::shared_ptr<SettingsSchema> m_schema = std::make_shared<SettingsSchema>();
    DependencyRegistry m_deps;
    JobFactory m_jobs;
    std::unique_ptr<SettingsStore> m_store;
    QString m_game;
    QMap<QString, QString> m_images; // by format; "box": an exFAT image packed into an .ffpfsc

    struct Ran {
        Result<JobOutcome> result = Error(ErrorCode::Internal, QStringLiteral("not run"));
        QStringList inTemp; // what was seen in the job's temporary folder
        QStringList phases; // the last list of stages
        QStringList steps;  // every stage or step that was shown
        QString error() const { return result.ok() ? result->summary : result.error().toLogString(); }
    };
    Ran run(const QString& kind, const QJsonObject& params)
    {
        Ran out;
        QTemporaryDir temp;
        const auto look = [&] {
            for (const QString& name : QDir(temp.path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden))
                if (!out.inTemp.contains(name))
                    out.inTemp << name;
        };
        std::mutex mutex;
        ProgressReporter reporter(
            [&](const ProgressSnapshot& s) {
                std::lock_guard lock(mutex);
                look();
                out.phases = s.phaseNames;
                if (!out.steps.contains(s.phase))
                    out.steps << s.phase;
            },
            0);
        JobContext ctx{QStringLiteral("direct"), {}, &reporter, Log(QStringLiteral("test")), m_store->snapshot(), temp.path()};
        out.result = [&]() -> Result<JobOutcome> {
            FW_TRY_ASSIGN(auto job, m_jobs.create(kind, params));
            reporter.setPhases(job->phases(), job->phaseWeights(ctx.settings));
            FW_TRY(job->validate(ctx.settings));
            return job->run(ctx);
        }();
        look();
        return out;
    }
    static QString suffixOf(const QString& format) { return format == u"box" ? QStringLiteral("ffpfsc") : format; }

private slots:
    void initTestCase()
    {
        QVERIFY(m_root.isValid());
        ModuleContext ctx{*m_schema, m_deps, m_jobs};
        general::registerModule(ctx);
        exfat::registerModule(ctx);
        ufs2::registerModule(ctx);
        pfs::registerModule(ctx);
        fpkg::registerModule(ctx);
        ampr::registerModule(ctx);
        ps5::registerModule(ctx);
        integration::registerModule(ctx);
        m_store = std::make_unique<SettingsStore>(m_schema, m_root.filePath(QStringLiteral("settings.json")));
        (void)m_store->load();
        QVERIFY(m_store->setValue(general::keys::kFreeSpaceMarginMiB, 0).ok());

        m_game = m_root.filePath(QStringLiteral("game/PPSA05679"));
        const auto file = [&](const QString& name, const QByteArray& data) {
            return fwtest::writeTextFile(m_game + u'/' + name, data);
        };
        QVERIFY(file(QStringLiteral("eboot.bin"), noise(700'000, 1)));
        QVERIFY(file(QStringLiteral("sce_sys/param.json"), R"({"titleId":"PPSA05679","contentVersion":"01.000.000"})"));
        QVERIFY(file(QStringLiteral("data/large.bin"), noise(9'000'001, 2)));
        QVERIFY(file(QStringLiteral("data/zeros.bin"), QByteArray(3 * 1024 * 1024 + 5, '\0')));
        QVERIFY(file(QStringLiteral("data/empty.bin"), {}));
        QVERIFY(file(QStringLiteral("data/notes.bak"), "kept: exclusions are for dumps, not for images"));
        QVERIFY(file(QStringLiteral("data/inner/eboot.bin"), "a second one"));
        for (int i = 0; i < 300; ++i)
            QVERIFY(file(QStringLiteral("data/small/d%1/f%2.dat").arg(i % 7).arg(i), noise(40 + i * 37, quint32(i + 10))));
        const QDateTime then(QDate(2023, 5, 6), QTime(7, 8, 10));
        QDirIterator it(m_game, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
        for (int n = 0; it.hasNext(); ++n) {
            QFile f(it.next());
            QVERIFY(f.open(QIODevice::ReadWrite));
            QVERIFY(f.setFileTime(then.addSecs(2 * n), QFileDevice::FileModificationTime));
        }

        for (const auto& [format, kind] : {std::pair{QStringLiteral("exfat"), QStringLiteral("image.exfat.build")},
                                          std::pair{QStringLiteral("ffpkg"), QStringLiteral("image.ffpkg.build")},
                                          std::pair{QStringLiteral("ffpfs"), QStringLiteral("image.pfs.build")},
                                          std::pair{QStringLiteral("ffpfsc"), QStringLiteral("image.pfs.build")}}) {
            const QString image = m_root.filePath(QStringLiteral("from.") + format);
            const Ran r = run(kind, {{QStringLiteral("source"), m_game}, {QStringLiteral("output"), image}});
            QVERIFY2(r.result.ok(), qPrintable(format + u' ' + r.error()));
            m_images.insert(format, image);
        }
        const QString box = m_root.filePath(QStringLiteral("box.ffpfsc"));
        const Ran r = run(integration::kConvertJob, {{QStringLiteral("image"), m_images[QStringLiteral("exfat")]},
                                                     {QStringLiteral("format"), QStringLiteral("ffpfsc")}, {QStringLiteral("output"), box}});
        QVERIFY2(r.result.ok(), qPrintable(r.error()));
        m_images.insert(QStringLiteral("box"), box);
    }

    // The readers a build takes its files through give what one reader gives,
    // whether one thread reads or several do.
    void readersThatShareAnImageAgree()
    {
        for (const QString& image : std::as_const(m_images)) {
            auto one = contentsOf(image), several = contentsOf(image, 6);
            QVERIFY2(one.ok() && several.ok(), qPrintable(image));
            QCOMPARE(several->keys(), one->keys());
            for (auto it = one->cbegin(); it != one->cend(); ++it)
                QVERIFY2(several->value(it.key()).data == it->data, qPrintable(image + u' ' + it.key()));

            auto listed = integration::listImageFiles(image, {}, 6);
            QVERIFY2(listed.ok(), listed.ok() ? "" : qPrintable(listed.error().toLogString()));
            QCOMPARE(qsizetype(listed->items.size()), one->size());
            // In any order, from several threads at once.
            std::vector<int> files;
            for (size_t i = listed->items.size(); i-- > 0;)
                if (!listed->items[i].isDir)
                    files.push_back(int(i));
            const Status read = forEachParallel(files.size(), 8, {}, [&](size_t k, int) -> Status {
                const archive::GameItem& item = listed->items[size_t(files[k])];
                FW_TRY_ASSIGN(const QByteArray data, archive::readGameFile(*listed, item.path, 1 << 30, {}));
                return data == one->value(item.path).data ? success()
                                                          : Status(Error(ErrorCode::CorruptData, item.path + QStringLiteral(" differs")));
            });
            QVERIFY2(read.ok(), read.ok() ? "" : qPrintable(image + u' ' + read.error().toLogString()));

            // The image is let go (the system forgets a file nobody has open) and opened again.
            const QString path = listed->items[size_t(files.front())].path;
            {
                auto open = listed->feed->open(listed->items[size_t(files.front())].source);
                QVERIFY(open.ok());
                QVERIFY(!listed->feed->letGo());
            }
            QVERIFY(listed->feed->letGo());
            QVERIFY(dropFromFileCache(image));
            auto after = archive::readGameFile(*listed, path, 1 << 30, {});
            QVERIFY2(after.ok(), after.ok() ? "" : qPrintable(after.error().toLogString()));
            QCOMPARE(*after, one->value(path).data);
        }
    }

    // On a hard disk the source is read again before the check of the new
    // image, as a step that shows; an .ffpfs did it after, with a full bar.
    void theSecondReadingShowsOnAHardDisk()
    {
        overrideDriveKindForTests(DriveKind::HardDisk);
        for (const QString& f : {QStringLiteral("exfat"), QStringLiteral("ffpkg"), QStringLiteral("ffpfs")}) {
            const QString from = m_images[f == u"exfat" ? QStringLiteral("ffpkg") : QStringLiteral("exfat")];
            const Ran r = run(integration::kConvertJob, {{QStringLiteral("image"), from}, {QStringLiteral("format"), f},
                                                         {QStringLiteral("output"), m_root.filePath(QStringLiteral("hdd.") + f)}});
            QVERIFY2(r.result.ok(), qPrintable(r.error()));
            QCOMPARE(r.result->verification, Verification::Passed);
            QVERIFY2(r.steps.contains(QStringLiteral("Reading the source again")), qPrintable(f + u' ' + r.steps.join(u',')));
        }
        clearDriveKindOverride();
    }

    void nothingIsUnpackedToDisk_data()
    {
        QTest::addColumn<QString>("from");
        QTest::addColumn<QString>("to");
        for (const char* from : {"exfat", "ffpkg", "ffpfs", "ffpfsc", "box"})
            for (const char* to : {"exfat", "ffpkg", "ffpfs", "ffpfsc"})
                if (suffixOf(QLatin1String(from)) != QLatin1String(to))
                    QTest::newRow(qPrintable(QStringLiteral("%1-%2").arg(QLatin1String(from), QLatin1String(to))))
                        << QString::fromLatin1(from) << QString::fromLatin1(to);
    }
    void nothingIsUnpackedToDisk()
    {
        QFETCH(QString, from);
        QFETCH(QString, to);
        // Settings for building from a dump: none of them applies.
        const QVariantMap before{{pfs::keys::kExcludes, m_store->value(pfs::keys::kExcludes)},
                                 {exfat::keys::kExcludePatterns, m_store->value(exfat::keys::kExcludePatterns)}};
        const auto restore = qScopeGuard([&] {
            for (auto it = before.cbegin(); it != before.cend(); ++it)
                (void)m_store->setValue(it.key(), it.value());
        });
        QVERIFY(m_store->setValue(pfs::keys::kExcludes, QStringList{QStringLiteral("*.bak")}).ok());
        QVERIFY(m_store->setValue(exfat::keys::kExcludePatterns, QStringList{QStringLiteral("*.bak")}).ok());

        const QString image = m_images.value(from), out = m_root.filePath(QStringLiteral("out/%1.%2").arg(from, to));
        const QByteArray source = fileBytes(image);
        const Ran r = run(integration::kConvertJob, {{QStringLiteral("image"), image}, {QStringLiteral("format"), to}, {QStringLiteral("output"), out},
                                                     {QStringLiteral("method"), QStringLiteral("repack")}});
        QVERIFY2(r.result.ok(), qPrintable(r.error()));
        QCOMPARE(r.result->verification, Verification::Passed);
        QCOMPARE(r.inTemp, QStringList());
        QCOMPARE(fileBytes(image), source);
        QVERIFY(!QFileInfo::exists(PartFile::partPathFor(out)));

        auto was = contentsOf(image), is = contentsOf(out);
        QVERIFY(was.ok());
        QVERIFY2(is.ok(), is.ok() ? "" : qPrintable(is.error().toLogString()));
        QCOMPARE(is->keys(), was->keys());
        QVERIFY(is->contains(QStringLiteral("data/notes.bak")));
        // An .ffpkg and a PFS image are written with one time for everything
        // (as their reference tools write them); an exFAT image has each file's.
        const bool keepsTimes = from == u"ffpkg" && to == u"exfat";
        for (auto it = was->cbegin(); it != was->cend(); ++it) {
            const Entry e = is->value(it.key());
            QCOMPARE(e.isDir, it->isDir);
            QVERIFY2(e.data == it->data, qPrintable(it.key()));
            if (keepsTimes && !e.isDir)
                QVERIFY2(std::abs(e.modified.secsTo(it->modified)) <= 2,
                         qPrintable(it.key() + u' ' + e.modified.toString() + u' ' + it->modified.toString()));
        }
    }

    // What cannot be handed over as it is read is unpacked first, as before.
    void filesCompressedOneByOneAreUnpackedFirst()
    {
        QVERIFY(m_store->setValue(pfs::keys::kCompressFiles, true).ok());
        const auto restore = qScopeGuard([&] { (void)m_store->setValue(pfs::keys::kCompressFiles, false); });
        const QString packed = m_root.filePath(QStringLiteral("out/one-by-one.ffpfs"));
        const Ran to = run(integration::kConvertJob, {{QStringLiteral("image"), m_images[QStringLiteral("exfat")]},
                                                      {QStringLiteral("format"), QStringLiteral("ffpfs")}, {QStringLiteral("output"), packed}});
        QVERIFY2(to.result.ok(), qPrintable(to.error()));
        QCOMPARE(to.result->verification, Verification::Passed);
        QVERIFY(!to.inTemp.isEmpty());
        QCOMPARE(to.phases, (QStringList{QStringLiteral("Extracting"), QStringLiteral("Building")}));

        QVERIFY(m_store->setValue(pfs::keys::kCompressFiles, false).ok());
        const QString back = m_root.filePath(QStringLiteral("out/one-by-one.exfat"));
        const Ran from = run(integration::kConvertJob, {{QStringLiteral("image"), packed}, {QStringLiteral("format"), QStringLiteral("exfat")},
                                                        {QStringLiteral("output"), back}});
        QVERIFY2(from.result.ok(), qPrintable(from.error()));
        QVERIFY(!from.inTemp.isEmpty());
    }

    // An image has no checksums of its files: what was read wrong once would
    // be in the new image, and verify there. The second reading notices.
    void aFileThatReadsDifferentlyTwiceIsNoticed()
    {
        auto feed = std::make_shared<MemoryFeed>(std::vector<QByteArray>{noise(300'000, 3), noise(5, 4), noise(2'500'000, 5), QByteArray()});
        archive::GameListing game;
        game.archive = QStringLiteral("a.exfat");
        std::vector<archive::Placement> places;
        qint64 at = 0;
        for (size_t i = 0; i < feed->files.size(); ++i) {
            archive::GameItem item;
            item.entry = item.path = QStringLiteral("file%1").arg(i);
            item.size = feed->files[i].size();
            item.source = int(i);
            game.items.push_back(item);
            archive::Placement p;
            p.write = true;
            if (item.size > 0)
                p.extents.push_back({0, at, item.size});
            at += item.size;
            places.push_back(p);
        }
        game.files = qint64(feed->files.size());
        game.bytes = at;
        game.feed = feed;
        const QString image = m_root.filePath(QStringLiteral("feed.bin"));
        QFile f(image);
        QVERIFY(f.open(QIODevice::WriteOnly) && f.resize(at));
        f.close();

        for (const int threads : {1, 4}) {
            feed->unsteady = -1;
            for (auto& n : feed->opened)
                n = 0;
            auto written = archive::streamGameInto(game, places, image, 1 << 20, {}, nullptr, threads);
            QVERIFY2(written.ok(), written.ok() ? "" : qPrintable(written.error().toLogString()));
            QCOMPARE(fileBytes(image), feed->files[0] + feed->files[1] + feed->files[2]);
            for (const auto& n : feed->opened)
                QCOMPARE(n.load(), 1);
            {
                archive::SecondReading again(game, written->digests, true, {}, threads);
                QVERIFY(again.readFirst(nullptr).ok());
                QVERIFY(again.finish().ok());
            }
            QCOMPARE(feed->opened[2].load(), 2);
            { // verification is off: nothing is read again
                archive::SecondReading again(game, written->digests, false, {}, threads);
                QVERIFY(again.readFirst(nullptr).ok());
                QVERIFY(again.finish().ok());
            }
            QCOMPARE(feed->opened[2].load(), 2);

            feed->unsteady = 2;
            archive::SecondReading again(game, written->digests, true, {}, threads);
            Status s = again.readFirst(nullptr);
            if (s.ok())
                s = again.finish();
            QVERIFY(!s.ok());
            QCOMPARE(s.error().code, ErrorCode::VerificationFailed);
            QVERIFY2(s.error().message.contains(QStringLiteral("file2")), qPrintable(s.error().message));

            // A cancel does not make it good.
            if (threads > 1) {
                const int before = feed->opened[2].load();
                archive::SecondReading cancelled(game, written->digests, true, {}, threads);
                QTRY_COMPARE(feed->opened[2].load(), before + 1);
                QTest::qWait(300); // it has compared it by now
                const Status found = cancelled.giveUp();
                QVERIFY(!found.ok());
                QCOMPARE(found.error().code, ErrorCode::VerificationFailed);
            }

            // Given up before its end: no wait, no crash.
            archive::SecondReading dropped(game, written->digests, true, {}, threads);
        }

        feed->unsteady = -1;
        feed->cutShort = 0;
        for (const int threads : {1, 4})
            QVERIFY(!archive::streamGameInto(game, places, image, 1 << 20, {}, nullptr, threads).ok());
    }
};

QTEST_GUILESS_MAIN(TstConvertStream)
#include "tst_convert_stream.moc"
