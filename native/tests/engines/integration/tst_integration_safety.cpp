// What the pack, unpack, extract, stage and convert jobs must never do:
// write outside their output for a crafted pack index or image, delete or
// change something they did not create, lose a game's files behind a link or
// an unreadable folder without saying so, or leave an existing image renamed
// when a conversion fails. Also: zipped sources keep the job's phases, and an
// image built with zstd packs is uploaded like any other.

#include "connect/ps5/Module.h"
#include "core/FileUtil.h"
#include "core/FsLinks.h"
#include "core/Settings.h"
#include "core/Zip.h"
#include "engines/ampr/GameFiles.h"
#include "engines/ampr/GamePack.h"
#include "engines/ampr/Module.h"
#include "engines/ampr/ZstdPack.h"
#include "engines/exfat/ExfatReader.h"
#include "engines/exfat/Module.h"
#include "engines/fpkg/Module.h"
#include "engines/fpkg/SourceStager.h"
#include "engines/general/Module.h"
#include "engines/integration/GameSources.h"
#include "engines/integration/ImageFiles.h"
#include "engines/integration/Module.h"
#include "engines/pfs/Module.h"
#include "engines/pfs/PfsSource.h"
#include "engines/ufs2/Module.h"
#include "jobs/JobQueue.h"
#include "support/ProgressAudit.h"
#include "support/TestSupport.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QJsonArray>
#include <QProcess>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <atomic>
#include <cmath>
#include <cstring>

using namespace fw;

namespace {

struct Env {
    std::shared_ptr<SettingsSchema> schema = std::make_shared<SettingsSchema>();
    DependencyRegistry deps;
    JobFactory jobs;
    std::unique_ptr<SettingsStore> store;
    std::unique_ptr<JobQueue> queue;
    explicit Env(const QString& dir)
    {
        ModuleContext ctx{*schema, deps, jobs};
        general::registerModule(ctx);
        exfat::registerModule(ctx);
        ufs2::registerModule(ctx);
        pfs::registerModule(ctx);
        fpkg::registerModule(ctx);
        ampr::registerModule(ctx);
        ps5::registerModule(ctx);
        integration::registerModule(ctx);
        store = std::make_unique<SettingsStore>(schema, dir + QStringLiteral("/settings.json"));
        (void)store->load();
        (void)store->setValue(general::keys::kFreeSpaceMarginMiB, 0);
        queue = std::make_unique<JobQueue>(*store, jobs);
    }
    std::optional<JobRecord> run(const QString& kind, const QJsonObject& params, const QVariantMap& overrides = {})
    {
        auto id = queue->enqueue(kind, params, overrides);
        if (!id.ok()) {
            qWarning() << "enqueue failed:" << id.error().toLogString();
            return std::nullopt;
        }
        (void)QTest::qWaitFor([&] { auto r = queue->record(id.value()); return r && isTerminal(r->state); }, 180000);
        return queue->record(id.value());
    }
    // Runs a job on this thread, so a test can watch its progress and act
    // (cancel, change a file) at a chosen moment.
    // `audit` watches the progress and gets the last state at the end.
    Result<JobOutcome> runDirect(const QString& kind, const QJsonObject& params,
                                 const std::function<void(const ProgressSnapshot&)>& watch = {},
                                 const CancellationToken& token = {}, fwtest::ProgressAudit* audit = nullptr)
    {
        FW_TRY_ASSIGN(auto job, jobs.create(kind, params));
        QTemporaryDir temp;
        ProgressReporter reporter(
            [&](const ProgressSnapshot& s) {
                if (audit)
                    audit->report(s);
                if (watch)
                    watch(s);
            },
            0);
        if (audit)
            audit->watch(&reporter);
        JobContext ctx{QStringLiteral("direct"), token, &reporter, Log(QStringLiteral("test")), store->snapshot(), temp.path()};
        reporter.setPhases(job->phases(), job->phaseWeights(ctx.settings)); // as the queue declares them
        FW_TRY(job->validate(ctx.settings));
        auto r = job->run(ctx);
        if (audit) {
            reporter.finish();
            audit->finish(reporter.snapshot(), r.ok() && r->verification != Verification::Failed);
            audit->watch(nullptr);
        }
        return r;
    }
};

QString describe(const std::optional<JobRecord>& r)
{
    if (!r)
        return QStringLiteral("no record");
    return jobStateName(r->state) + QStringLiteral(": ") + (r->error ? r->error->toLogString() : (r->outcome ? r->outcome->summary : QString()));
}

QByteArray fileBytes(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

QByteArray compressible(qint64 n, char seed)
{
    QByteArray b(qsizetype(n), '\0');
    for (qint64 i = 0; i < n; ++i)
        b[qsizetype(i)] = char('a' + ((i / 97 + seed) % 7));
    return b;
}

// Everything under `root` (files and folders), relative paths, sorted.
QStringList listAll(const QString& root)
{
    QStringList out;
    QDirIterator it(root, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (it.hasNext())
        out << QDir(root).relativeFilePath(it.next());
    out.sort();
    return out;
}

QStringList sorted(QStringList list)
{
    list.sort();
    return list;
}

class BytesReader final : public ampr::SequentialReader {
public:
    explicit BytesReader(QByteArray b) : m_b(std::move(b)) {}
    Result<qint64> read(char* dst, qint64 max) override
    {
        const qint64 n = std::min<qint64>(max, m_b.size() - m_pos);
        std::memcpy(dst, m_b.constData() + m_pos, size_t(n));
        m_pos += n;
        return n;
    }

private:
    QByteArray m_b;
    qint64 m_pos = 0;
};

ampr::PackInput input(const QByteArray& path, const QByteArray& data)
{
    ampr::PackInput p;
    p.path = path;
    p.size = data.size();
    p.open = [data]() -> Result<std::unique_ptr<ampr::SequentialReader>> {
        return std::unique_ptr<ampr::SequentialReader>(new BytesReader(data));
    };
    return p;
}

bool zipFolder(const QString& folder, const QString& zipPath, const QString& prefix)
{
    zip::Writer w;
    if (!w.open(zipPath, true).ok())
        return false;
    QDirIterator it(folder, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString p = it.next();
        if (!w.addFile(prefix + QDir(folder).relativeFilePath(p), p, zip::Method::Deflate, {}).ok())
            return false;
    }
    return w.finish(true).ok();
}

// Renames the entry `from` of an exFAT image to `to` (same length, at most 15
// characters) in its name entry and fixes the entry set's checksum, so only
// the name itself is wrong.
bool renameExfatEntry(const QString& image, const QString& from, const QString& to)
{
    if (from.size() != to.size() || from.size() > 14)
        return false;
    QFile f(image);
    if (!f.open(QIODevice::ReadWrite))
        return false;
    QByteArray all = f.readAll();
    QByteArray pattern("\xC1\x00", 2);
    for (const QChar c : from) {
        pattern.append(char(c.unicode() & 0xFF));
        pattern.append(char(c.unicode() >> 8));
    }
    pattern.append("\0\0", 2);
    for (qsizetype p = all.indexOf(pattern); p >= 0; p = all.indexOf(pattern, p + 1)) {
        if (p < 64 || p % 32 != 0 || quint8(all[p - 64]) != 0x85 || quint8(all[p - 32]) != 0xC0 || quint8(all[p - 63]) != 2
            || quint8(all[p - 29]) != from.size())
            continue;
        for (qsizetype i = 0; i < to.size(); ++i) {
            all[p + 2 + 2 * i] = char(to[i].unicode() & 0xFF);
            all[p + 3 + 2 * i] = char(to[i].unicode() >> 8);
        }
        quint16 sum = 0;
        for (int i = 0; i < 96; ++i) {
            if (i == 2 || i == 3)
                continue;
            sum = quint16(((sum & 1) ? 0x8000u : 0u) + (sum >> 1) + quint8(all[p - 64 + i]));
        }
        all[p - 62] = char(sum & 0xFF);
        all[p - 61] = char(sum >> 8);
        return f.seek(0) && f.write(all) == all.size();
    }
    return false;
}

// Stands for an image job whose verification the user cancels: it waits in
// its verification stage for the cancel, then returns its outcome, as the
// engines do (GitHub #97).
class VerificationCancelledJob final : public Job {
public:
    QString kind() const override { return QStringLiteral("test.verificationCancelled"); }
    QString title() const override { return QStringLiteral("verification cancelled"); }
    QStringList phases() const override { return {QStringLiteral("Writing"), QStringLiteral("Verifying")}; }
    QJsonObject parameters() const override { return {}; }
    Result<JobOutcome> run(JobContext& ctx) override
    {
        ctx.progress->beginPhase(1, 0);
        for (int i = 0; i < 2000 && ctx.token.sleepFor(10); ++i) {
        }
        JobOutcome o;
        o.verification = ctx.token.isCancelled() ? Verification::Skipped : Verification::Passed;
        o.verificationDetail = QStringLiteral("Verification was cancelled, so the output is not verified.");
        o.summary = QStringLiteral("kept");
        return o;
    }
};

} // namespace

class TestIntegrationSafety : public QObject {
    Q_OBJECT

private slots:
    void initTestCase()
    {
        QVERIFY(m_root.isValid());
        fwtest::isolateAppData(m_root);
        m_game = m_root.filePath(QStringLiteral("dumps/PPSA01234"));
        QVERIFY(fwtest::writeTextFile(m_game + QStringLiteral("/eboot.bin"), QByteArray("\x54\x14\xF5\xEE", 4) + QByteArray(70000, 'E')));
        QVERIFY(fwtest::writeTextFile(m_game + QStringLiteral("/sce_sys/param.json"),
                                      R"({"titleId":"PPSA01234","contentId":"UP0000-PPSA01234_00-0000000000000000","contentVersion":"01.000.000"})"));
        QVERIFY(fwtest::writeTextFile(m_game + QStringLiteral("/data/level1.bin"), compressible(1500 * 1024, 3)));
        QVERIFY(fwtest::writeTextFile(m_game + QStringLiteral("/data/strings/ja.txt"), compressible(300 * 1024, 5)));
        QVERIFY(fwtest::writeTextFile(m_game + QStringLiteral("/fakelib/libSceNpAuth.sprx"), QByteArray("backport")));
        m_env = std::make_unique<Env>(m_root.filePath(QStringLiteral("env")));
    }

    // ---- crafted names -----------------------------------------------------------------

    // A zstd pack index may list any path that has no "..": "C:/..." passes
    // the format's own check. Nothing may be written there.
    void hostileZstdIndexCannotLeaveTheOutput()
    {
        const QString escaped = m_root.filePath(QStringLiteral("escaped"));
        if (escaped.startsWith(u'/'))
            QSKIP("An absolute path in a pack index needs a drive letter (it starts with '/' here and the index refuses it).");
        const QString game = m_root.filePath(QStringLiteral("hostile-zstd/PPSA06666"));
        QVERIFY(fwtest::writeTextFile(game + QStringLiteral("/eboot.bin"), QByteArray("\x54\x14\xF5\xEE", 4) + QByteArray(100, 'E')));
        QVERIFY(fwtest::writeTextFile(game + QStringLiteral("/sce_sys/param.json"), R"({"titleId":"PPSA06666"})"));
        std::vector<ampr::PackInput> in;
        in.push_back(input("data/ok.bin", compressible(300000, 1)));
        in.push_back(input((escaped + QStringLiteral("/evil.bin")).toUtf8(), compressible(5000, 2)));
        in.push_back(input((escaped + QStringLiteral("/evil.sprx")).toUtf8(), compressible(5000, 3))); // always loose when packed again
        auto packed = ampr::writeZstdPack(std::move(in), {}, game, {});
        QVERIFY2(packed.ok(), packed.ok() ? "" : qPrintable(packed.error().toLogString()));

        const QString outDir = m_root.filePath(QStringLiteral("hostile-zstd/out"));
        QVERIFY(QDir().mkpath(outDir));
        for (const QString& kind : {ampr::kUnpackJob, integration::kGameExtractJob, ampr::kPackJob}) {
            auto r = m_env->run(kind, {{QStringLiteral("source"), game}, {QStringLiteral("output"), outDir + QStringLiteral("/result")}});
            QVERIFY2(r && r->state == JobState::Failed, qPrintable(kind + u' ' + describe(r)));
            QVERIFY2(r->error->message.contains(QLatin1String("unsafe path")), qPrintable(r->error->toLogString()));
            QVERIFY2(!QFileInfo::exists(escaped), qPrintable(kind));
            QCOMPARE(listAll(outDir), QStringList()); // no output, no ".part", no marker
        }
        // FPKG staging of the packed folder.
        auto stager = fpkg::folderStagerFor(game);
        QVERIFY(stager);
        const QString dest = m_root.filePath(QStringLiteral("hostile-zstd/stage"));
        QVERIFY(QDir().mkpath(dest));
        const Status staged = stager->stage(game, dest, {}, nullptr);
        QVERIFY(!staged.ok());
        QVERIFY2(staged.error().message.contains(QLatin1String("unsafe path")), qPrintable(staged.error().toLogString()));
        QVERIFY(!QFileInfo::exists(escaped));
        QCOMPARE(listAll(dest), QStringList());
    }

    // An exFAT image whose folder is named "..": the reader reports the name
    // as a problem but still lists the entry.
    void hostileImageTreeCannotLeaveTheOutput()
    {
        const QString src = m_root.filePath(QStringLiteral("hostile-image/src"));
        QVERIFY(fwtest::writeTextFile(src + QStringLiteral("/eboot.bin"), QByteArray(2000, 'E')));
        QVERIFY(fwtest::writeTextFile(src + QStringLiteral("/sce_sys/param.json"), R"({"titleId":"PPSA06667"})"));
        QVERIFY(fwtest::writeTextFile(src + QStringLiteral("/ZQ/evil.bin"), QByteArray(3000, 'x')));
        const QString image = m_root.filePath(QStringLiteral("hostile-image/game.exfat"));
        auto built = m_env->run(QStringLiteral("image.exfat.build"), {{QStringLiteral("source"), src}, {QStringLiteral("output"), image}});
        QVERIFY2(built && built->state == JobState::Succeeded, qPrintable(describe(built)));
        QVERIFY(renameExfatEntry(image, QStringLiteral("ZQ"), QStringLiteral("..")));
        const QString outDir = m_root.filePath(QStringLiteral("hostile-image/out"));
        QVERIFY(QDir().mkpath(outDir));
        // The writer's own guard, without the jobs' check that comes before it.
        {
            auto tree = integration::openFileTree(image, {});
            QVERIFY2(tree.ok(), tree.ok() ? "" : qPrintable(tree.error().toLogString()));
            QVERIFY2((*tree)->find(QStringLiteral("../evil.bin")) >= 0, "the crafted name must reach the image's file list");
            QVERIFY(!(*tree)->problems().isEmpty());
            auto unpacked = ampr::unpackGame(integration::gameFilesOf(std::move(*tree)), outDir + QStringLiteral("/result"), {}, {}, nullptr,
                                             Log(QStringLiteral("test")));
            QVERIFY(!unpacked.ok());
            QVERIFY2(unpacked.error().message.contains(QLatin1String("unsafe path")), qPrintable(unpacked.error().toLogString()));
            QCOMPARE(listAll(outDir), QStringList());
        }
        auto r = m_env->run(integration::kGameExtractJob, {{QStringLiteral("source"), image}, {QStringLiteral("output"), outDir + QStringLiteral("/result")}});
        QVERIFY2(r && r->state == JobState::Failed, qPrintable(describe(r)));
        QVERIFY2(r->error->message.contains(QLatin1String("invalid name")), qPrintable(r->error->toLogString()));
        QCOMPARE(listAll(outDir), QStringList());

        auto stager = fpkg::sourceStagerFor(image);
        QVERIFY(stager);
        const QString dest = m_root.filePath(QStringLiteral("hostile-image/stage"));
        QVERIFY(QDir().mkpath(dest));
        const Status staged = stager->stage(image, dest, {}, nullptr);
        QVERIFY(!staged.ok());
        QVERIFY2(staged.error().message.contains(QLatin1String("invalid name")), qPrintable(staged.error().toLogString()));
        QCOMPARE(listAll(dest), QStringList());
    }

    // ---- outputs the job did not create ----------------------------------------------------

    void packAndUnpackOnlyRemoveWhatTheyCreated()
    {
        const QString base = m_root.filePath(QStringLiteral("owned"));
        QVERIFY(QDir().mkpath(base));
        const QJsonObject pack{{QStringLiteral("source"), m_game}, {QStringLiteral("output"), base + QStringLiteral("/packed")}};
        const QString packed = base + QStringLiteral("/packed");

        // The output is an existing file: refused, the file stays.
        QVERIFY(fwtest::writeTextFile(packed, "mine"));
        for (const QString& kind : {ampr::kPackJob, ampr::kUnpackJob, integration::kGameExtractJob}) {
            auto r = m_env->runDirect(kind, pack);
            QVERIFY2(!r.ok(), qPrintable(kind));
            QCOMPARE(r.error().code, ErrorCode::AlreadyExists);
            QVERIFY2(r.error().message.contains(QLatin1String("not a folder")), qPrintable(r.error().toLogString()));
            QCOMPARE(fileBytes(packed), QByteArray("mine"));
        }
        QVERIFY(QFile::remove(packed));

        // The (empty) output gains a file while the job is packing: the job
        // fails at the end, the folder with the user's file is untouched, and
        // the finished packed folder is kept next to it, not deleted.
        QVERIFY(QDir().mkpath(packed));
        // The sink may run on any of the job's threads: one of them does the deed.
        std::atomic<bool> dropped{false};
        std::atomic_flag droppedOnce = ATOMIC_FLAG_INIT;
        auto late = m_env->runDirect(ampr::kPackJob, pack, [&](const ProgressSnapshot& s) {
            if (s.phase == u"Packing" && !droppedOnce.test_and_set())
                dropped = fwtest::writeTextFile(packed + QStringLiteral("/keep.txt"), "mine");
        });
        QVERIFY(dropped.load());
        QVERIFY(!late.ok());
        QCOMPARE(late.error().code, ErrorCode::AlreadyExists);
        const QString keptPack = packed + QStringLiteral(".new");
        QVERIFY2(late.error().message.contains(QDir::toNativeSeparators(keptPack)), qPrintable(late.error().toLogString()));
        QVERIFY(QFile::exists(keptPack + QStringLiteral("/ampr_zstd.index")));
        QVERIFY(removeTreeSafely(keptPack).ok());
        QCOMPARE(listAll(base), QStringList({QStringLiteral("packed"), QStringLiteral("packed/keep.txt")}));
        QCOMPARE(fileBytes(packed + QStringLiteral("/keep.txt")), QByteArray("mine"));
        // And before it starts: run() checks again after validate().
        auto before = m_env->runDirect(ampr::kPackJob, pack);
        QVERIFY(!before.ok());
        QCOMPARE(before.error().code, ErrorCode::AlreadyExists);
        QCOMPARE(fileBytes(packed + QStringLiteral("/keep.txt")), QByteArray("mine"));
        QVERIFY(QFile::remove(packed + QStringLiteral("/keep.txt")));

        // Cancelled half-way: the empty folder the user made is still there
        // and still empty; nothing else is left.
        CancellationSource cancel;
        auto cancelled = m_env->runDirect(ampr::kPackJob, pack, [&](const ProgressSnapshot& s) {
            if (s.phase == u"Packing" && s.done > 0)
                cancel.cancel();
        }, cancel.token());
        QVERIFY(!cancelled.ok());
        QVERIFY2(cancelled.error().isCancelled(), qPrintable(cancelled.error().toLogString()));
        QCOMPARE(listAll(base), QStringList({QStringLiteral("packed")}));

        // A source file that changes while it is packed fails the job half-way.
        const QString moving = m_root.filePath(QStringLiteral("owned-src/PPSA01234"));
        for (const QString& rel : {QStringLiteral("eboot.bin"), QStringLiteral("sce_sys/param.json"), QStringLiteral("data/level1.bin")})
            QVERIFY(fwtest::writeTextFile(moving + u'/' + rel, fileBytes(m_game + u'/' + rel)));
        std::atomic<bool> shrunk{false};
        std::atomic_flag shrunkOnce = ATOMIC_FLAG_INIT;
        auto failed = m_env->runDirect(ampr::kPackJob, {{QStringLiteral("source"), moving}, {QStringLiteral("output"), packed}},
                                       [&](const ProgressSnapshot& s) {
                                           if (s.phase == u"Packing" && !shrunkOnce.test_and_set())
                                               shrunk = QFile::resize(moving + QStringLiteral("/data/level1.bin"), 1000);
                                       });
        QVERIFY(shrunk.load());
        QVERIFY(!failed.ok());
        QVERIFY(!failed.error().isCancelled());
        QCOMPARE(listAll(base), QStringList({QStringLiteral("packed")}));

        // A good run fills the folder.
        auto good = m_env->runDirect(ampr::kPackJob, pack);
        QVERIFY2(good.ok(), good.ok() ? "" : qPrintable(good.error().toLogString()));
        QVERIFY(QFile::exists(packed + QStringLiteral("/ampr_zstd.index")));
        QVERIFY(!QFileInfo::exists(packed + QStringLiteral(".part")));
        QVERIFY(!QFileInfo::exists(packed + QStringLiteral(".part.writing")));

        // Unpack: a damaged pack volume fails half-way, a cancel stops it; an
        // output folder the user made stays (empty), a new one never appears.
        const QString broken = base + QStringLiteral("/broken");
        for (const QString& rel : listAll(packed))
            if (QFileInfo(packed + u'/' + rel).isFile())
                QVERIFY(fwtest::writeTextFile(broken + u'/' + rel, fileBytes(packed + u'/' + rel)));
        {
            QFile vol(broken + QStringLiteral("/ampr_zstd-000.pak"));
            QVERIFY(vol.open(QIODevice::ReadWrite));
            QVERIFY(vol.seek(vol.size() - 20));
            char c = 0;
            QVERIFY(vol.read(&c, 1) == 1);
            c = char(c ^ 0x5A);
            QVERIFY(vol.seek(vol.size() - 20));
            QVERIFY(vol.write(&c, 1) == 1);
        }
        const QString un = base + QStringLiteral("/unpacked");
        QVERIFY(QDir().mkpath(un));
        auto damaged = m_env->runDirect(ampr::kUnpackJob, {{QStringLiteral("source"), broken}, {QStringLiteral("output"), un}});
        QVERIFY(!damaged.ok());
        QVERIFY(QFileInfo(un).isDir());
        QCOMPARE(listAll(un), QStringList());
        QVERIFY(!QFileInfo::exists(un + QStringLiteral(".part")));
        QVERIFY(!QFileInfo::exists(un + QStringLiteral(".part.writing")));

        const QString un2 = base + QStringLiteral("/unpacked-new");
        CancellationSource cancel2;
        auto stopped = m_env->runDirect(ampr::kUnpackJob, {{QStringLiteral("source"), packed}, {QStringLiteral("output"), un2}},
                                        [&](const ProgressSnapshot& s) {
                                            if (s.phase == u"Unpacking" && s.done > 0)
                                                cancel2.cancel();
                                        }, cancel2.token());
        QVERIFY(!stopped.ok());
        QVERIFY(stopped.error().isCancelled());
        QVERIFY(!QFileInfo::exists(un2));
        QVERIFY(!QFileInfo::exists(un2 + QStringLiteral(".part")));
        QVERIFY(!QFileInfo::exists(un2 + QStringLiteral(".part.writing")));

        // A leftover "<output>.part" that is not this app's is refused, not removed.
        QVERIFY(fwtest::writeTextFile(un2 + QStringLiteral(".part/theirs.txt"), "theirs"));
        auto foreign = m_env->runDirect(ampr::kUnpackJob, {{QStringLiteral("source"), packed}, {QStringLiteral("output"), un2}});
        QVERIFY(!foreign.ok());
        QCOMPARE(foreign.error().code, ErrorCode::AlreadyExists);
        QCOMPARE(fileBytes(un2 + QStringLiteral(".part/theirs.txt")), QByteArray("theirs"));
        QVERIFY(removeTreeSafely(un2 + QStringLiteral(".part")).ok());

        auto fine = m_env->runDirect(ampr::kUnpackJob, {{QStringLiteral("source"), packed}, {QStringLiteral("output"), un2}});
        QVERIFY2(fine.ok(), fine.ok() ? "" : qPrintable(fine.error().toLogString()));
        QCOMPARE(fileBytes(un2 + QStringLiteral("/data/level1.bin")), fileBytes(m_game + QStringLiteral("/data/level1.bin")));
    }

    // The packed folder is kept: its loose files are copies, so changing one
    // in place never changes the dump it was made from.
    void packedFolderSharesNothingWithTheSource()
    {
        const QString out = m_root.filePath(QStringLiteral("shared/packed"));
        auto r = m_env->run(ampr::kPackJob, {{QStringLiteral("source"), m_game}, {QStringLiteral("output"), out}});
        QVERIFY2(r && r->state == JobState::Succeeded, qPrintable(describe(r)));
        const QByteArray original = fileBytes(m_game + QStringLiteral("/eboot.bin"));
        QCOMPARE(fileBytes(out + QStringLiteral("/eboot.bin")), original);
        for (const QString& rel : {QStringLiteral("eboot.bin"), QStringLiteral("sce_sys/param.json"), QStringLiteral("fakelib/libSceNpAuth.sprx")}) {
            QFile f(out + u'/' + rel);
            QVERIFY(f.open(QIODevice::ReadWrite));
            QVERIFY(f.write("PATCHED") == 7);
        }
        QCOMPARE(fileBytes(m_game + QStringLiteral("/eboot.bin")), original);
        QVERIFY(fileBytes(m_game + QStringLiteral("/sce_sys/param.json")).startsWith("{"));
        QCOMPARE(fileBytes(m_game + QStringLiteral("/fakelib/libSceNpAuth.sprx")), QByteArray("backport"));
    }

    // ---- sources that are not what they seem ---------------------------------------------------

    // A folder that is a junction (a dump spread over two drives) is packed
    // like the plain builds pack it; a link back into the game is left out
    // with a warning instead of silently.
    void linkedFoldersArePackedAndLoopsAreReported()
    {
        const QString game = m_root.filePath(QStringLiteral("linked/PPSA07777"));
        const QString far = m_root.filePath(QStringLiteral("linked-elsewhere/assets"));
        QVERIFY(fwtest::writeTextFile(game + QStringLiteral("/eboot.bin"), QByteArray("\x54\x14\xF5\xEE", 4) + QByteArray(100, 'E')));
        QVERIFY(fwtest::writeTextFile(game + QStringLiteral("/sce_sys/param.json"), R"({"titleId":"PPSA07777"})"));
        QVERIFY(fwtest::writeTextFile(game + QStringLiteral("/data/near.bin"), compressible(300000, 1)));
        QVERIFY(fwtest::writeTextFile(far + QStringLiteral("/far.bin"), compressible(400000, 2)));
        if (!createDirectoryJunction(game + QStringLiteral("/assets"), far).ok()
            || !createDirectoryJunction(game + QStringLiteral("/data/back"), game).ok())
            QSKIP("Folder links cannot be created here.");

        auto files = ampr::openFolderGame(game, {});
        QVERIFY2(files.ok(), files.ok() ? "" : qPrintable(files.error().toLogString()));
        QVERIFY((*files)->find(QStringLiteral("assets/far.bin")) >= 0);
        QCOMPARE((*files)->find(QStringLiteral("data/back/eboot.bin")), -1);
        QCOMPARE((*files)->warnings().size(), 1);
        QVERIFY2((*files)->warnings().first().contains(QLatin1String("data/back")), qPrintable((*files)->warnings().first()));

        const QString out = m_root.filePath(QStringLiteral("linked-out/packed"));
        auto r = m_env->run(ampr::kPackJob, {{QStringLiteral("source"), game}, {QStringLiteral("output"), out}});
        QVERIFY2(r && r->state == JobState::Succeeded, qPrintable(describe(r)));
        QVERIFY2(r->outcome->warnings.join(u'\n').contains(QLatin1String("leads back into its own folder")),
                 qPrintable(r->outcome->warnings.join(u'\n')));
        auto packed = ampr::openFolderGame(out, {});
        QVERIFY(packed.ok());
        auto logical = ampr::logicalGame(*packed, {});
        QVERIFY(logical.ok());
        const int i = (*logical)->find(QStringLiteral("assets/far.bin"));
        QVERIFY2(i >= 0, "the files behind the junction must be in the packed game");
        QCOMPARE((*logical)->items()[size_t(i)].size, qint64(400000));
        // The links are removed before the temporary folder is (a junction is never followed when deleting).
        QVERIFY(removeDirectoryJunction(game + QStringLiteral("/assets")).ok());
        QVERIFY(removeDirectoryJunction(game + QStringLiteral("/data/back")).ok());
    }

    // A folder the user may not list is not an empty folder: every scan fails
    // and names it.
    void unreadableFolderFailsTheScan()
    {
        const QString game = m_root.filePath(QStringLiteral("denied/PPSA08888"));
        QVERIFY(fwtest::writeTextFile(game + QStringLiteral("/eboot.bin"), QByteArray("\x54\x14\xF5\xEE", 4) + QByteArray(100, 'E')));
        QVERIFY(fwtest::writeTextFile(game + QStringLiteral("/sce_sys/param.json"), R"({"titleId":"PPSA08888"})"));
        QVERIFY(fwtest::writeTextFile(game + QStringLiteral("/data/a.bin"), compressible(300000, 1)));
        QVERIFY(fwtest::writeTextFile(game + QStringLiteral("/locked/secret.bin"), compressible(300000, 2)));
        const QString locked = game + QStringLiteral("/locked");
        if (!fwtest::denyListing(locked, true))
            QSKIP("Access to a folder cannot be taken away here.");
        struct Restore {
            QString dir;
            ~Restore() { (void)fwtest::denyListing(dir, false); }
        } restore{locked};
        if (!QDir(locked).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty())
            QSKIP("This account can still list the folder (administrator or root).");

        pfs::PlanOptions po;
        auto plan = pfs::planFolder(game, po, {});
        QVERIFY(!plan.ok());
        QCOMPARE(plan.error().code, ErrorCode::PermissionDenied);
        QVERIFY2(plan.error().message.contains(QLatin1String("locked")), qPrintable(plan.error().toLogString()));

        auto files = ampr::openFolderGame(game, {});
        QVERIFY(!files.ok());
        QCOMPARE(files.error().code, ErrorCode::PermissionDenied);

        auto tree = integration::openFileTree(game, {});
        QVERIFY(!tree.ok());
        QCOMPARE(tree.error().code, ErrorCode::PermissionDenied);

        const QString out = m_root.filePath(QStringLiteral("denied-out"));
        QVERIFY(QDir().mkpath(out));
        auto pack = m_env->run(ampr::kPackJob, {{QStringLiteral("source"), game}, {QStringLiteral("output"), out + QStringLiteral("/packed")}});
        QVERIFY2(pack && pack->state == JobState::Failed, qPrintable(describe(pack)));
        auto image = m_env->run(QStringLiteral("image.pfs.build"), {{QStringLiteral("source"), game}, {QStringLiteral("output"), out + QStringLiteral("/g.ffpfs")}});
        QVERIFY2(image && image->state == JobState::Failed, qPrintable(describe(image)));
        QCOMPARE(listAll(out), QStringList());
    }

    // ---- zipped sources ----------------------------------------------------------------------

    void zippedSourcesKeepTheJobsPhases()
    {
        const QString zip = m_root.filePath(QStringLiteral("zips/PPSA01234.zip"));
        QVERIFY(QDir().mkpath(QFileInfo(zip).absolutePath()));
        QVERIFY(zipFolder(m_game, zip, QStringLiteral("PPSA01234/")));
        if (QTest::currentTestFailed())
            return;
        const QString out = m_root.filePath(QStringLiteral("zips/out"));
        QVERIFY(QDir().mkpath(out));
        // These stream from the ZIP since #37 was extended; a ZIP of a game
        // that is itself packed is still unpacked first, in a step of Preparing.
        const QString packedZip = m_root.filePath(QStringLiteral("zips/packed-game.zip"));
        {
            auto packed = m_env->runDirect(ampr::kPackJob, {{QStringLiteral("source"), m_game}, {QStringLiteral("output"), out + QStringLiteral("/packed-src")}});
            QVERIFY2(packed.ok(), packed.ok() ? "" : qPrintable(packed.error().toLogString()));
            QVERIFY(zipFolder(out + QStringLiteral("/packed-src"), packedZip, QStringLiteral("PPSA01234/")));
        }
        struct Case {
            QString kind;
            QJsonObject params;
            QStringList expected;
        };
        const std::vector<Case> cases = {
            {ampr::kPackJob, {{QStringLiteral("source"), zip}, {QStringLiteral("output"), out + QStringLiteral("/packed")}},
             {QStringLiteral("Preparing"), QStringLiteral("Packing"), QStringLiteral("Checking packs")}},
            {QStringLiteral("image.pfs.build"), {{QStringLiteral("source"), zip}, {QStringLiteral("output"), out + QStringLiteral("/plain.ffpfs")}},
             {QStringLiteral("Scanning"), QStringLiteral("Compressing and writing"), QStringLiteral("Verifying")}},
            {integration::kZstdBuildJob,
             {{QStringLiteral("format"), QStringLiteral("ffpfs")}, {QStringLiteral("source"), zip}, {QStringLiteral("output"), out + QStringLiteral("/zstd.ffpfs")}},
             {QStringLiteral("Preparing"), QStringLiteral("Packing"), QStringLiteral("Checking packs"), QStringLiteral("Scanning"),
              QStringLiteral("Compressing and writing"), QStringLiteral("Verifying")}},
            {integration::kZstdBuildJob,
             {{QStringLiteral("format"), QStringLiteral("ffpfs")}, {QStringLiteral("source"), packedZip},
              {QStringLiteral("output"), out + QStringLiteral("/repacked.ffpfs")}},
             {QStringLiteral("Unpacking ZIP"), QStringLiteral("Preparing"), QStringLiteral("Packing"), QStringLiteral("Checking packs"),
              QStringLiteral("Scanning"), QStringLiteral("Compressing and writing"), QStringLiteral("Verifying")}},
        };
        for (const Case& c : cases) {
            QStringList seen;
            int lastCount = 0;
            auto r = m_env->runDirect(c.kind, c.params, [&](const ProgressSnapshot& s) {
                if (seen.isEmpty() || seen.last() != s.phase)
                    seen << s.phase;
                lastCount = s.phaseCount;
            });
            QVERIFY2(r.ok(), r.ok() ? "" : qPrintable(c.kind + u' ' + r.error().toLogString()));
            const bool unpacks = c.expected.first() == QLatin1String("Unpacking ZIP");
            QCOMPARE(seen.contains(QStringLiteral("Unpacking ZIP")), unpacks);
            // The job may enter "Preparing"/"Scanning" before the ZIP is unpacked.
            while (!seen.isEmpty() && seen.first() != c.expected.first())
                seen.removeFirst();
            QCOMPARE(seen, c.expected);
            QCOMPARE(lastCount, int(c.expected.size()) - (unpacks ? 1 : 0));
        }
    }

    // ---- conversion ----------------------------------------------------------------------------

    // An existing output keeps its name and its bytes until the new image is
    // ready; a cancelled conversion leaves it exactly as it was.
    void convertNeverSetsTheOldImageAside()
    {
        const QString dir = m_root.filePath(QStringLiteral("convert"));
        QVERIFY(QDir().mkpath(dir));
        const QString exfat = dir + QStringLiteral("/game.exfat");
        auto built = m_env->run(QStringLiteral("image.exfat.build"), {{QStringLiteral("source"), m_game}, {QStringLiteral("output"), exfat}});
        QVERIFY2(built && built->state == JobState::Succeeded, qPrintable(describe(built)));
        const QStringList before = listAll(dir);

        struct Target {
            QString format, method;
        };
        for (const Target& t : {Target{QStringLiteral("ffpfsc"), QStringLiteral("direct")}, Target{QStringLiteral("ffpkg"), QStringLiteral("repack")},
                                Target{QStringLiteral("ffpfs"), QStringLiteral("repack")}}) {
            const QString out = dir + QStringLiteral("/out.") + t.format;
            QVERIFY(fwtest::writeTextFile(out, "the previous image"));
            const QJsonObject params{{QStringLiteral("image"), exfat}, {QStringLiteral("format"), t.format}, {QStringLiteral("output"), out},
                                     {QStringLiteral("method"), t.method}, {QStringLiteral("replaceExisting"), true}};
            // Without permission to replace it: refused.
            QJsonObject keep = params;
            keep.remove(QStringLiteral("replaceExisting"));
            QVERIFY(!m_env->runDirect(integration::kConvertJob, keep).ok());

            // Cancelled once work is under way.
            CancellationSource cancel;
            bool presentThroughout = true;
            auto stopped = m_env->runDirect(integration::kConvertJob, params, [&](const ProgressSnapshot& s) {
                presentThroughout = presentThroughout && fileBytes(out) == QByteArray("the previous image");
                if (s.done > 0)
                    cancel.cancel();
            }, cancel.token());
            QVERIFY2(!stopped.ok(), qPrintable(t.format));
            QVERIFY2(stopped.error().isCancelled(), qPrintable(stopped.error().toLogString()));
            QVERIFY2(presentThroughout, "the existing output must keep its name while the conversion runs");
            QCOMPARE(fileBytes(out), QByteArray("the previous image"));
            QCOMPARE(listAll(dir), sorted(QStringList(before) << QFileInfo(out).fileName())); // no .old, .fw-old or .part

            // Finished: replaced by the new image.
            auto done = m_env->runDirect(integration::kConvertJob, params);
            QVERIFY2(done.ok(), done.ok() ? "" : qPrintable(t.format + u' ' + done.error().toLogString()));
            QVERIFY(done->verification != Verification::Failed);
            QVERIFY(QFileInfo(out).size() > 1000);
            QCOMPARE(listAll(dir), sorted(QStringList(before) << QFileInfo(out).fileName()));
            QVERIFY(QFile::remove(out));
        }

        // A container converts back to the image it holds, over an existing file too.
        const QString box = dir + QStringLiteral("/box.ffpfsc");
        auto boxed = m_env->runDirect(integration::kConvertJob, {{QStringLiteral("image"), exfat}, {QStringLiteral("format"), QStringLiteral("ffpfsc")},
                                                               {QStringLiteral("output"), box}});
        QVERIFY2(boxed.ok(), boxed.ok() ? "" : qPrintable(boxed.error().toLogString()));
        const QString back = dir + QStringLiteral("/back.exfat");
        QVERIFY(fwtest::writeTextFile(back, "the previous image"));
        auto unboxed = m_env->runDirect(integration::kConvertJob, {{QStringLiteral("image"), box}, {QStringLiteral("format"), QStringLiteral("exfat")},
                                                                 {QStringLiteral("output"), back}, {QStringLiteral("replaceExisting"), true}});
        QVERIFY2(unboxed.ok(), unboxed.ok() ? "" : qPrintable(unboxed.error().toLogString()));
        QCOMPARE(fileBytes(back), fileBytes(exfat));
        QCOMPARE(listAll(dir), sorted(QStringList(before) << QStringLiteral("back.exfat") << QStringLiteral("box.ffpfsc")));
    }

    // Jobs that run other jobs: the bar runs once from start to end (it never
    // falls back to start a child's bar again, never stands full while a
    // child still works) and the stages are the job's own. A conversion shows
    // each child as one stage (the child's stage leads the current item); the
    // zstd build enters the image build's stages, steps included, in turn.
    void compositeJobsRunTheirBarOnce()
    {
        const QString dir = m_root.filePath(QStringLiteral("composite"));
        QVERIFY(QDir().mkpath(dir));
        const QString exfat = dir + QStringLiteral("/game.exfat");
        auto built = m_env->run(QStringLiteral("image.exfat.build"), {{QStringLiteral("source"), m_game}, {QStringLiteral("output"), exfat}});
        QVERIFY2(built && built->state == JobState::Succeeded, qPrintable(describe(built)));
        struct Case {
            QString what, kind;
            QJsonObject params;
            QStringList stages;   // the stages the job shows (empty: not checked)
            double buildingAt;    // the bar when Building begins (-1: not checked)
            bool perFile = false; // pfs.compressFiles
        };
        const auto restore = qScopeGuard([&] { (void)m_env->store->setValue(pfs::keys::kCompressFiles, false); });
        const QString box = dir + QStringLiteral("/box.ffpfsc");
        const std::vector<Case> cases = {
            {QStringLiteral("repack"), integration::kConvertJob,
             {{QStringLiteral("image"), exfat}, {QStringLiteral("format"), QStringLiteral("ffpkg")}, {QStringLiteral("output"), dir + QStringLiteral("/r.ffpkg")}},
             {QStringLiteral("Scanning"), QStringLiteral("Writing image"), QStringLiteral("Verifying")}, -1},
            {QStringLiteral("direct"), integration::kConvertJob,
             {{QStringLiteral("image"), exfat}, {QStringLiteral("format"), QStringLiteral("ffpfsc")}, {QStringLiteral("output"), box}},
             {QStringLiteral("Scanning"), QStringLiteral("Packing"), QStringLiteral("Verifying")}, -1},
            {QStringLiteral("container back"), integration::kConvertJob,
             {{QStringLiteral("image"), box}, {QStringLiteral("format"), QStringLiteral("exfat")}, {QStringLiteral("output"), dir + QStringLiteral("/back.exfat")}},
             {QStringLiteral("Extracting"), QStringLiteral("Verifying")}, -1},
            {QStringLiteral("container repacked"), integration::kConvertJob,
             {{QStringLiteral("image"), box}, {QStringLiteral("format"), QStringLiteral("ffpkg")}, {QStringLiteral("output"), dir + QStringLiteral("/c.ffpkg")}},
             {QStringLiteral("Scanning"), QStringLiteral("Writing image"), QStringLiteral("Verifying")}, -1},
            // Files compressed one by one cannot be written as they are read: unpacked first.
            {QStringLiteral("unpacked first"), integration::kConvertJob,
             {{QStringLiteral("image"), exfat}, {QStringLiteral("format"), QStringLiteral("ffpfs")}, {QStringLiteral("output"), dir + QStringLiteral("/u.ffpfs")}},
             {QStringLiteral("Extracting"), QStringLiteral("Building")}, 0.5, true},
            {QStringLiteral("container unpacked first"), integration::kConvertJob,
             {{QStringLiteral("image"), box}, {QStringLiteral("format"), QStringLiteral("ffpfs")}, {QStringLiteral("output"), dir + QStringLiteral("/v.ffpfs")}},
             {QStringLiteral("Extracting"), QStringLiteral("Building")}, 0.5, true},
            {QStringLiteral("zstd exFAT"), integration::kZstdBuildJob,
             {{QStringLiteral("format"), QStringLiteral("exfat")}, {QStringLiteral("source"), m_game}, {QStringLiteral("output"), dir + QStringLiteral("/z.exfat")}},
             {}, -1},
            {QStringLiteral("zstd FFPKG"), integration::kZstdBuildJob,
             {{QStringLiteral("format"), QStringLiteral("ffpkg")}, {QStringLiteral("source"), m_game}, {QStringLiteral("output"), dir + QStringLiteral("/z.ffpkg")}},
             {}, -1},
        };
        for (const Case& c : cases) {
            QVERIFY(m_env->store->setValue(pfs::keys::kCompressFiles, c.perFile).ok());
            fwtest::ProgressAudit audit;
            auto r = m_env->runDirect(c.kind, c.params, {}, {}, &audit);
            QVERIFY2(r.ok(), r.ok() ? "" : qPrintable(c.what + u' ' + r.error().toLogString()));
            QVERIFY2(r->verification != Verification::Failed, qPrintable(c.what + u' ' + r->verificationDetail));
            QVERIFY2(audit.problems().isEmpty(), qPrintable(c.what + QStringLiteral(": ") + audit.problems().join(u'\n')));
            const auto seen = audit.seen();
            QVERIFY(!seen.empty());
            if (!c.stages.isEmpty())
                for (const ProgressSnapshot& s : seen) {
                    if (c.perFile && s.phaseNames.first() == QLatin1String("Scanning"))
                        continue; // declared before the image was looked at
                    QVERIFY2(s.phaseNames == c.stages, qPrintable(c.what + QStringLiteral(": ") + s.phaseNames.join(QStringLiteral(", "))));
                }
            if (c.buildingAt >= 0) {
                const double at = audit.fractionWhen([](const ProgressSnapshot& s) { return s.phaseIndex == 1; });
                QVERIFY2(std::abs(at - c.buildingAt) < 0.02, qPrintable(c.what + u' ' + QString::number(at)));
            }
            if (c.kind == integration::kConvertJob && c.what != QLatin1String("direct")) {
                // A child shown as one stage shows its own counts there (bytes,
                // files), never the stage's units ("537 of 1,000"); a new name in
                // Saving has nothing to count ("0 of 1").
                bool bytesShown = false;
                for (const ProgressSnapshot& s : seen) {
                    QVERIFY2(s.unitIsBytes || s.total == 0 || (s.total != 1000 && (s.total != 1 || s.phase != QLatin1String("Saving"))),
                             qPrintable(c.what + QStringLiteral(": %1 · %2 of %3 units").arg(s.phase).arg(s.done).arg(s.total)));
                    bytesShown = bytesShown || (s.phaseIndex == 1 && s.phase == QLatin1String("Building") && s.unitIsBytes && s.total > 0);
                }
                if (c.stages.contains(QStringLiteral("Building")))
                    QVERIFY2(bytesShown, qPrintable(c.what + QStringLiteral(": the build's bytes were never shown")));
            }
            if (c.kind == integration::kZstdBuildJob) {
                // The image build's files done are the zstd job's too, not "0 of N files".
                QVERIFY2(std::any_of(seen.begin(), seen.end(), [](const ProgressSnapshot& s) {
                             return s.phaseIndex >= 3 && s.filesTotal > 0 && s.filesDone > 0;
                         }),
                         qPrintable(c.what + QStringLiteral(": no files done were shown")));
            }
            if (c.kind == integration::kZstdBuildJob && c.params.value(QStringLiteral("format")).toString() == u"ffpkg") {
                // The FFPKG build's structure check, a step of its Verifying, is the zstd job's step too.
                const double checking = audit.fractionWhen([](const ProgressSnapshot& s) { return s.phase == QLatin1String("Checking structure"); });
                QVERIFY2(checking > 0.5 && checking < 0.95, qPrintable(QString::number(checking)));
            }
        }
    }

    // With verification turned off the zstd build's bar still runs to the end:
    // the image build's Verifying, which does not run, takes no share (the
    // shares are declared for the job's settings, as the queue declares them).
    void zstdBuildWithVerificationOffRunsToTheEnd()
    {
        const QString dir = m_root.filePath(QStringLiteral("zstd-noverify"));
        QVERIFY(QDir().mkpath(dir));
        const QString exfat = dir + QStringLiteral("/game.exfat");
        auto built = m_env->run(QStringLiteral("image.exfat.build"), {{QStringLiteral("source"), m_game}, {QStringLiteral("output"), exfat}});
        QVERIFY2(built && built->state == JobState::Succeeded, qPrintable(describe(built)));
        const QVariant before = m_env->store->value(general::keys::kVerifyAfterBuild);
        QVERIFY(m_env->store->setValue(general::keys::kVerifyAfterBuild, false).ok());
        const auto restore = qScopeGuard([&] { (void)m_env->store->setValue(general::keys::kVerifyAfterBuild, before); });
        struct Case {
            QString kind;
            QJsonObject params;
        };
        std::vector<Case> cases;
        for (const QString format : {QStringLiteral("exfat"), QStringLiteral("ffpkg"), QStringLiteral("ffpfs"), QStringLiteral("ffpfsc")})
            cases.push_back({integration::kZstdBuildJob, {{QStringLiteral("format"), format}, {QStringLiteral("source"), m_game},
                                                          {QStringLiteral("output"), dir + QStringLiteral("/z.") + format}}});
        // A repack conversion's build (the PFS one has no Verifying then either).
        for (const QString format : {QStringLiteral("ffpfs"), QStringLiteral("ffpfsc")})
            cases.push_back({integration::kConvertJob, {{QStringLiteral("image"), exfat}, {QStringLiteral("format"), format},
                                                        {QStringLiteral("method"), QStringLiteral("repack")},
                                                        {QStringLiteral("output"), dir + QStringLiteral("/c.") + format}}});
        for (const Case& c : cases) {
            const QString what = c.kind + u' ' + c.params.value(QStringLiteral("format")).toString();
            fwtest::ProgressAudit audit;
            auto r = m_env->runDirect(c.kind, c.params, {}, {}, &audit);
            QVERIFY2(r.ok(), r.ok() ? "" : qPrintable(what + u' ' + r.error().toLogString()));
            QCOMPARE(r->verification, Verification::Skipped);
            QVERIFY2(audit.problems().isEmpty(), qPrintable(what + QStringLiteral(": ") + audit.problems().join(u'\n')));
        }
    }

    // A zipped dump is packed straight from the ZIP (#37): Packing starts
    // after Preparing's 2 %. A ZIP of a game that is itself packed is
    // unpacked in Preparing first: that gets a share of the bar like the image
    // builds give it, not 1 % of it (which also made the job's time left about
    // a hundred times too long).
    void zstdBuildFromAZipGivesTheUnpackingItsShare()
    {
        const QString dir = m_root.filePath(QStringLiteral("zstd-zip"));
        const QString zip = dir + QStringLiteral("/PPSA01234.zip");
        QVERIFY(QDir().mkpath(dir));
        QVERIFY(zipFolder(m_game, zip, QStringLiteral("PPSA01234/")));
        const auto packingStarts = [&](const QString& source, const QString& output) -> double {
            fwtest::ProgressAudit audit;
            auto r = m_env->runDirect(integration::kZstdBuildJob,
                                      {{QStringLiteral("format"), QStringLiteral("exfat")}, {QStringLiteral("source"), source},
                                       {QStringLiteral("output"), output}},
                                      {}, {}, &audit);
            if (!r.ok() || !audit.problems().isEmpty()) {
                qWarning("%s", qPrintable(r.ok() ? audit.problems().join(u'\n') : r.error().toLogString()));
                return -1;
            }
            return audit.fractionWhen([](const ProgressSnapshot& s) { return s.phase == QLatin1String("Packing"); });
        };
        const double streamed = packingStarts(zip, dir + QStringLiteral("/z.exfat"));
        QVERIFY2(streamed >= 0.0 && streamed < 0.05, qPrintable(QString::number(streamed)));
        auto packed = m_env->runDirect(ampr::kPackJob, {{QStringLiteral("source"), m_game}, {QStringLiteral("output"), dir + QStringLiteral("/packed")}});
        QVERIFY2(packed.ok(), packed.ok() ? "" : qPrintable(packed.error().toLogString()));
        const QString packedZip = dir + QStringLiteral("/packed-game.zip");
        QVERIFY(zipFolder(dir + QStringLiteral("/packed"), packedZip, QStringLiteral("PPSA01234/")));
        const double unpacked = packingStarts(packedZip, dir + QStringLiteral("/repacked.exfat"));
        QVERIFY2(unpacked >= 0.25 && unpacked < 0.5, qPrintable(QString::number(unpacked)));
    }

    // With "Check the packs" off the pack job's bar runs to the end: Checking
    // packs, which does not run, takes no share.
    void packWithoutCheckingRunsToTheEnd()
    {
        const QString dir = m_root.filePath(QStringLiteral("pack-nocheck"));
        QVERIFY(QDir().mkpath(dir));
        fwtest::ProgressAudit audit;
        auto r = m_env->runDirect(ampr::kPackJob,
                                  {{QStringLiteral("source"), m_game}, {QStringLiteral("output"), dir + QStringLiteral("/packed")},
                                   {QStringLiteral("verifyPacks"), false}},
                                  {}, {}, &audit);
        QVERIFY2(r.ok(), r.ok() ? "" : qPrintable(r.error().toLogString()));
        QCOMPARE(r->verification, Verification::NotRun);
        QVERIFY2(audit.problems().isEmpty(), qPrintable(audit.problems().join(u'\n')));
        QVERIFY(audit.fractionWhen([](const ProgressSnapshot& s) { return s.phase == QLatin1String("Checking packs"); }) < 0.0);
    }

    // A conversion that unpacks the image a container holds never takes a
    // file of the user's called "<output>.part" for its own. What an
    // interrupted run left is its own and goes: its working file, and that of
    // the copy into it from another drive ("<output>.fw.part.fw.part"), which
    // must not be counted as used space nor be left behind.
    void containerBackLeavesTheUsersPartFile()
    {
        const QString dir = m_root.filePath(QStringLiteral("container-part"));
        QVERIFY(QDir().mkpath(dir));
        const QString exfat = dir + QStringLiteral("/g.exfat");
        auto built = m_env->run(QStringLiteral("image.exfat.build"), {{QStringLiteral("source"), m_game}, {QStringLiteral("output"), exfat}});
        QVERIFY2(built && built->state == JobState::Succeeded, qPrintable(describe(built)));
        const QString box = dir + QStringLiteral("/g.ffpfsc");
        auto boxed = m_env->runDirect(integration::kConvertJob, {{QStringLiteral("image"), exfat}, {QStringLiteral("format"), QStringLiteral("ffpfsc")},
                                                               {QStringLiteral("output"), box}});
        QVERIFY2(boxed.ok(), boxed.ok() ? "" : qPrintable(boxed.error().toLogString()));
        const QString back = dir + QStringLiteral("/back.exfat");
        QVERIFY(fwtest::writeTextFile(back + QStringLiteral(".part"), "mine"));
        const QString working = PartFile::partPathFor(back), copying = PartFile::partPathFor(working);
        QVERIFY(fwtest::writeTextFile(working, "left by a crash"));
        QVERIFY(fwtest::writeTextFile(copying, "left by a crash while copying"));
        auto r = m_env->runDirect(integration::kConvertJob, {{QStringLiteral("image"), box}, {QStringLiteral("format"), QStringLiteral("exfat")},
                                                           {QStringLiteral("output"), back}});
        QVERIFY2(r.ok(), r.ok() ? "" : qPrintable(r.error().toLogString()));
        QCOMPARE(r->verification, Verification::Passed);
        QCOMPARE(fileBytes(back), fileBytes(exfat));
        QCOMPARE(fileBytes(back + QStringLiteral(".part")), QByteArray("mine"));
        QVERIFY(!QFileInfo::exists(working));
        QVERIFY(!QFileInfo::exists(copying));
    }

    // Files whose entries are damaged are not in an image's list, and an image
    // whose edit was interrupted is neither the old one nor the new: nothing is
    // made of either, instead of a new image without the missing files.
    void damagedAndHalfEditedImagesAreNoSource()
    {
        const QString dir = m_root.filePath(QStringLiteral("nosource"));
        QVERIFY(QDir().mkpath(dir));
        const QString good = dir + QStringLiteral("/good.exfat");
        auto built = m_env->runDirect(QStringLiteral("image.exfat.build"), {{QStringLiteral("source"), m_game}, {QStringLiteral("output"), good}});
        QVERIFY2(built.ok(), built.ok() ? "" : qPrintable(built.error().toLogString()));
        const auto refusedEverywhere = [&](const QString& image, const QString& words) {
            const std::vector<std::pair<QString, QJsonObject>> jobs = {
                {integration::kGameExtractJob, {{QStringLiteral("source"), image}, {QStringLiteral("output"), dir + QStringLiteral("/out")}}},
                {integration::kConvertJob, {{QStringLiteral("image"), image}, {QStringLiteral("format"), QStringLiteral("ffpkg")},
                                            {QStringLiteral("output"), dir + QStringLiteral("/out.ffpkg")}}},
            };
            for (const auto& [kind, params] : jobs) {
                auto r = m_env->runDirect(kind, params);
                if (r.ok() || r.error().code != ErrorCode::CorruptData || !r.error().message.contains(words)) {
                    qWarning() << kind << (r.ok() ? r->summary : r.error().toLogString());
                    return false;
                }
            }
            return listAll(dir).filter(QStringLiteral("out")).isEmpty();
        };

        const QString damaged = dir + QStringLiteral("/damaged.exfat");
        QVERIFY(QFile::copy(good, damaged));
        qint64 at = -1;
        {
            auto reader = exfat::ExfatReader::open(good);
            QVERIFY(reader.ok());
            auto tree = reader.value()->readTree(CancellationToken(), true);
            QVERIFY(tree.ok());
            const int i = tree->find(QStringLiteral("data/level1.bin"));
            QVERIFY(i > 0);
            at = tree->entries[size_t(i)].entryOffset;
        }
        {
            QFile f(damaged);
            QVERIFY(f.open(QIODevice::ReadWrite) && f.seek(at + 40) && f.write("\xFF\xFF\xFF\xFF", 4) == 4);
        }
        QVERIFY(refusedEverywhere(damaged, QStringLiteral("damaged")));

        // The whole list of a folder wiped: the folder looks empty and nothing
        // in the tree is wrong. Only the clusters of its files tell. A game or
        // an image made from it would lack them and verify all the same.
        const QString wiped = dir + QStringLiteral("/wiped.exfat");
        QVERIFY(QFile::copy(good, wiped));
        {
            auto reader = exfat::ExfatReader::open(good);
            QVERIFY(reader.ok());
            auto tree = reader.value()->readTree(CancellationToken(), true);
            QVERIFY(tree.ok());
            const int i = tree->find(QStringLiteral("data"));
            QVERIFY(i > 0 && tree->entries[size_t(i)].isDir);
            const qint64 list = reader.value()->geometry().clusterOffset(tree->entries[size_t(i)].firstCluster);
            QFile f(wiped);
            const QByteArray zeros(reader.value()->geometry().clusterBytes(), '\0');
            QVERIFY(f.open(QIODevice::ReadWrite) && f.seek(list) && f.write(zeros) == zeros.size());
        }
        QVERIFY(refusedEverywhere(wiped, QStringLiteral("belong to no file")));
        // Inside a container that image is as it was put in: a conversion says
        // so and goes on, the same on the short way (read through the
        // container) and on the long one (unpacked first, which a build
        // setting decides), not converted by one and refused by the other.
        {
            const QString boxedWiped = dir + QStringLiteral("/boxed-wiped.ffpfsc");
            auto boxed = m_env->runDirect(QStringLiteral("image.pfs.build"), {{QStringLiteral("source"), wiped},
                                                                             {QStringLiteral("output"), boxedWiped},
                                                                             {QStringLiteral("format"), QStringLiteral("ffpfsc")}});
            QVERIFY2(boxed.ok(), boxed.ok() ? "" : qPrintable(boxed.error().toLogString()));
            for (const bool unpackFirst : {false, true}) {
                QVERIFY(m_env->store->setValue(pfs::keys::kCompressFiles, unpackFirst).ok());
                const auto restore = qScopeGuard([&] { (void)m_env->store->setValue(pfs::keys::kCompressFiles, false); });
                const QString made = dir + (unpackFirst ? QStringLiteral("/w-long.ffpfs") : QStringLiteral("/w-short.ffpfs"));
                auto r = m_env->runDirect(integration::kConvertJob, {{QStringLiteral("image"), boxedWiped}, {QStringLiteral("format"), QStringLiteral("ffpfs")},
                                                                    {QStringLiteral("output"), made}});
                QVERIFY2(r.ok(), r.ok() ? "" : qPrintable(r.error().toLogString()));
                QVERIFY2(r->warnings.join(u'\n').contains(QStringLiteral("belong to no file")), qPrintable(r->warnings.join(u'\n')));
                QVERIFY(QFile::remove(made));
            }
        }

        // A container around one image, cut short (a copy that was interrupted):
        // the image inside reads as zeros behind the cut.
        const QString boxedGood = dir + QStringLiteral("/boxed.ffpfs");
        auto box = m_env->runDirect(QStringLiteral("image.pfs.build"), {{QStringLiteral("source"), good},
                                                                       {QStringLiteral("output"), boxedGood},
                                                                       {QStringLiteral("format"), QStringLiteral("ffpfs")}});
        QVERIFY2(box.ok(), box.ok() ? "" : qPrintable(box.error().toLogString()));
        const QString cut = dir + QStringLiteral("/cut.ffpfs");
        QVERIFY(QFile::copy(boxedGood, cut));
        QVERIFY(QFile::resize(cut, QFileInfo(cut).size() * 2 / 3));
        {
            auto tree = integration::openFileTree(cut, CancellationToken());
            if (tree.ok()) // refused when opened is as good
                QVERIFY2(!tree.value()->requireIntact().ok(), "a cut-off container around an image counts as intact");
        }
        QVERIFY(refusedEverywhere(cut, QStringLiteral("cut off")));
        // The game's files in a plain PFS image, cut the same way: its own
        // extraction saves what is left and says so, a conversion must not
        // build a "verified" image from that.
        const QString plain = dir + QStringLiteral("/plain.ffpfs"), plainCut = dir + QStringLiteral("/plain-cut.ffpfs");
        auto folderImage = m_env->runDirect(QStringLiteral("image.pfs.build"), {{QStringLiteral("source"), m_game},
                                                                               {QStringLiteral("output"), plain},
                                                                               {QStringLiteral("format"), QStringLiteral("ffpfs")}});
        QVERIFY2(folderImage.ok(), folderImage.ok() ? "" : qPrintable(folderImage.error().toLogString()));
        QVERIFY(QFile::copy(plain, plainCut));
        QVERIFY(QFile::resize(plainCut, QFileInfo(plainCut).size() * 2 / 3));
        QVERIFY(refusedEverywhere(plainCut, QStringLiteral("cut off")));

        const QString half = dir + QStringLiteral("/half.exfat");
        QVERIFY(QFile::copy(good, half));
        QVERIFY(fwtest::writeTextFile(half + QStringLiteral(".edit-journal"), "a journal waiting to be applied"));
        const QString words = QStringLiteral("was interrupted");
        auto extracted = m_env->runDirect(integration::kGameExtractJob, {{QStringLiteral("source"), half}, {QStringLiteral("output"), dir + QStringLiteral("/out")}});
        QVERIFY(!extracted.ok());
        QVERIFY2(extracted.error().message.contains(words), qPrintable(extracted.error().toLogString()));
        // As a file inside a container (the direct conversion), too.
        auto boxed = m_env->runDirect(integration::kConvertJob, {{QStringLiteral("image"), half}, {QStringLiteral("format"), QStringLiteral("ffpfsc")},
                                                                {QStringLiteral("output"), dir + QStringLiteral("/out.ffpfsc")}});
        QVERIFY(!boxed.ok());
        QVERIFY2(boxed.error().message.contains(words), qPrintable(boxed.error().toLogString()));
        QVERIFY(listAll(dir).filter(QStringLiteral("out")).isEmpty());
    }

    // GitHub #97 for the jobs of this module: a cancel while finished work is
    // verified keeps it as with verification turned off, and the job still
    // ends with an outcome that says it is not verified. A conversion that is
    // cancelled while its first half (the extraction) is checked is cancelled:
    // its image is not made yet, and an existing output stays as it was.
    void cancelDuringVerificationKeepsFinishedWork()
    {
        const QString dir = m_root.filePath(QStringLiteral("vcancel"));
        QVERIFY(QDir().mkpath(dir));
        const auto cancelAt = [](CancellationSource& cancel, bool& cancelled, const std::function<bool(const ProgressSnapshot&)>& when) {
            return [&cancel, &cancelled, when](const ProgressSnapshot& s) {
                if (!cancelled && when(s)) {
                    cancelled = true;
                    cancel.cancel();
                }
            };
        };

        // game.extract
        {
            const QString out = dir + QStringLiteral("/extracted");
            CancellationSource cancel;
            bool cancelled = false;
            auto r = m_env->runDirect(integration::kGameExtractJob, {{QStringLiteral("source"), m_game}, {QStringLiteral("output"), out}},
                                      cancelAt(cancel, cancelled, [](const ProgressSnapshot& s) { return s.phaseIndex == 2; }), cancel.token());
            QVERIFY(cancelled);
            QVERIFY2(r.ok(), r.ok() ? "" : qPrintable(r.error().toLogString()));
            QCOMPARE(r->verification, Verification::Skipped);
            QVERIFY2(r->verificationDetail.contains(QStringLiteral("cancelled")), qPrintable(r->verificationDetail));
            QCOMPARE(r->outputs, QStringList{out});
            QCOMPARE(fileBytes(out + QStringLiteral("/data/level1.bin")), fileBytes(m_game + QStringLiteral("/data/level1.bin")));
            QVERIFY(!QFileInfo::exists(out + QStringLiteral(".part")));
            QVERIFY(!QFileInfo::exists(out + QStringLiteral(".part.extracting")));
        }
        // game.extract, a difference found while the cancel is pending: it
        // still fails, and the wrong files are not kept as the output.
        {
            const QString out = dir + QStringLiteral("/extracted-wrong");
            CancellationSource cancel;
            bool cancelled = false;
            auto r = m_env->runDirect(integration::kGameExtractJob, {{QStringLiteral("source"), m_game}, {QStringLiteral("output"), out}},
                                      [&](const ProgressSnapshot& s) {
                                          if (cancelled || s.phaseIndex != 2)
                                              return;
                                          cancelled = true;
                                          // Every extracted file is cut short: the first one compared differs.
                                          QDirIterator it(out + QStringLiteral(".part"), QDir::Files, QDirIterator::Subdirectories);
                                          while (it.hasNext())
                                              (void)QFile::resize(it.next(), 1);
                                          cancel.cancel();
                                      },
                                      cancel.token());
            QVERIFY(cancelled);
            QVERIFY(!r.ok());
            QCOMPARE(r.error().code, ErrorCode::VerificationFailed);
            QVERIFY(!QFileInfo::exists(out));
            QVERIFY(!QFileInfo::exists(out + QStringLiteral(".part")));
            QVERIFY(!QFileInfo::exists(out + QStringLiteral(".part.extracting")));
        }

        const QString exfat = dir + QStringLiteral("/game.exfat");
        auto built = m_env->run(QStringLiteral("image.exfat.build"), {{QStringLiteral("source"), m_game}, {QStringLiteral("output"), exfat}});
        QVERIFY2(built && built->state == JobState::Succeeded, qPrintable(describe(built)));
        const QByteArray previous("the previous image");

        // A conversion that unpacks first shows each child as one stage of
        // its own (Extracting, Building); the child's own stage leads the
        // current item. So does the check of an image a container held.
        const auto childStage = [](const ProgressSnapshot& s, int stage, QLatin1String childStage) {
            return s.phaseIndex == stage && s.currentItem.startsWith(childStage);
        };

        // Unpacked first (files compressed one by one), cancelled while the extraction is checked: cancelled.
        {
            QVERIFY(m_env->store->setValue(pfs::keys::kCompressFiles, true).ok());
            const auto restore = qScopeGuard([&] { (void)m_env->store->setValue(pfs::keys::kCompressFiles, false); });
            const QString out = dir + QStringLiteral("/half.ffpfs");
            QVERIFY(fwtest::writeTextFile(out, previous));
            CancellationSource cancel;
            bool cancelled = false;
            auto r = m_env->runDirect(integration::kConvertJob,
                                      {{QStringLiteral("image"), exfat}, {QStringLiteral("format"), QStringLiteral("ffpfs")}, {QStringLiteral("output"), out},
                                       {QStringLiteral("method"), QStringLiteral("repack")}, {QStringLiteral("replaceExisting"), true}},
                                      cancelAt(cancel, cancelled, [&](const ProgressSnapshot& s) { return childStage(s, 0, QLatin1String("Verifying")); }),
                                      cancel.token());
            QVERIFY(cancelled);
            QVERIFY(!r.ok());
            QVERIFY2(r.error().isCancelled(), qPrintable(r.error().toLogString()));
            QCOMPARE(fileBytes(out), previous);
            QVERIFY(!QFileInfo::exists(PartFile::partPathFor(out)));
        }

        // Repack, cancelled while the new image is verified: saved, not verified.
        {
            const QString out = dir + QStringLiteral("/converted.ffpkg");
            QVERIFY(fwtest::writeTextFile(out, previous));
            CancellationSource cancel;
            bool cancelled = false;
            auto r = m_env->runDirect(integration::kConvertJob,
                                      {{QStringLiteral("image"), exfat}, {QStringLiteral("format"), QStringLiteral("ffpkg")}, {QStringLiteral("output"), out},
                                       {QStringLiteral("method"), QStringLiteral("repack")}, {QStringLiteral("replaceExisting"), true}},
                                      cancelAt(cancel, cancelled, [&](const ProgressSnapshot& s) { return s.phase == QLatin1String("Verifying"); }),
                                      cancel.token());
            QVERIFY(cancelled);
            QVERIFY2(r.ok(), r.ok() ? "" : qPrintable(r.error().toLogString()));
            QCOMPARE(r->verification, Verification::Skipped);
            QVERIFY2(r->verificationDetail.contains(QStringLiteral("cancelled")), qPrintable(r->verificationDetail));
            QCOMPARE(r->outputs, QStringList{out});
            QVERIFY(!QFileInfo::exists(PartFile::partPathFor(out)));
            auto check = m_env->runDirect(QStringLiteral("image.ffpkg.verify"), {{QStringLiteral("image"), out}, {QStringLiteral("source"), m_game}});
            QVERIFY2(check.ok() && check->verification == Verification::Passed,
                     check.ok() ? qPrintable(check->verificationDetail) : qPrintable(check.error().toLogString()));
        }

        // A container back to the image it holds, cancelled while that is checked: saved, not verified.
        {
            const QString box = dir + QStringLiteral("/box.ffpfsc");
            auto boxed = m_env->runDirect(integration::kConvertJob, {{QStringLiteral("image"), exfat}, {QStringLiteral("format"), QStringLiteral("ffpfsc")},
                                                                   {QStringLiteral("output"), box}});
            QVERIFY2(boxed.ok(), boxed.ok() ? "" : qPrintable(boxed.error().toLogString()));
            const QString back = dir + QStringLiteral("/back.exfat");
            QVERIFY(fwtest::writeTextFile(back, previous));
            CancellationSource cancel;
            bool cancelled = false;
            auto r = m_env->runDirect(integration::kConvertJob,
                                      {{QStringLiteral("image"), box}, {QStringLiteral("format"), QStringLiteral("exfat")}, {QStringLiteral("output"), back},
                                       {QStringLiteral("replaceExisting"), true}},
                                      // The check's first stage, in the conversion's Verifying (its second stage here).
                                      cancelAt(cancel, cancelled, [&](const ProgressSnapshot& s) { return childStage(s, 1, QLatin1String("Reading image")); }),
                                      cancel.token());
            QVERIFY(cancelled);
            QVERIFY2(r.ok(), r.ok() ? "" : qPrintable(r.error().toLogString()));
            QCOMPARE(r->verification, Verification::Skipped);
            QCOMPARE(fileBytes(back), fileBytes(exfat));
            QVERIFY(!QFileInfo::exists(PartFile::partPathFor(back)));

            // Cancelled while it is written next to the output (before its
            // check began): cancelled, and the existing output stays as it was.
            QVERIFY(fwtest::writeTextFile(back, previous));
            CancellationSource early;
            bool saving = false;
            auto stopped = m_env->runDirect(integration::kConvertJob,
                                            {{QStringLiteral("image"), box}, {QStringLiteral("format"), QStringLiteral("exfat")},
                                             {QStringLiteral("output"), back}, {QStringLiteral("replaceExisting"), true}},
                                            cancelAt(early, saving, [](const ProgressSnapshot& s) { return s.phase == QLatin1String("Extracting"); }),
                                            early.token());
            QVERIFY(saving);
            QVERIFY(!stopped.ok());
            QVERIFY2(stopped.error().isCancelled(), qPrintable(stopped.error().toLogString()));
            QCOMPARE(fileBytes(back), previous);
            QVERIFY(!QFileInfo::exists(PartFile::partPathFor(back)));
        }
    }

    // ampr.pack cancelled while the written packs are checked: the packed
    // folder is kept as with the check turned off, and not called verified.
    void packCancelledWhileThePacksAreCheckedKeepsTheFolder()
    {
        const QString out = m_root.filePath(QStringLiteral("pack-vcancel/packed"));
        CancellationSource cancel;
        std::atomic<bool> cancelled{false};
        auto r = m_env->runDirect(ampr::kPackJob, {{QStringLiteral("source"), m_game}, {QStringLiteral("output"), out}},
                                  [&](const ProgressSnapshot& s) {
                                      if (s.phase == u"Checking packs" && !cancelled.exchange(true))
                                          cancel.cancel();
                                  },
                                  cancel.token());
        QVERIFY(cancelled);
        QVERIFY2(r.ok(), r.ok() ? "" : qPrintable(r.error().toLogString()));
        QCOMPARE(r->verification, Verification::Skipped);
        QVERIFY2(r->verificationDetail.contains(QStringLiteral("cancelled")), qPrintable(r->verificationDetail));
        QVERIFY(r->details.value(QStringLiteral("verificationCancelled")).toBool());
        QCOMPARE(r->outputs, QStringList{out});
        QVERIFY(QFile::exists(out + QStringLiteral("/ampr_zstd.index")));
        QVERIFY(QFile::exists(out + QStringLiteral("/ampr_emu.index")));
        QVERIFY(!QFileInfo::exists(out + QStringLiteral(".part")));
        QVERIFY(!QFileInfo::exists(out + QStringLiteral(".part.writing")));
        // Unpacked again, it is the game.
        const QString back = m_root.filePath(QStringLiteral("pack-vcancel/unpacked"));
        auto u = m_env->runDirect(ampr::kUnpackJob, {{QStringLiteral("source"), out}, {QStringLiteral("output"), back}});
        QVERIFY2(u.ok(), u.ok() ? "" : qPrintable(u.error().toLogString()));
        QCOMPARE(fileBytes(back + QStringLiteral("/data/level1.bin")), fileBytes(m_game + QStringLiteral("/data/level1.bin")));
    }

    // The chosen (empty) folder cannot be replaced because a program has it
    // open: the extracted, verified files are kept under "<folder>.new"
    // instead of being deleted with the staged folder.
    void extractedGameIsKeptWhenTheFolderCannotBeUsed()
    {
#ifndef Q_OS_WIN
        QSKIP("A folder in use can be removed on this platform.");
#endif
        const QString dest = m_root.filePath(QStringLiteral("held-game"));
        QVERIFY(QDir().mkpath(dest));
        const QString before = QDir::currentPath();
        QVERIFY(QDir::setCurrent(dest)); // the current folder of a process cannot be removed
        auto r = m_env->runDirect(integration::kGameExtractJob, {{QStringLiteral("source"), m_game}, {QStringLiteral("output"), dest}});
        QVERIFY(QDir::setCurrent(before));
        QVERIFY(!r.ok());
        const QString kept = dest + QStringLiteral(".new");
        QVERIFY2(r.error().message.contains(QStringLiteral("extracted and verified")), qPrintable(r.error().toLogString()));
        QVERIFY2(r.error().message.contains(QDir::toNativeSeparators(kept)), qPrintable(r.error().toLogString()));
        QCOMPARE(fileBytes(kept + QStringLiteral("/data/level1.bin")), fileBytes(m_game + QStringLiteral("/data/level1.bin")));
        QVERIFY(!QFileInfo::exists(dest + QStringLiteral(".part")));
        QVERIFY(!QFileInfo::exists(dest + QStringLiteral(".part.extracting")));
        QVERIFY(QDir(dest).isEmpty());
    }

    // The queue does not retry a failure that kept the finished files: a
    // retry would only extract (and verify) it all again into another copy.
    void aFailureThatKeptTheFilesIsNotRetried()
    {
#ifndef Q_OS_WIN
        QSKIP("A folder in use can be removed on this platform.");
#endif
        Env env(m_root.filePath(QStringLiteral("kept-retry-env")));
        QVERIFY(env.store->setValue(QStringLiteral("general.autoRetryCount"), 2).ok());
        QVERIFY(env.store->setValue(QStringLiteral("general.autoRetryDelaySeconds"), 0).ok());
        const QString parent = m_root.filePath(QStringLiteral("kept-retry"));
        const QString dest = parent + QStringLiteral("/held");
        QVERIFY(QDir().mkpath(dest));
        const QString before = QDir::currentPath();
        QVERIFY(QDir::setCurrent(dest)); // the current folder of a process cannot be removed
        const auto r = env.run(integration::kGameExtractJob, {{QStringLiteral("source"), m_game}, {QStringLiteral("output"), dest}});
        QVERIFY(QDir::setCurrent(before));
        QVERIFY(r);
        QCOMPARE(r->state, JobState::Failed);
        QVERIFY(r->error);
        QVERIFY2(r->error->message.contains(QStringLiteral("extracted and verified")), qPrintable(describe(r)));
        QVERIFY(r->error->code != ErrorCode::IoError);
        QCOMPARE(r->attempt, 1);
        QCOMPARE(QDir(parent).entryList(QDir::Dirs | QDir::NoDotAndDotDot), (QStringList{QStringLiteral("held"), QStringLiteral("held.new")}));
    }

    // What a power cut leaves: "<output>.part" with the job's marker next to
    // it is this app's and is replaced by the next run; one without the marker
    // is somebody else's and is refused, not touched.
    void leftoversOfAnInterruptedRunAreOursOnlyWithTheMarker()
    {
        const QString dir = m_root.filePath(QStringLiteral("leftovers"));
        QVERIFY(QDir().mkpath(dir));
        struct Case {
            QString kind, marker;
        };
        for (const Case& c : {Case{integration::kGameExtractJob, QStringLiteral(".part.extracting")}, Case{ampr::kPackJob, QStringLiteral(".part.writing")}}) {
            const QString ours = dir + u'/' + c.kind + QStringLiteral("-ours");
            QVERIFY(fwtest::writeTextFile(ours + QStringLiteral(".part/half.bin"), "half of an earlier run"));
            QVERIFY(fwtest::writeTextFile(ours + c.marker, ""));
            auto r = m_env->runDirect(c.kind, {{QStringLiteral("source"), m_game}, {QStringLiteral("output"), ours}});
            QVERIFY2(r.ok(), r.ok() ? "" : qPrintable(c.kind + u' ' + r.error().toLogString()));
            QVERIFY(!QFileInfo::exists(ours + QStringLiteral("/half.bin")));
            QVERIFY(!QFileInfo::exists(ours + QStringLiteral(".part")));
            QVERIFY(!QFileInfo::exists(ours + c.marker));

            const QString theirs = dir + u'/' + c.kind + QStringLiteral("-theirs");
            QVERIFY(fwtest::writeTextFile(theirs + QStringLiteral(".part/theirs.txt"), "theirs"));
            r = m_env->runDirect(c.kind, {{QStringLiteral("source"), m_game}, {QStringLiteral("output"), theirs}});
            QVERIFY(!r.ok());
            QCOMPARE(r.error().code, ErrorCode::AlreadyExists);
            QCOMPARE(fileBytes(theirs + QStringLiteral(".part/theirs.txt")), QByteArray("theirs"));
            QVERIFY(!QFileInfo::exists(theirs));
        }
    }

    // The queue's side of it: a job that returns its outcome after Cancel
    // (verification cancelled, work kept) is a finished job, not a cancelled
    // or failed one, and its outcome is kept.
    void anOutcomeAfterCancelIsAFinishedJob()
    {
        Env env(m_root.filePath(QStringLiteral("vcancel-queue-env")));
        const QString kind = QStringLiteral("test.verificationCancelled");
        env.jobs.add(kind, QStringLiteral("Test"), [](const QJsonObject&) -> Result<std::unique_ptr<Job>> {
            return std::unique_ptr<Job>(new VerificationCancelledJob);
        });
        auto id = env.queue->enqueue(kind, {});
        QVERIFY2(id.ok(), id.ok() ? "" : qPrintable(id.error().toLogString()));
        QVERIFY(QTest::qWaitFor([&] { auto r = env.queue->record(*id); return r && r->state == JobState::Running; }, 10000));
        env.queue->cancel(*id);
        QVERIFY(QTest::qWaitFor([&] { auto r = env.queue->record(*id); return r && isTerminal(r->state); }, 20000));
        const auto r = env.queue->record(*id);
        QCOMPARE(r->state, JobState::Succeeded);
        QVERIFY(!r->error);
        QVERIFY(r->outcome);
        QCOMPARE(r->outcome->verification, Verification::Skipped);
    }

    // ---- upload after a build ------------------------------------------------------------------

    void zstdBuildsAreQueuedForUploadAndPackedFoldersAreNot()
    {
        Env env(m_root.filePath(QStringLiteral("upload-env")));
        QVERIFY(env.store->setValue(ps5::keys::kConsoleIp, QStringLiteral("127.0.0.1")).ok());
        integration::PostBuildActions actions(*env.queue, *env.store);
        QSignalSpy queued(&actions, &integration::PostBuildActions::uploadQueued);
        const QString out = m_root.filePath(QStringLiteral("upload"));
        QVERIFY(QDir().mkpath(out));
        auto z = env.run(integration::kZstdBuildJob,
                         {{QStringLiteral("format"), QStringLiteral("exfat")}, {QStringLiteral("source"), m_game}, {QStringLiteral("output"), out + QStringLiteral("/z.exfat")}},
                         {{integration::keys::kAutoUpload, true}});
        QVERIFY2(z && z->state == JobState::Succeeded, qPrintable(describe(z)));
        QVERIFY(QTest::qWaitFor([&] { return queued.count() == 1; }, 5000));
        const auto up = env.queue->record(queued.first().at(1).toString());
        QVERIFY(up);
        QCOMPARE(up->kind, ps5::jobkinds::kUpload);
        QCOMPARE(up->parameters.value(QStringLiteral("sources")).toArray().first().toString(), out + QStringLiteral("/z.exfat"));
        env.queue->cancel(up->id);

        auto p = env.run(ampr::kPackJob, {{QStringLiteral("source"), m_game}, {QStringLiteral("output"), out + QStringLiteral("/packed")}},
                         {{integration::keys::kAutoUpload, true}});
        QVERIFY2(p && p->state == JobState::Succeeded, qPrintable(describe(p)));
        QTest::qWait(300);
        QCOMPARE(queued.count(), 1);
    }

    // ---- the zstd build's own details -------------------------------------------------------

    void zstdBuildTitleKeepsTheFoldersWholeName()
    {
        const QString out = m_root.filePath(QStringLiteral("titles/x.exfat"));
        const auto title = [&](const QJsonObject& extra, const QString& source) {
            QJsonObject p{{QStringLiteral("format"), QStringLiteral("exfat")}, {QStringLiteral("source"), source}, {QStringLiteral("output"), out}};
            for (auto it = extra.begin(); it != extra.end(); ++it)
                p.insert(it.key(), it.value());
            auto job = m_env->jobs.create(integration::kZstdBuildJob, p);
            return job.ok() ? (*job)->title() : QStringLiteral("(no job)");
        };
        QCOMPARE(title({}, m_root.filePath(QStringLiteral("titles/Astro Bot v1.020"))), QStringLiteral("Astro Bot v1.020"));
        const QString zip = m_root.filePath(QStringLiteral("titles/Game v1.5.zip"));
        QVERIFY(fwtest::writeTextFile(zip, "not a real archive"));
        QCOMPARE(title({}, zip), QStringLiteral("Game v1.5"));
        QCOMPARE(title({{QStringLiteral("title"), QStringLiteral("My title")}}, zip), QStringLiteral("My title"));
    }

    // The PFS exclusions mean the same with and without zstd packs: a
    // trailing "/" or a leading "./" does not change what a pattern matches.
    void zstdBuildReadsPfsExclusionsLikeThePfsScan()
    {
        Env env(m_root.filePath(QStringLiteral("excl-env")));
        QVERIFY(env.store->setValue(pfs::keys::kExcludes, QStringList{QStringLiteral("ja.txt/"), QStringLiteral("./fakelib/libSceNpAuth.sprx")}).ok());
        const QString dir = m_root.filePath(QStringLiteral("excl"));
        QVERIFY(QDir().mkpath(dir));
        for (const bool zstd : {false, true}) {
            const QString image = dir + (zstd ? QStringLiteral("/zstd.ffpfs") : QStringLiteral("/plain.ffpfs"));
            auto r = zstd ? env.run(integration::kZstdBuildJob, {{QStringLiteral("format"), QStringLiteral("ffpfs")}, {QStringLiteral("source"), m_game},
                                                                 {QStringLiteral("output"), image}})
                          : env.run(QStringLiteral("image.pfs.build"), {{QStringLiteral("source"), m_game}, {QStringLiteral("output"), image}});
            QVERIFY2(r && r->state == JobState::Succeeded, qPrintable(describe(r)));
            auto files = integration::openGameFiles(image, {});
            QVERIFY(files.ok());
            auto logical = ampr::logicalGame(*files, {});
            QVERIFY(logical.ok());
            QVERIFY2((*logical)->find(QStringLiteral("data/level1.bin")) >= 0, qPrintable(image));
            QCOMPARE((*logical)->find(QStringLiteral("data/strings/ja.txt")), -1);
            QCOMPARE((*logical)->find(QStringLiteral("fakelib/libSceNpAuth.sprx")), -1);
        }
    }

    // A ZIP source gets the same early output check as a folder.
    void zippedBuildRefusesAFolderAsItsOutputAtOnce()
    {
        const QString zip = m_root.filePath(QStringLiteral("early/PPSA01234.zip"));
        QVERIFY(QDir().mkpath(m_root.filePath(QStringLiteral("early/out.ffpfs")))); // a folder of that name
        QVERIFY(zipFolder(m_game, zip, QStringLiteral("PPSA01234/")));
        if (QTest::currentTestFailed())
            return;
        auto job = m_env->jobs.create(QStringLiteral("image.pfs.build"),
                                      {{QStringLiteral("source"), zip}, {QStringLiteral("output"), m_root.filePath(QStringLiteral("early/out.ffpfs"))},
                                       {QStringLiteral("replaceExisting"), true}});
        QVERIFY(job.ok());
        const Status st = (*job)->validate(m_env->store->snapshot());
        QVERIFY(!st.ok());
        QCOMPARE(st.error().code, ErrorCode::InvalidArgument);
        QVERIFY2(st.error().message.contains(QLatin1String("not a folder")), qPrintable(st.error().message));
    }

private:
    QTemporaryDir m_root;
    QString m_game;
    std::unique_ptr<Env> m_env;
};

QTEST_GUILESS_MAIN(TestIntegrationSafety)
#include "tst_integration_safety.moc"
