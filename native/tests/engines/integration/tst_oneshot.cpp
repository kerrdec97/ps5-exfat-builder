// One Shot's engine side (MOCK: a stand-in backport.export job writes a
// made-up backport ZIP; the real engine host is tested in tests/app/oneshot):
//
//  * the staging tree: hard links to the game's files with the backport's
//    files written over them as new files; the originals keep their bytes and
//    their link count is 1 again once the tree is gone; a wrapper folder in
//    the ZIP is skipped; the copy fallback; a link inside the game is
//    refused; a read-only file is copied (Windows); a cancel half way leaves
//    nothing behind;
//  * oneshot.run: exFAT, FFPKG and FFPFSC images from the staged game, named
//    "(backport N.xx)", never over an existing file, verified; the ZIP kept or
//    not; nothing left in the temporary or the output folder; an engine that
//    changes nothing; language removal (beta) on the staged copy only; a
//    cancel in every phase; the refusals in validate().

#include "connect/ps5/Module.h"
#include "core/FileUtil.h"
#include "core/FsLinks.h"
#include "core/Settings.h"
#include "core/Zip.h"
#include "engines/ampr/Module.h"
#include "engines/exfat/Module.h"
#include "engines/fpkg/Module.h"
#include "engines/general/Module.h"
#include "engines/integration/BackportStage.h"
#include "engines/integration/ImageFiles.h"
#include "engines/integration/Module.h"
#include "engines/integration/OneShot.h"
#include "engines/pfs/Module.h"
#include "engines/tools/Module.h"
#include "engines/ufs2/Module.h"
#include "support/SparseFile.h"
#include "support/TestSupport.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QJsonArray>
#include <QTemporaryDir>
#include <QTest>
#include <QTimeZone>

#include <atomic>

using namespace fw;

namespace {

constexpr qint64 kKiB = 1024, kMiB = 1024 * 1024;

const QByteArray kParam =
    "{\"titleId\":\"PPSA04321\",\"contentId\":\"UP0000-PPSA04321_00-ONESHOTTEST00000\",\"contentVersion\":\"01.000.000\","
    "\"sdkVersion\":\"0x07000000\",\"applicationCategoryType\":0,\"applicationDrmType\":\"free\","
    "\"localizedParameters\":{\"defaultLanguage\":\"en-US\",\"en-US\":{\"titleName\":\"One Shot Test\"}}}";

const QByteArray kBackportEboot = QByteArray("STAND-IN BACKPORT EBOOT ") + QByteArray(3000, 'b');

bool put(const QString& root, const QString& rel, const QByteArray& data)
{
    return fwtest::writeTextFile(QDir(root).filePath(rel), data);
}

bool makeGame(const QString& d)
{
    return put(d, QStringLiteral("eboot.bin"), QByteArray("\x7f" "ELF", 4) + QByteArray(60000, 'E'))
        && put(d, QStringLiteral("sce_sys/param.json"), kParam) && put(d, QStringLiteral("sce_sys/keystone"), QByteArray(96, 'K'))
        && put(d, QStringLiteral("sce_module/libc.prx"), QByteArray("\x7f" "ELF", 4) + QByteArray(2000, 'c'))
        && fwtest::writeRandomFile(QDir(d).filePath(QStringLiteral("data/level1.bin")), 1 * kMiB + 7, 1)
        && fwtest::writeRandomFile(QDir(d).filePath(QStringLiteral("data/en-US/text.bin")), 300 * kKiB, 2)
        && fwtest::writeRandomFile(QDir(d).filePath(QStringLiteral("data/ja-JP/text.bin")), 2 * kMiB, 3)
        && fwtest::writeRandomFile(QDir(d).filePath(QStringLiteral("data/fr-FR/text.bin")), 1 * kMiB, 4)
        && put(d, QStringLiteral("readme.txt"), "hello");
}

QByteArray sha(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    QCryptographicHash h(QCryptographicHash::Sha256);
    h.addData(&f);
    return h.result();
}

QMap<QString, QByteArray> treeHashes(const QString& root)
{
    QMap<QString, QByteArray> out;
    QDirIterator it(root, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        out.insert(QDir(root).relativeFilePath(it.filePath()), sha(it.filePath()));
    }
    return out;
}

// Every file of the game has one name again (no link of a staging tree left).
QStringList linkedFiles(const QString& root)
{
    QStringList out;
    QDirIterator it(root, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        if (hardLinkCount(it.filePath()) != 1)
            out << QStringLiteral("%1 (%2)").arg(QDir(root).relativeFilePath(it.filePath())).arg(hardLinkCount(it.filePath()));
    }
    return out;
}

// Everything of a folder that a job which only reads it must leave as it is:
// every name (folders too), and of each file its size, bytes, time,
// permissions (the read-only attribute on Windows) and number of names; of
// each folder its time (it changes when an entry is added or removed).
QStringList fingerprint(const QString& root)
{
    QStringList out;
    const auto line = [&](const QFileInfo& fi, const QString& rel) {
        const QString when = fi.lastModified(QTimeZone::UTC).toString(Qt::ISODateWithMs);
        if (fi.isDir())
            return QStringLiteral("D %1 | %2").arg(rel, when);
        return QStringLiteral("F %1 | %2 bytes | %3 | %4 | perms %5 | names %6")
            .arg(rel)
            .arg(fi.size())
            .arg(QString::fromLatin1(sha(fi.absoluteFilePath()).toHex().left(16)), when)
            .arg(int(fi.permissions()), 0, 16)
            .arg(hardLinkCount(fi.absoluteFilePath()));
    };
    out << line(QFileInfo(root), QStringLiteral("."));
    QDirIterator it(root, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        out << line(it.fileInfo(), QDir(root).relativeFilePath(it.filePath()));
    }
    out.sort();
    return out;
}

QString firstDifference(const QStringList& before, const QStringList& after)
{
    for (const QString& l : after)
        if (!before.contains(l))
            return QStringLiteral("now: %1").arg(l);
    for (const QString& l : before)
        if (!after.contains(l))
            return QStringLiteral("was: %1").arg(l);
    return {};
}

QStringList entriesOf(const QString& dir)
{
    return QDir(dir).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDir::Name);
}

QStringList imageFiles(const QString& image)
{
    QStringList out;
    auto tree = integration::openFileTree(image, CancellationToken());
    if (!tree.ok())
        return {QStringLiteral("<%1>").arg(tree.error().toLogString())};
    for (const auto& it : (*tree)->items())
        if (!it.isDir)
            out << it.path;
    out.sort();
    return out;
}

QByteArray imageFile(const QString& image, const QString& path)
{
    auto data = integration::readFileSlice(image, path, 0, 1 << 20, CancellationToken());
    return data.ok() ? data.value().data : QByteArray("<unreadable>");
}

bool writeZip(const QString& path, const QList<QPair<QString, QByteArray>>& files)
{
    zip::Writer w;
    if (!w.open(path).ok())
        return false;
    for (const auto& [name, data] : files)
        if (!w.addData(name, data).ok())
            return false;
    return w.finish().ok();
}

// The stand-in for the app's backport.export (one engine run): a ZIP with a
// new eboot.bin, a new sce_module/libc.prx and an added fakelib library,
// named as the engine names it, in `output`.
struct StandIn {
    std::atomic_int runs{0};
    std::atomic_bool block{false};    // waits for the cancel
    std::atomic_bool noChange{false}; // the engine finds nothing to change
    QList<QJsonObject> params;
};
StandIn* g_standIn = nullptr;

class StandInExport final : public Job {
public:
    explicit StandInExport(QJsonObject p) : m_p(std::move(p)) {}
    QString kind() const override { return integration::kBackportExportJob; }
    QString title() const override { return QStringLiteral("stand-in backport"); }
    QStringList phases() const override { return {QStringLiteral("Backporting")}; }
    QJsonObject parameters() const override { return m_p; }
    Result<JobOutcome> run(JobContext& ctx) override
    {
        ++g_standIn->runs;
        g_standIn->params << m_p;
        ctx.progress->beginPhase(0, 100, 0, false);
        ctx.progress->setDone(30);
        while (g_standIn->block.load())
            if (!ctx.token.sleepFor(20))
                return Error::cancelled();
        JobOutcome o;
        const int sdk = m_p.value(QStringLiteral("targetSdk")).toInt();
        if (g_standIn->noChange.load()) {
            o.details = {{QStringLiteral("zip"), QString()}, {QStringLiteral("status"), QStringLiteral("NO_CHANGE")},
                         {QStringLiteral("headline"), QStringLiteral("No change needed")}};
            return o;
        }
        const QString out = m_p.value(QStringLiteral("output")).toString();
        QDir().mkpath(out);
        const QString zip = uniquePath(QDir(out).filePath(QStringLiteral("FW %1xx PPSA04321 One Shot Test (01.000.000) backport files.zip").arg(sdk)));
        if (!writeZip(zip, {{QStringLiteral("eboot.bin"), kBackportEboot + QByteArray::number(sdk)},
                            {QStringLiteral("sce_module/libc.prx"), QByteArray("STAND-IN LIBC")},
                            {QStringLiteral("fakelib/libSceStandIn.sprx"), QByteArray("STAND-IN FAKELIB")}}))
            return Error(ErrorCode::IoError, QStringLiteral("stand-in ZIP"));
        o.outputs << zip;
        o.details = {{QStringLiteral("zip"), zip}, {QStringLiteral("status"), QStringLiteral("DONE")},
                     {QStringLiteral("headline"), QStringLiteral("Backport files created")}, {QStringLiteral("titleId"), QStringLiteral("PPSA04321")}};
        ctx.progress->setDone(100);
        return o;
    }

private:
    QJsonObject m_p;
};

struct Env {
    std::shared_ptr<SettingsSchema> schema = std::make_shared<SettingsSchema>();
    DependencyRegistry deps;
    JobFactory jobs;
    std::unique_ptr<SettingsStore> store;
    Env(const QString& dir, bool withExport)
    {
        ModuleContext ctx{*schema, deps, jobs};
        general::registerModule(ctx);
        exfat::registerModule(ctx);
        ufs2::registerModule(ctx);
        pfs::registerModule(ctx);
        fpkg::registerModule(ctx);
        ampr::registerModule(ctx);
        tools::registerModule(ctx);
        ps5::registerModule(ctx);
        integration::registerModule(ctx);
        if (withExport)
            jobs.add(integration::kBackportExportJob, QStringLiteral("stand-in"),
                     [](const QJsonObject& p) -> Result<std::unique_ptr<Job>> { return std::unique_ptr<Job>(new StandInExport(p)); });
        store = std::make_unique<SettingsStore>(schema, dir + QStringLiteral("/settings.json"));
        (void)store->load();
        (void)store->setValue(general::keys::kFreeSpaceMarginMiB, 0);
    }
    Status validate(const QJsonObject& params)
    {
        FW_TRY_ASSIGN(auto job, jobs.create(integration::kOneShotJob, params));
        return job->validate(store->snapshot());
    }
    Result<JobOutcome> run(const QJsonObject& params, const QString& temp,
                           const std::function<void(const ProgressSnapshot&)>& watch = {}, const CancellationToken& token = {})
    {
        FW_TRY_ASSIGN(auto job, jobs.create(integration::kOneShotJob, params));
        QDir().mkpath(temp);
        ProgressReporter reporter(
            [&](const ProgressSnapshot& s) {
                if (watch)
                    watch(s);
            },
            0);
        JobContext ctx{QStringLiteral("direct"), token, &reporter, Log(QStringLiteral("test")), store->snapshot(), temp};
        reporter.setPhases(job->phases(), job->phaseWeights(ctx.settings));
        FW_TRY(job->validate(ctx.settings));
        return job->run(ctx);
    }
};

QString describe(const Result<JobOutcome>& r)
{
    return r.ok() ? r->summary + QStringLiteral(" | ") + r->verificationDetail + QStringLiteral(" | ") + r->warnings.join(u';')
                  : r.error().toLogString();
}

} // namespace

class TstOneShot : public QObject {
    Q_OBJECT
    QTemporaryDir m_root;
    std::unique_ptr<Env> m_env;
    StandIn m_standIn;
    QString m_game;
    QMap<QString, QByteArray> m_gameHashes;
    QStringList m_gamePrint;

    QString path(const QString& rel) const { return m_root.filePath(rel); }
    QString freshDir(const QString& rel)
    {
        const QString d = path(rel);
        QDir(d).removeRecursively();
        QDir().mkpath(d);
        return d;
    }
    QJsonObject params(const QString& format, const QString& out, int sdk = 4) const
    {
        return {{QStringLiteral("game"), m_game}, {QStringLiteral("targetSdk"), sdk}, {QStringLiteral("format"), format},
                {QStringLiteral("output"), out}, {QStringLiteral("name"), QStringLiteral("One Shot Test")}};
    }
    // The dump is exactly as it was, and no file of it has a second name.
    void checkGameUntouched()
    {
        QCOMPARE(treeHashes(m_game), m_gameHashes);
        QCOMPARE(linkedFiles(m_game), QStringList());
        // And nothing else of it changed: names, times, attributes.
        const QStringList now = fingerprint(m_game);
        QVERIFY2(now == m_gamePrint, qPrintable(QStringLiteral("the game folder changed: ") + firstDifference(m_gamePrint, now)));
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_root.isValid());
        fwtest::isolateAppData(m_root);
        g_standIn = &m_standIn;
        m_env = std::make_unique<Env>(path(QStringLiteral("env")), true);
        m_game = path(QStringLiteral("dumps/PPSA04321-app"));
        QVERIFY(makeGame(m_game));
        m_gameHashes = treeHashes(m_game);
        m_gamePrint = fingerprint(m_game);
        QVERIFY(QFileInfo(m_root.path()).isDir());
    }

    void init()
    {
        m_standIn.block = false;
        m_standIn.noChange = false;
        integration::setHardLinksDisabledForTests(false);
        integration::setHardLinksDisabledInForTests({});
    }

    void cleanupTestCase() { g_standIn = nullptr; }

    // ---- the staging tree --------------------------------------------------------------

    void stageLinksTheGameAndWritesTheBackport()
    {
        const QString zip = path(QStringLiteral("zips/wrapped.zip"));
        QVERIFY(QDir().mkpath(path(QStringLiteral("zips"))));
        // One wrapper folder around the files, as a hand-made ZIP has.
        QVERIFY(writeZip(zip, {{QStringLiteral("FW 4xx backport files/eboot.bin"), kBackportEboot},
                               {QStringLiteral("FW 4xx backport files/fakelib/libSceStandIn.sprx"), QByteArray("added")}}));
        auto files = integration::backportZipFiles(zip);
        QVERIFY(files.ok());
        QCOMPARE(files.value(), (QStringList{QStringLiteral("eboot.bin"), QStringLiteral("fakelib/libSceStandIn.sprx")}));

        const QString temp = freshDir(QStringLiteral("stage-temp"));
        integration::StageRequest req;
        req.game = m_game;
        req.overlays = {zip};
        req.tempDir = temp;
        req.outputDir = path(QStringLiteral("stage-out"));
        ProgressReporter reporter({}, 0);
        reporter.setPhases({QStringLiteral("Preparing")});
        auto staged = integration::stageBackportedGame(req, CancellationToken(), &reporter);
        QVERIFY2(staged.ok(), qPrintable(staged.ok() ? QString() : staged.error().toLogString()));
        integration::StagedGame s = staged.value();
        QCOMPARE(s.mode, integration::StageMode::Linked);
        QVERIFY(s.container.startsWith(temp)); // the temp folder is on the game's drive here
        QCOMPARE(QFileInfo(s.root).fileName(), QStringLiteral("PPSA04321-app"));
        QCOMPARE(s.replaced, 1);
        QCOMPARE(s.added, 1);

        // The tree: the backport's files, links to every other file.
        QMap<QString, QByteArray> want = m_gameHashes;
        want.insert(QStringLiteral("eboot.bin"), QCryptographicHash::hash(kBackportEboot, QCryptographicHash::Sha256));
        want.insert(QStringLiteral("fakelib/libSceStandIn.sprx"), QCryptographicHash::hash("added", QCryptographicHash::Sha256));
        QCOMPARE(treeHashes(s.root), want);
        QCOMPARE(hardLinkCount(QDir(s.root).filePath(QStringLiteral("eboot.bin"))), 1); // a new file, not a link
        QCOMPARE(hardLinkCount(QDir(s.root).filePath(QStringLiteral("data/level1.bin"))), 2);
        QCOMPARE(hardLinkCount(QDir(m_game).filePath(QStringLiteral("data/level1.bin"))), 2);
        QCOMPARE(hardLinkCount(QDir(m_game).filePath(QStringLiteral("eboot.bin"))), 1); // never linked
        QCOMPARE(treeHashes(m_game), m_gameHashes); // nothing written through a link

        integration::removeStagedGame(s);
        QVERIFY(!QFileInfo::exists(QFileInfo(staged->root).absolutePath()));
        QCOMPARE(entriesOf(temp), QStringList());
        checkGameUntouched();
    }

    void stageCopiesWhenNoLinkWorks()
    {
        integration::setHardLinksDisabledForTests(true);
        const QString zip = path(QStringLiteral("zips/plain.zip"));
        QVERIFY(writeZip(zip, {{QStringLiteral("eboot.bin"), kBackportEboot}}));
        QCOMPARE(integration::planStage(m_game, path(QStringLiteral("stage-temp")), path(QStringLiteral("stage-out"))).mode,
                 integration::StageMode::Copied);
        integration::StageRequest req;
        req.game = m_game;
        req.overlays = {zip};
        req.tempDir = freshDir(QStringLiteral("stage-temp"));
        req.outputDir = path(QStringLiteral("stage-out"));
        auto staged = integration::stageBackportedGame(req, CancellationToken(), nullptr);
        QVERIFY(staged.ok());
        integration::StagedGame s = staged.value();
        QCOMPARE(s.mode, integration::StageMode::Copied);
        QCOMPARE(s.linked, 0);
        QCOMPARE(s.copied, qint64(m_gameHashes.size() - 1));
        QCOMPARE(linkedFiles(s.root), QStringList());
        QCOMPARE(treeHashes(s.root).value(QStringLiteral("data/level1.bin")), m_gameHashes.value(QStringLiteral("data/level1.bin")));
        QVERIFY(s.note.contains(QStringLiteral("copied")));
        integration::removeStagedGame(s);
        QCOMPARE(entriesOf(req.tempDir), QStringList());
        checkGameUntouched();
    }

    void stageRefusesALinkInsideTheGame()
    {
        const QString game = path(QStringLiteral("dumps/linked-game"));
        QVERIFY(makeGame(game));
        const QString elsewhere = path(QStringLiteral("elsewhere"));
        QVERIFY(put(elsewhere, QStringLiteral("big.bin"), "outside the game"));
        QVERIFY2(createDirectoryJunction(QDir(game).filePath(QStringLiteral("data/linked")), elsewhere).ok(), "junction");
        integration::StageRequest req;
        req.game = game;
        req.tempDir = freshDir(QStringLiteral("stage-temp"));
        auto staged = integration::stageBackportedGame(req, CancellationToken(), nullptr);
        QVERIFY(!staged.ok());
        QCOMPARE(staged.error().code, ErrorCode::Unsupported);
        QCOMPARE(entriesOf(req.tempDir), QStringList());
        QVERIFY(removeDirectoryJunction(QDir(game).filePath(QStringLiteral("data/linked"))).ok());
        QVERIFY(QFileInfo(QDir(elsewhere).filePath(QStringLiteral("big.bin"))).isFile());
    }

#ifdef Q_OS_WIN
    // Removing a link to a read-only file would need the attribute the
    // original shares cleared: such a file is copied instead.
    void stageCopiesAReadOnlyFile()
    {
        const QString game = path(QStringLiteral("dumps/readonly-game"));
        QVERIFY(makeGame(game));
        const QString ro = QDir(game).filePath(QStringLiteral("data/level1.bin"));
        QVERIFY(QFile::setPermissions(ro, QFileDevice::ReadOwner | QFileDevice::ReadUser | QFileDevice::ReadGroup | QFileDevice::ReadOther));
        QVERIFY(!QFileInfo(ro).isWritable());
        integration::StageRequest req;
        req.game = game;
        req.tempDir = freshDir(QStringLiteral("stage-temp"));
        auto staged = integration::stageBackportedGame(req, CancellationToken(), nullptr);
        QVERIFY(staged.ok());
        integration::StagedGame s = staged.value();
        QCOMPARE(s.copied, 1);
        QCOMPARE(hardLinkCount(ro), 1);
        integration::removeStagedGame(s);
        QVERIFY(!QFileInfo(ro).isWritable()); // the original's attribute is as it was
        QCOMPARE(entriesOf(req.tempDir), QStringList());
        QVERIFY(QFile::setPermissions(ro, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
    }
#endif

    // Removing a tree of links never changes what a link shares with the
    // game's own file. A read-only file is not linked on Windows, but one
    // that became read-only after it was linked must keep its attribute too:
    // clearing it through the link would clear it on the user's file.
    void removingATreeNeverChangesALinkedFile()
    {
        const QString dir = freshDir(QStringLiteral("ro-link"));
        const QString original = QDir(dir).filePath(QStringLiteral("game/file.bin"));
        QVERIFY(put(QDir(dir).filePath(QStringLiteral("game")), QStringLiteral("file.bin"), "the user's own file"));
        const QString tree = QDir(dir).filePath(QStringLiteral("tree"));
        QVERIFY(QDir().mkpath(tree + QStringLiteral("/sub")));
        QVERIFY(createHardLink(tree + QStringLiteral("/sub/file.bin"), original).ok());
        QVERIFY(QFile::setPermissions(original, QFileDevice::ReadOwner | QFileDevice::ReadUser | QFileDevice::ReadGroup | QFileDevice::ReadOther));
        const QStringList before = fingerprint(QDir(dir).filePath(QStringLiteral("game")));
        QVERIFY(!QFileInfo(original).isWritable());

        const bool removed = removeTreeNoFollow(tree);
        QVERIFY2(!QFileInfo(original).isWritable(), "the original lost its read-only attribute");
        QVERIFY(removed);
        QVERIFY(!QFileInfo::exists(tree));
        QStringList after = fingerprint(QDir(dir).filePath(QStringLiteral("game")));
        // One name again; everything else as it was.
        QCOMPARE(hardLinkCount(original), 1);
        for (QString& l : after)
            l.replace(QStringLiteral("names 1"), QStringLiteral("names 2"));
        QVERIFY2(after == before, qPrintable(firstDifference(before, after)));
        QCOMPARE(sha(original), QCryptographicHash::hash("the user's own file", QCryptographicHash::Sha256));
        QVERIFY(QFile::setPermissions(original, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadUser | QFileDevice::WriteUser));
    }

    void stageCancelledHalfWayLeavesNothing()
    {
        integration::StageRequest req;
        req.game = m_game;
        req.tempDir = freshDir(QStringLiteral("stage-temp"));
        CancellationSource cancel;
        int seen = 0;
        ProgressReporter reporter(
            [&](const ProgressSnapshot& s) {
                if (s.filesDone >= 1 && ++seen == 1)
                    cancel.cancel();
            },
            0);
        reporter.setPhases({QStringLiteral("Preparing")});
        // Many small files, so the cancel is seen at a checkpoint before the end.
        const QString game = path(QStringLiteral("dumps/many-files"));
        QVERIFY(makeGame(game));
        for (int i = 0; i < 450; ++i)
            QVERIFY(put(game, QStringLiteral("many/f%1.bin").arg(i), QByteArray::number(i)));
        const auto before = treeHashes(game);
        req.game = game;
        auto staged = integration::stageBackportedGame(req, cancel.token(), &reporter);
        QVERIFY(!staged.ok());
        QVERIFY(staged.error().isCancelled());
        QCOMPARE(entriesOf(req.tempDir), QStringList());
        QCOMPARE(treeHashes(game), before);
        QCOMPARE(linkedFiles(game), QStringList());
    }

    // ---- oneshot.run -----------------------------------------------------------------

    void imagesFromTheStagedGame_data()
    {
        QTest::addColumn<QString>("format");
        for (const char* f : {"exfat", "ffpkg", "ffpfsc"})
            QTest::newRow(f) << QString::fromLatin1(f);
    }

    void imagesFromTheStagedGame()
    {
        QFETCH(QString, format);
        const QString out = freshDir(QStringLiteral("out-%1").arg(format));
        const QString temp = freshDir(QStringLiteral("temp-%1").arg(format));
        const int before = m_standIn.runs;
        QStringList phasesSeen;
        auto r = m_env->run(params(format, out), temp, [&](const ProgressSnapshot& s) {
            if (!phasesSeen.contains(s.phaseNames.value(s.phaseIndex)))
                phasesSeen << s.phaseNames.value(s.phaseIndex);
        });
        QVERIFY2(r.ok(), qPrintable(describe(r)));
        QCOMPARE(m_standIn.runs.load(), before + 1);
        QCOMPARE(m_standIn.params.last().value(QStringLiteral("targetSdk")).toInt(), 4);
        QCOMPARE(m_standIn.params.last().value(QStringLiteral("output")).toString(), out); // the ZIP goes next to the output
        QCOMPARE(r->verification, Verification::Passed);
        QCOMPARE(phasesSeen, (QStringList{QStringLiteral("Backporting"), QStringLiteral("Preparing the game"), QStringLiteral("Building"),
                                          QStringLiteral("Verifying")}));
        const QString image = QDir(out).filePath(QStringLiteral("One Shot Test (backport 4.xx).%1").arg(format));
        const QString zip = QDir(out).filePath(QStringLiteral("FW 4xx PPSA04321 One Shot Test (01.000.000) backport files.zip"));
        QCOMPARE(entriesOf(out), (QStringList{QFileInfo(zip).fileName(), QFileInfo(image).fileName()}));
        QVERIFY(r->outputs.contains(image) && r->outputs.contains(zip));
        QCOMPARE(r->details.value(QStringLiteral("staging")).toString(), QStringLiteral("linked"));

        // The image: the game with the backport over it.
        QStringList want = m_gameHashes.keys();
        want << QStringLiteral("fakelib/libSceStandIn.sprx");
        want.sort();
        QCOMPARE(imageFiles(image), want);
        QCOMPARE(imageFile(image, QStringLiteral("eboot.bin")), kBackportEboot + "4");
        QCOMPARE(imageFile(image, QStringLiteral("sce_module/libc.prx")), QByteArray("STAND-IN LIBC"));
        QCOMPARE(imageFile(image, QStringLiteral("readme.txt")), QByteArray("hello"));

        // The dump as it was; the staging tree gone.
        checkGameUntouched();
        QCOMPARE(entriesOf(temp), QStringList());

        // Again: a new name, never over the first image.
        auto again = m_env->run(params(format, out), freshDir(QStringLiteral("temp-%1-2").arg(format)));
        QVERIFY2(again.ok(), qPrintable(describe(again)));
        QVERIFY(QFileInfo(QDir(out).filePath(QStringLiteral("One Shot Test (backport 4.xx) (2).%1").arg(format))).isFile());
        checkGameUntouched();
    }

    void zipNotKeptAndAnotherFirmware()
    {
        const QString out = freshDir(QStringLiteral("out-nozip"));
        const QString temp = freshDir(QStringLiteral("temp-nozip"));
        QJsonObject p = params(QStringLiteral("exfat"), out, 7);
        p.insert(QStringLiteral("keepBackportZip"), false);
        auto r = m_env->run(p, temp);
        QVERIFY2(r.ok(), qPrintable(describe(r)));
        QCOMPARE(entriesOf(out), QStringList{QStringLiteral("One Shot Test (backport 7.xx).exfat")});
        QCOMPARE(m_standIn.params.last().value(QStringLiteral("targetSdk")).toInt(), 7);
        QVERIFY(m_standIn.params.last().value(QStringLiteral("output")).toString().startsWith(temp));
        QCOMPARE(imageFile(QDir(out).filePath(QStringLiteral("One Shot Test (backport 7.xx).exfat")), QStringLiteral("eboot.bin")),
                 kBackportEboot + "7");
        QCOMPARE(entriesOf(temp), QStringList());
        checkGameUntouched();
    }

    // Too little room for the result is said at once, not after the backport.
    void aFullDriveIsNoticedBeforeTheBackport()
    {
        const auto drive = diskSpace(m_root.path());
        QVERIFY(drive.ok());
        // A game bigger than what the drive has free: one file of it is a hole.
        const QString game = freshDir(QStringLiteral("dumps-big/PPSA04322-app"));
        QVERIFY(makeGame(game));
        const qint64 onDisk = fwtest::makeSparseFile(QDir(game).filePath(QStringLiteral("Data/big.bin")), drive->available + (4LL << 30));
        if (onDisk < 0 || onDisk > (64LL << 20))
            QSKIP("no sparse files here");
        for (const QString& f : {QStringLiteral("exfat"), QStringLiteral("ffpkg"), QStringLiteral("ffpfsc"), QStringLiteral("ffpfs")}) {
            const int before = m_standIn.runs.load();
            const QString out = freshDir(QStringLiteral("out-full"));
            QJsonObject p = params(f, out);
            p.insert(QStringLiteral("game"), game);
            const auto r = m_env->run(p, freshDir(QStringLiteral("temp-full")));
            QVERIFY2(!r.ok(), qPrintable(describe(r)));
            QCOMPARE(r.error().code, ErrorCode::InsufficientSpace);
            QCOMPARE(m_standIn.runs.load(), before); // the engine never started
            QCOMPARE(QDir(out).entryList(QDir::AllEntries | QDir::NoDotAndDotDot), QStringList());
        }
        QDir(path(QStringLiteral("dumps-big"))).removeRecursively();
    }

    // What the build leaves out needs no room, and what a run that was cut off
    // left of its image goes first: the next build takes another name.
    void theEarlyCheckCountsWhatIsNeeded()
    {
        const auto drive = diskSpace(m_root.path());
        QVERIFY(drive.ok());
        const QString game = freshDir(QStringLiteral("dumps-old/PPSA04323-app"));
        QVERIFY(makeGame(game));
        // An older image kept in the game's folder; exFAT images leave it out.
        const qint64 onDisk = fwtest::makeSparseFile(QDir(game).filePath(QStringLiteral("old.exfat")), drive->available + (4LL << 30));
        if (onDisk < 0 || onDisk > (64LL << 20))
            QSKIP("no sparse files here");
        const QString out = freshDir(QStringLiteral("out-old"));
        QJsonObject p = params(QStringLiteral("exfat"), out);
        p.insert(QStringLiteral("game"), game);
        const QString image = QDir(out).filePath(integration::oneShotOutputName(p.value(QStringLiteral("name")).toString(), game, QStringLiteral("exfat"), 4));
        QVERIFY(fwtest::writeTextFile(PartFile::partPathFor(image), "half an image"));
        QVERIFY(fwtest::writeTextFile(QDir(out).filePath(QStringLiteral("mine.fw.part.txt")), "not the app's"));
        const auto r = m_env->run(p, freshDir(QStringLiteral("temp-old")));
        QVERIFY2(r.ok(), qPrintable(describe(r)));
        const QStringList left = entriesOf(out);
        QVERIFY2(left.contains(QFileInfo(image).fileName()) && left.contains(QStringLiteral("mine.fw.part.txt")), qPrintable(left.join(u',')));
        QVERIFY2(!QFileInfo::exists(PartFile::partPathFor(image)), qPrintable(left.join(u',')));
        QDir(path(QStringLiteral("dumps-old"))).removeRecursively();
    }

    void anEngineThatChangesNothing()
    {
        m_standIn.noChange = true;
        const QString out = freshDir(QStringLiteral("out-nochange"));
        auto r = m_env->run(params(QStringLiteral("exfat"), out), freshDir(QStringLiteral("temp-nochange")));
        QVERIFY2(r.ok(), qPrintable(describe(r)));
        QCOMPARE(entriesOf(out), QStringList{QStringLiteral("One Shot Test.exfat")}); // no backport in the name
        QVERIFY(r->warnings.join(u' ').contains(QStringLiteral("found nothing to change")));
        QCOMPARE(imageFile(QDir(out).filePath(QStringLiteral("One Shot Test.exfat")), QStringLiteral("eboot.bin")).left(4),
                 QByteArray("\x7f" "ELF", 4));
        checkGameUntouched();
    }

    void languagesLeaveTheStagedCopyOnly()
    {
        const QString out = freshDir(QStringLiteral("out-lang"));
        QJsonObject p = params(QStringLiteral("exfat"), out);
        p.insert(QStringLiteral("keepLanguages"), QJsonArray{QStringLiteral("en")});
        QStringList phasesSeen;
        auto r = m_env->run(p, freshDir(QStringLiteral("temp-lang")), [&](const ProgressSnapshot& s) {
            if (!phasesSeen.contains(s.phaseNames.value(s.phaseIndex)))
                phasesSeen << s.phaseNames.value(s.phaseIndex);
        });
        QVERIFY2(r.ok(), qPrintable(describe(r)));
        QVERIFY(phasesSeen.contains(QStringLiteral("Removing languages")));
        const QStringList files = imageFiles(QDir(out).filePath(QStringLiteral("One Shot Test (backport 4.xx).exfat")));
        QVERIFY(files.contains(QStringLiteral("data/en-US/text.bin")));
        QVERIFY(!files.contains(QStringLiteral("data/ja-JP/text.bin")));
        QVERIFY(!files.contains(QStringLiteral("data/fr-FR/text.bin")));
        QCOMPARE(r->details.value(QStringLiteral("languages")).toObject().value(QStringLiteral("removedItems")).toInt(), 2);
        checkGameUntouched(); // the dump keeps every language

        // Keeping a language the game does not have is refused.
        p.insert(QStringLiteral("keepLanguages"), QJsonArray{QStringLiteral("de")});
        auto none = m_env->run(p, freshDir(QStringLiteral("temp-lang2")));
        QVERIFY(!none.ok());
        QVERIFY(none.error().message.contains(QStringLiteral("None of the languages to keep")));
        checkGameUntouched();
    }

    // Two drives: no hard link from the game's drive can be made in the
    // temporary folder, one can in the output folder. The staging tree is then
    // a work folder in the output folder, and gone at the end.
    void stagesInTheOutputFolderWhenTheTempFolderCannotLink()
    {
        const QString out = freshDir(QStringLiteral("out-twodrives"));
        const QString temp = freshDir(QStringLiteral("temp-twodrives"));
        integration::setHardLinksDisabledInForTests(temp);
        QCOMPARE(integration::planStage(m_game, temp, out).mode, integration::StageMode::Linked);
        QVERIFY(integration::planStage(m_game, temp, out).inOutput);
        QStringList whileBuilding, tempWhileBuilding;
        auto r = m_env->run(params(QStringLiteral("exfat"), out), temp, [&](const ProgressSnapshot& s) {
            if (s.phaseNames.value(s.phaseIndex) == QLatin1String("Building") && whileBuilding.isEmpty()) {
                whileBuilding = entriesOf(out);
                tempWhileBuilding = entriesOf(temp);
            }
        });
        QVERIFY2(r.ok(), qPrintable(describe(r)));
        QCOMPARE(r->verification, Verification::Passed);
        QCOMPARE(r->details.value(QStringLiteral("staging")).toString(), QStringLiteral("linked"));
        QVERIFY2(!whileBuilding.filter(QStringLiteral(".fw-stage-oneshot-")).isEmpty(), qPrintable(whileBuilding.join(u',')));
        QVERIFY2(tempWhileBuilding.filter(QStringLiteral("oneshot-stage-")).isEmpty(), qPrintable(tempWhileBuilding.join(u',')));
        QCOMPARE(entriesOf(out), (QStringList{QStringLiteral("FW 4xx PPSA04321 One Shot Test (01.000.000) backport files.zip"),
                                              QStringLiteral("One Shot Test (backport 4.xx).exfat")}));
        QCOMPARE(imageFile(QDir(out).filePath(QStringLiteral("One Shot Test (backport 4.xx).exfat")), QStringLiteral("eboot.bin")),
                 kBackportEboot + "4");
        QCOMPARE(entriesOf(temp), QStringList());
        checkGameUntouched();

        // A cancel while it is built from there: nothing stays in the output folder.
        const QString out2 = freshDir(QStringLiteral("out-twodrives-cancel"));
        CancellationSource cancel;
        auto c = m_env->run(params(QStringLiteral("exfat"), out2), temp,
                            [&](const ProgressSnapshot& s) {
                                if (s.phaseNames.value(s.phaseIndex) == QLatin1String("Building") && !cancel.token().isCancelled())
                                    cancel.cancel();
                            },
                            cancel.token());
        QVERIFY(!c.ok() && c.error().isCancelled());
        QCOMPARE(entriesOf(out2), QStringList());
        QCOMPARE(entriesOf(temp), QStringList());
        checkGameUntouched();
    }

    // No hard link works anywhere (an exFAT or network drive): the job copies
    // the game into the temporary folder, says so, and builds from the copy.
    void copiesTheGameWhenNoLinkWorksAnywhere()
    {
        integration::setHardLinksDisabledForTests(true);
        const QString out = freshDir(QStringLiteral("out-copy"));
        const QString temp = freshDir(QStringLiteral("temp-copy"));
        auto r = m_env->run(params(QStringLiteral("ffpkg"), out), temp);
        QVERIFY2(r.ok(), qPrintable(describe(r)));
        QCOMPARE(r->verification, Verification::Passed);
        QCOMPARE(r->details.value(QStringLiteral("staging")).toString(), QStringLiteral("copied"));
        QVERIFY2(r->warnings.join(u' ').contains(QStringLiteral("the game was copied first")), qPrintable(r->warnings.join(u';')));
        const QString image = QDir(out).filePath(QStringLiteral("One Shot Test (backport 4.xx).ffpkg"));
        QCOMPARE(imageFile(image, QStringLiteral("eboot.bin")), kBackportEboot + "4");
        QCOMPARE(imageFile(image, QStringLiteral("readme.txt")), QByteArray("hello"));
        QCOMPARE(entriesOf(temp), QStringList());
        checkGameUntouched();
    }

    // The build fails after the backport was made and the game was staged:
    // the ZIP of this run, the staging tree and the unfinished image all go.
    void aFailedBuildLeavesNothing()
    {
        const QString out = freshDir(QStringLiteral("out-fail"));
        const QString temp = freshDir(QStringLiteral("temp-fail"));
        QVERIFY(m_env->store->setValue(exfat::keys::kImageSizeGiB, 100000.0).ok()); // no drive has that
        auto r = m_env->run(params(QStringLiteral("exfat"), out), temp);
        m_env->store->reset(exfat::keys::kImageSizeGiB);
        QVERIFY2(!r.ok(), qPrintable(describe(r)));
        QCOMPARE(r.error().code, ErrorCode::InsufficientSpace);
        QCOMPARE(entriesOf(out), QStringList());
        QCOMPARE(entriesOf(temp), QStringList());
        checkGameUntouched();
    }

    void cancelWhileLanguagesAreRemoved()
    {
        const QString out = freshDir(QStringLiteral("out-cancel-lang"));
        const QString temp = freshDir(QStringLiteral("temp-cancel-lang"));
        QJsonObject p = params(QStringLiteral("ffpkg"), out);
        p.insert(QStringLiteral("keepLanguages"), QJsonArray{QStringLiteral("en")});
        CancellationSource cancel;
        auto r = m_env->run(p, temp,
                            [&](const ProgressSnapshot& s) {
                                if (s.phaseNames.value(s.phaseIndex) == QLatin1String("Removing languages") && !cancel.token().isCancelled())
                                    cancel.cancel();
                            },
                            cancel.token());
        QVERIFY2(!r.ok() && r.error().isCancelled(), qPrintable(describe(r)));
        QCOMPARE(entriesOf(out), QStringList());
        QCOMPARE(entriesOf(temp), QStringList());
        checkGameUntouched();
    }

    void cancelInEveryPhase_data()
    {
        QTest::addColumn<QString>("phase");
        for (const char* p : {"Backporting", "Preparing the game", "Building"})
            QTest::newRow(p) << QString::fromLatin1(p);
    }

    void cancelInEveryPhase()
    {
        QFETCH(QString, phase);
        const QString out = freshDir(QStringLiteral("out-cancel"));
        const QString temp = freshDir(QStringLiteral("temp-cancel"));
        CancellationSource cancel;
        m_standIn.block = phase == QLatin1String("Backporting");
        auto r = m_env->run(params(QStringLiteral("ffpfsc"), out), temp,
                            [&](const ProgressSnapshot& s) {
                                if (s.phaseNames.value(s.phaseIndex) == phase && !cancel.token().isCancelled())
                                    cancel.cancel();
                            },
                            cancel.token());
        QVERIFY2(!r.ok(), qPrintable(describe(r)));
        QVERIFY2(r.error().isCancelled(), qPrintable(r.error().toLogString()));
        // No image, no ZIP, no work folder; the dump as it was.
        QCOMPARE(entriesOf(out), QStringList());
        QCOMPARE(entriesOf(temp), QStringList());
        checkGameUntouched();
    }

    // A cancel while the image is verified keeps it unverified (the build's
    // own rule, GitHub #97) and still removes the staging tree.
    void cancelWhileVerifying()
    {
        const QString out = freshDir(QStringLiteral("out-cancel-verify"));
        const QString temp = freshDir(QStringLiteral("temp-cancel-verify"));
        CancellationSource cancel;
        auto r = m_env->run(params(QStringLiteral("exfat"), out), temp,
                            [&](const ProgressSnapshot& s) {
                                if (s.phaseNames.value(s.phaseIndex) == QLatin1String("Verifying") && !cancel.token().isCancelled())
                                    cancel.cancel();
                            },
                            cancel.token());
        QVERIFY2(r.ok(), qPrintable(describe(r)));
        QCOMPARE(r->verification, Verification::Skipped);
        QVERIFY(QFileInfo(QDir(out).filePath(QStringLiteral("One Shot Test (backport 4.xx).exfat"))).isFile());
        QCOMPARE(entriesOf(temp), QStringList());
        checkGameUntouched();
    }

    void validateRefuses()
    {
        const QString out = path(QStringLiteral("out-validate"));
        const auto code = [&](const QJsonObject& p) { return m_env->validate(p).ok() ? ErrorCode::Internal : m_env->validate(p).error().code; };
        QVERIFY(m_env->validate(params(QStringLiteral("exfat"), out)).ok());
        QJsonObject p = params(QStringLiteral("exfat"), out);
        p.insert(QStringLiteral("game"), path(QStringLiteral("dumps/missing")));
        QCOMPARE(code(p), ErrorCode::NotFound);
        p = params(QStringLiteral("exfat"), out);
        p.insert(QStringLiteral("game"), path(QStringLiteral("zips")));
        QCOMPARE(code(p), ErrorCode::InvalidArgument); // no sce_sys/param.json
        QCOMPARE(code(params(QStringLiteral("exfat"), out, 3)), ErrorCode::InvalidArgument);
        QCOMPARE(code(params(QStringLiteral("exfat"), out, 14)), ErrorCode::InvalidArgument);
        QCOMPARE(code(params(QStringLiteral("iso"), out)), ErrorCode::InvalidArgument);
        QCOMPARE(code(params(QStringLiteral("exfat"), QStringLiteral("relative/out"))), ErrorCode::InvalidArgument);
        QCOMPARE(code(params(QStringLiteral("exfat"), QDir(m_game).filePath(QStringLiteral("out")))), ErrorCode::InvalidArgument);
        QCOMPARE(code(params(QStringLiteral("exfat"), QDir(m_game).filePath(QStringLiteral("readme.txt")))), ErrorCode::InvalidArgument);
        p = params(QStringLiteral("exfat"), out);
        p.insert(QStringLiteral("keepLanguages"), QJsonArray{});
        QCOMPARE(code(p), ErrorCode::InvalidArgument);
        // FPKG without the user's Sony Publishing Tools.
        QCOMPARE(code(params(QStringLiteral("fpkg"), out)), ErrorCode::DependencyMissing);
        // A program without the app's backport.export (the engine host lives in the app).
        Env bare(path(QStringLiteral("env-bare")), false);
        const Status s = bare.validate(params(QStringLiteral("exfat"), out));
        QVERIFY(!s.ok());
        QCOMPARE(s.error().code, ErrorCode::Unsupported);
        QCOMPARE(m_standIn.runs.load() >= 0, true);
    }

    void namesAndGroups()
    {
        using integration::oneShotOutputName;
        QCOMPARE(oneShotOutputName(QStringLiteral("Game"), m_game, QStringLiteral("exfat"), 4), QStringLiteral("Game (backport 4.xx).exfat"));
        QCOMPARE(oneShotOutputName(QString(), m_game, QStringLiteral("zstdimage"), 10), QStringLiteral("PPSA04321-app (backport 10.xx).zstd"));
        QCOMPARE(oneShotOutputName(QStringLiteral("Game"), m_game, QStringLiteral("zstdfolder"), 5), QStringLiteral("Game (backport 5.xx)"));
        QCOMPARE(oneShotOutputName(QStringLiteral("Game"), m_game, QStringLiteral("ffpfs"), 0), QStringLiteral("Game.ffpfs"));
        QCOMPARE(oneShotOutputName(QStringLiteral("A:B"), m_game, QStringLiteral("ffpkg"), 4), QStringLiteral("A_B (backport 4.xx).ffpkg"));
        QCOMPARE(oneShotOutputName(QStringLiteral("Game"), m_game, QStringLiteral("fpkg"), 4), QString());
        QCOMPARE(integration::oneShotFpkgGroup(4), QStringLiteral("4xx"));
        QCOMPARE(integration::oneShotFpkgGroup(9), QStringLiteral("5xxplus"));
        QCOMPARE(integration::oneShotOtherGroupSdk(4), 5);
        QCOMPARE(integration::oneShotOtherGroupSdk(9), 4);
    }
};

QTEST_GUILESS_MAIN(TstOneShot)
#include "tst_oneshot.moc"
