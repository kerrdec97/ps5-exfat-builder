// game.runtime: update or remove fakelib/libSceAmpr.sprx (and ampr_emu.index)
// inside a game folder, a packed folder, an .exfat and an .ffpkg image. All
// synthetic: the "old runtimes" are a fake-SELF header followed by the
// version string identifyRuntime() looks for. MOCK for the console: whether a
// game runs with the swapped runtime is HARDWARE REQUIRED.

#include "core/FileUtil.h"
#include "core/Settings.h"
#include "engines/ampr/Module.h"
#include "engines/ampr/Runtime.h"
#include "engines/exfat/Module.h"
#include "engines/fpkg/Module.h"
#include "engines/general/Module.h"
#include "engines/integration/GameRuntime.h"
#include "engines/integration/ImageFiles.h"
#include "engines/integration/Module.h"
#include "engines/pfs/AmprIndex.h"
#include "engines/pfs/Module.h"
#include "engines/ufs2/Module.h"
#include "connect/ps5/Module.h"
#include "jobs/JobQueue.h"
#include "support/TestSupport.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QTemporaryDir>
#include <QTest>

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
    std::optional<JobRecord> run(const QString& kind, const QJsonObject& params)
    {
        auto id = queue->enqueue(kind, params, {});
        if (!id.ok()) {
            qWarning() << "enqueue failed:" << id.error().toLogString();
            return std::nullopt;
        }
        (void)QTest::qWaitFor([&] { auto r = queue->record(id.value()); return r && isTerminal(r->state); }, 180000);
        return queue->record(id.value());
    }
    // On this thread, with a watcher that may cancel.
    Result<JobOutcome> runDirect(const QString& kind, const QJsonObject& params, const std::function<void(const ProgressSnapshot&)>& watch,
                                 const CancellationToken& token)
    {
        FW_TRY_ASSIGN(auto job, jobs.create(kind, params));
        QTemporaryDir temp;
        ProgressReporter reporter([&](const ProgressSnapshot& s) { watch(s); }, 0);
        JobContext ctx{QStringLiteral("direct"), token, &reporter, Log(QStringLiteral("test")), store->snapshot(), temp.path()};
        reporter.setPhases(job->phases(), job->phaseWeights(ctx.settings));
        FW_TRY(job->validate(ctx.settings));
        return job->run(ctx);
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

QByteArray sha(const QString& path) { return QCryptographicHash::hash(fileBytes(path), QCryptographicHash::Sha256); }

// A stand-in libSceAmpr.sprx: the fake-SELF magic, the version notice, padding.
QByteArray fakeRuntime(const QByteArray& notice, int size = 40000)
{
    QByteArray b = QByteArray::fromHex("4f153d1d00010112") + QByteArray(64, '\x01') + notice + QByteArray(1, '\0');
    while (b.size() < size)
        b.append(char(b.size() * 31));
    return b;
}

QByteArray bundled()
{
    auto r = ampr::loadBundledRuntime();
    return r.ok() ? r.value() : QByteArray();
}

// What the AMPR index tool (ampr.index.local) writes for the folder as it is.
QByteArray folderIndex(const QString& folder)
{
    auto scan = pfs::scanAmprFolder(folder);
    return scan.ok() ? pfs::buildAmprIndex(pfs::amprToolRows(scan->files).rows) : QByteArray();
}

QStringList listAll(const QString& root)
{
    QStringList out;
    QDirIterator it(root, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (it.hasNext())
        out << QDir(root).relativeFilePath(it.next());
    out.sort();
    return out;
}

} // namespace

class TstGameRuntime : public QObject {
    Q_OBJECT

    QTemporaryDir m_root;
    std::unique_ptr<Env> m_env;
    const QByteArray m_old = fakeRuntime("ampr-emu-ng 0.3.2");

    // A small backported game with an old runtime (and, with `index`, the
    // ampr_emu.index of its files as they are).
    QString makeGame(const QString& name, bool index = true, bool otherFakelib = true)
    {
        const QString g = m_root.filePath(QStringLiteral("dumps/") + name);
        QDir(g).removeRecursively();
        (void)fwtest::writeTextFile(g + QStringLiteral("/eboot.bin"), QByteArray("\x7f" "ELF", 4) + QByteArray(30000, 'E'));
        (void)fwtest::writeTextFile(g + QStringLiteral("/sce_sys/param.json"), R"({"titleId":"PPSA01234","contentVersion":"01.000.000"})");
        (void)fwtest::writeRandomFile(g + QStringLiteral("/data/level1.bin"), 300 * 1024, 7);
        (void)fwtest::writeTextFile(g + QStringLiteral("/fakelib/libSceAmpr.sprx"), m_old);
        if (otherFakelib)
            (void)fwtest::writeTextFile(g + QStringLiteral("/fakelib/libSceNpAuth.sprx"), QByteArray("backport library"));
        if (index)
            (void)fwtest::writeTextFile(g + QStringLiteral("/ampr_emu.index"), folderIndex(g));
        return g;
    }

    QString buildImage(const QString& game, const QString& format)
    {
        const QString out = m_root.filePath(QStringLiteral("images/%1.%2").arg(QFileInfo(game).fileName(), format));
        QFile::remove(out);
        auto r = m_env->run(format == u"ffpkg" ? QStringLiteral("image.ffpkg.build") : QStringLiteral("image.exfat.build"),
                            {{QStringLiteral("source"), game}, {QStringLiteral("output"), out}});
        if (!r || r->state != JobState::Succeeded)
            qWarning() << describe(r);
        return out;
    }

    std::optional<JobRecord> update(const QString& target, const QJsonObject& extra = {})
    {
        QJsonObject p = extra;
        p.insert(QStringLiteral("target"), target);
        p.insert(QStringLiteral("mode"), QStringLiteral("update"));
        return m_env->run(integration::kRuntimeJob, p);
    }
    std::optional<JobRecord> remove(const QString& target)
    {
        return m_env->run(integration::kRuntimeJob, {{QStringLiteral("target"), target}, {QStringLiteral("mode"), QStringLiteral("remove")}});
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_root.isValid());
        fwtest::isolateAppData(m_root);
        QVERIFY2(!bundled().isEmpty(), "FW_AMPR_RUNTIME must name the bundled ampr-emu-ng runtime (CTest sets it).");
        m_env = std::make_unique<Env>(m_root.filePath(QStringLiteral("env")));
    }

    void indexRowPatch()
    {
        std::vector<pfs::AmprFile> files{{"eboot.bin", 10, 100}, {"fakelib/libSceAmpr.sprx", 20, 200}, {"zz/data.bin", 30, 300}};
        const QByteArray before = pfs::buildAmprIndex(pfs::amprToolRows(files).rows);
        QByteArray after = before;
        auto patched = integration::patchAmprIndexRow(after, "FAKELIB/libsceampr.sprx", 701376, 1700000000);
        QVERIFY(patched.ok() && patched.value());
        QCOMPARE(after.size(), before.size());
        auto row = integration::amprIndexRow(after, "fakelib/libSceAmpr.sprx");
        QVERIFY(row.ok());
        QCOMPARE(row->first, qint64(701376));
        QCOMPARE(row->second, qint64(1700000000));
        // The same bytes as an index built for those values.
        files[1] = {"fakelib/libSceAmpr.sprx", 701376, 1700000000};
        QCOMPARE(after, pfs::buildAmprIndex(pfs::amprToolRows(files).rows));
        QByteArray none = before;
        auto missing = integration::patchAmprIndexRow(none, "fakelib/other.sprx", 1, 1);
        QVERIFY(missing.ok() && !missing.value());
        QCOMPARE(none, before);
        QByteArray junk("not an index at all, long enough to have a header.......");
        QVERIFY(!integration::patchAmprIndexRow(junk, "a", 1, 1).ok());
    }

    void candidateRuntimes()
    {
        QVERIFY(integration::checkRuntimeCandidate(fakeRuntime("ampr-emu-ng: v0.6.0 (zstd) running"), QStringLiteral("a")).ok());
        QCOMPARE(integration::checkRuntimeCandidate(fakeRuntime("ampr-emu-ng: v0.6.0 (zstd) running"), QStringLiteral("a"))->version,
                 QStringLiteral("0.6.0"));
        QVERIFY(integration::checkRuntimeCandidate(fakeRuntime("[AMPR_EMU] 0.4.2.1 (c) Drakmor"), QStringLiteral("a")).ok());
        // Another library, the string without the header, the header without the string.
        QVERIFY(!integration::checkRuntimeCandidate(fakeRuntime("libSceNpAuth"), QStringLiteral("a")).ok());
        QVERIFY(!integration::checkRuntimeCandidate(QByteArray("ampr-emu-ng: v0.6.0 (zstd) running"), QStringLiteral("a")).ok());
        QVERIFY(integration::checkRuntimeCandidate(bundled(), QStringLiteral("bundled")).ok());
    }

    void inspectFolder()
    {
        const QString g = makeGame(QStringLiteral("inspect"));
        auto s = integration::inspectGameRuntime(g);
        QVERIFY2(s.ok(), qPrintable(s.ok() ? QString() : s.error().message));
        QCOMPARE(s->format, QStringLiteral("folder"));
        QCOMPARE(s->runtimePath, QStringLiteral("fakelib/libSceAmpr.sprx"));
        QCOMPARE(s->runtime.kind, ampr::RuntimeKind::AmprEmuNg);
        QCOMPARE(s->runtime.version, QStringLiteral("0.3.2"));
        QCOMPARE(s->indexPath, QStringLiteral("ampr_emu.index"));
        QCOMPARE(s->fakelibEntries, 2);
        QVERIFY(!s->packed());
    }

    // The bundled runtime replaces the old one; the index becomes the one the
    // AMPR index tool makes for the folder as it now is; nothing else changes.
    void folderUpdate()
    {
        const QString g = makeGame(QStringLiteral("folder-update"));
        const QByteArray other = fileBytes(g + QStringLiteral("/fakelib/libSceNpAuth.sprx"));
        const QStringList before = listAll(g);
        auto r = update(g);
        QVERIFY2(r && r->state == JobState::Succeeded, qPrintable(describe(r)));
        QCOMPARE(r->outcome->verification, Verification::Passed);
        QCOMPARE(fileBytes(g + QStringLiteral("/fakelib/libSceAmpr.sprx")), bundled());
        QCOMPARE(fileBytes(g + QStringLiteral("/fakelib/libSceNpAuth.sprx")), other);
        QCOMPARE(fileBytes(g + QStringLiteral("/ampr_emu.index")), folderIndex(g));
        QCOMPARE(listAll(g), before); // no .fw.part, nothing new
        QCOMPARE(r->outcome->details.value(QStringLiteral("index")).toString(), QStringLiteral("rebuilt"));
        auto s = integration::inspectGameRuntime(g);
        QVERIFY(s.ok() && s->runtime.bundled);

        // Again: nothing to change.
        auto again = update(g);
        QVERIFY2(again && again->state == JobState::Succeeded, qPrintable(describe(again)));
        QCOMPARE(again->outcome->verification, Verification::NotRun);
    }

    void folderUpdateAddsMissingIndex()
    {
        const QString g = makeGame(QStringLiteral("folder-noindex"), false);
        QVERIFY(!QFile::exists(g + QStringLiteral("/ampr_emu.index")));
        auto r = update(g);
        QVERIFY2(r && r->state == JobState::Succeeded, qPrintable(describe(r)));
        QCOMPARE(r->outcome->details.value(QStringLiteral("index")).toString(), QStringLiteral("added"));
        QCOMPARE(fileBytes(g + QStringLiteral("/ampr_emu.index")), folderIndex(g));
    }

    void noRuntimeIsRefused()
    {
        const QString g = makeGame(QStringLiteral("no-runtime"), false);
        QVERIFY(QFile::remove(g + QStringLiteral("/fakelib/libSceAmpr.sprx")));
        const QStringList before = listAll(g);
        auto r = update(g);
        QVERIFY(r && r->state == JobState::Failed);
        QVERIFY2(r->error->message.contains(QStringLiteral("does not use the AMPR runtime")), qPrintable(describe(r)));
        QCOMPARE(listAll(g), before);
        // Nothing to remove either: done, nothing changed.
        auto rm = remove(g);
        QVERIFY2(rm && rm->state == JobState::Succeeded, qPrintable(describe(rm)));
        QCOMPARE(rm->outcome->verification, Verification::NotRun);
    }

    void newerRuntimeIsKeptUnlessAllowed()
    {
        const QString g = makeGame(QStringLiteral("newer"));
        const QByteArray newer = fakeRuntime("ampr-emu-ng: v9.9.9 (zstd) running");
        QVERIFY(fwtest::writeTextFile(g + QStringLiteral("/fakelib/libSceAmpr.sprx"), newer));
        auto r = update(g);
        QVERIFY(r && r->state == JobState::Failed);
        QVERIFY2(r->error->message.contains(QStringLiteral("newer than the chosen")), qPrintable(describe(r)));
        QCOMPARE(fileBytes(g + QStringLiteral("/fakelib/libSceAmpr.sprx")), newer);
        auto ok = update(g, {{QStringLiteral("allowDowngrade"), true}});
        QVERIFY2(ok && ok->state == JobState::Succeeded, qPrintable(describe(ok)));
        QCOMPARE(fileBytes(g + QStringLiteral("/fakelib/libSceAmpr.sprx")), bundled());
    }

    void chosenRuntime()
    {
        const QString g = makeGame(QStringLiteral("chosen"));
        const QString mine = m_root.filePath(QStringLiteral("mine/libSceAmpr.sprx"));
        const QByteArray custom = fakeRuntime("ampr-emu-ng: v0.6.0 (zstd) running", 50000);
        QVERIFY(fwtest::writeTextFile(mine, custom));
        auto r = update(g, {{QStringLiteral("sprx"), mine}});
        QVERIFY2(r && r->state == JobState::Succeeded, qPrintable(describe(r)));
        QCOMPARE(fileBytes(g + QStringLiteral("/fakelib/libSceAmpr.sprx")), custom);
        QCOMPARE(fileBytes(g + QStringLiteral("/ampr_emu.index")), folderIndex(g));

        // Not a libSceAmpr build: refused, the game unchanged.
        const QString wrong = m_root.filePath(QStringLiteral("mine/libSceNpAuth.sprx"));
        QVERIFY(fwtest::writeTextFile(wrong, fakeRuntime("libSceNpAuth 1.0")));
        const QByteArray indexBefore = fileBytes(g + QStringLiteral("/ampr_emu.index"));
        auto bad = update(g, {{QStringLiteral("sprx"), wrong}});
        QVERIFY(bad && bad->state == JobState::Failed);
        QVERIFY2(bad->error->message.contains(QStringLiteral("is not a libSceAmpr.sprx")), qPrintable(describe(bad)));
        QCOMPARE(fileBytes(g + QStringLiteral("/fakelib/libSceAmpr.sprx")), custom);
        QCOMPARE(fileBytes(g + QStringLiteral("/ampr_emu.index")), indexBefore);
    }

    void folderRemove()
    {
        const QString g = makeGame(QStringLiteral("remove"));
        auto r = remove(g);
        QVERIFY2(r && r->state == JobState::Succeeded, qPrintable(describe(r)));
        QCOMPARE(r->outcome->verification, Verification::Passed);
        QVERIFY(!QFile::exists(g + QStringLiteral("/fakelib/libSceAmpr.sprx")));
        QVERIFY(!QFile::exists(g + QStringLiteral("/ampr_emu.index")));
        QCOMPARE(fileBytes(g + QStringLiteral("/fakelib/libSceNpAuth.sprx")), QByteArray("backport library"));

        // A fakelib folder that held only the runtime goes with it.
        const QString alone = makeGame(QStringLiteral("remove-alone"), true, false);
        auto r2 = remove(alone);
        QVERIFY2(r2 && r2->state == JobState::Succeeded, qPrintable(describe(r2)));
        QVERIFY(!QFileInfo::exists(alone + QStringLiteral("/fakelib")));
        QVERIFY(QFile::exists(alone + QStringLiteral("/eboot.bin")));
    }

    // A packed folder: its index lists the packed files, so only the runtime's
    // row changes; removing the runtime is refused.
    void packedFolder()
    {
        const QString g = makeGame(QStringLiteral("to-pack"));
        const QString packed = m_root.filePath(QStringLiteral("packed/PPSA01234"));
        auto p = m_env->run(ampr::kPackJob, {{QStringLiteral("source"), g}, {QStringLiteral("output"), packed}});
        QVERIFY2(p && p->state == JobState::Succeeded, qPrintable(describe(p)));
        // As an older version left it: an old runtime, the index's row as it was.
        QVERIFY(fwtest::writeTextFile(packed + QStringLiteral("/fakelib/libSceAmpr.sprx"), m_old));
        const QByteArray indexBefore = fileBytes(packed + QStringLiteral("/ampr_emu.index"));
        QVERIFY(!indexBefore.isEmpty());
        const QStringList before = listAll(packed);

        auto rm = remove(packed);
        QVERIFY(rm && rm->state == JobState::Failed);
        QVERIFY2(rm->error->message.contains(QStringLiteral("cannot run without it")), qPrintable(describe(rm)));
        QCOMPARE(fileBytes(packed + QStringLiteral("/fakelib/libSceAmpr.sprx")), m_old);

        auto r = update(packed);
        QVERIFY2(r && r->state == JobState::Succeeded, qPrintable(describe(r)));
        QCOMPARE(fileBytes(packed + QStringLiteral("/fakelib/libSceAmpr.sprx")), bundled());
        const QByteArray after = fileBytes(packed + QStringLiteral("/ampr_emu.index"));
        QCOMPARE(after.size(), indexBefore.size());
        auto row = integration::amprIndexRow(after, "fakelib/libSceAmpr.sprx");
        QVERIFY(row.ok());
        QCOMPARE(row->first, qint64(bundled().size()));
        QCOMPARE(row->second, QFileInfo(packed + QStringLiteral("/fakelib/libSceAmpr.sprx")).lastModified().toSecsSinceEpoch());
        // Every other byte as it was (the packed files' rows are still there).
        QByteArray expected = indexBefore;
        QVERIFY(integration::patchAmprIndexRow(expected, "fakelib/libSceAmpr.sprx", row->first, row->second).ok());
        QCOMPARE(after, expected);
        QVERIFY(after != folderIndex(packed)); // a folder scan would have dropped the packed files
        QCOMPARE(listAll(packed), before);
    }

    void exfatImage()
    {
        const QString g = makeGame(QStringLiteral("exfat-game"));
        const QString img = buildImage(g, QStringLiteral("exfat"));
        QVERIFY(QFile::exists(img));
        auto s = integration::inspectGameRuntime(img);
        QVERIFY2(s.ok(), qPrintable(s.ok() ? QString() : s.error().message));
        QCOMPARE(s->format, QStringLiteral("exfat"));
        QCOMPARE(s->runtime.version, QStringLiteral("0.3.2"));

        auto r = update(img);
        QVERIFY2(r && r->state == JobState::Succeeded, qPrintable(describe(r)));
        QCOMPARE(r->outcome->verification, Verification::Passed);
        auto after = integration::inspectGameRuntime(img);
        QVERIFY(after.ok() && after->runtime.bundled);
        QCOMPARE(after->fakelibEntries, 2);
        // The index's runtime row has the new size and the image's time for the file.
        QByteArray index;
        {
            auto tree = integration::openFileTree(img, {});
            QVERIFY(tree.ok());
            const int ix = (*tree)->find(QStringLiteral("ampr_emu.index"));
            QVERIFY(ix >= 0);
            index = QByteArray(qsizetype((*tree)->items()[size_t(ix)].size), '\0');
            QVERIFY((*tree)->read(ix, 0, index.data(), index.size()).ok());
        } // the image is closed again
        auto row = integration::amprIndexRow(index, "fakelib/libSceAmpr.sprx");
        QVERIFY(row.ok());
        QCOMPARE(row->first, qint64(bundled().size()));
        auto verify = m_env->run(QStringLiteral("image.exfat.verify"), {{QStringLiteral("image"), img}});
        QVERIFY2(verify && verify->state == JobState::Succeeded, qPrintable(describe(verify)));

        auto rm = remove(img);
        QVERIFY2(rm && rm->state == JobState::Succeeded, qPrintable(describe(rm)));
        auto gone = integration::inspectGameRuntime(img);
        QVERIFY(gone.ok() && !gone->hasRuntime() && gone->indexPath.isEmpty());
    }

    void ffpkgImage()
    {
        const QString g = makeGame(QStringLiteral("ffpkg-game"), true, false);
        const QString img = buildImage(g, QStringLiteral("ffpkg"));
        QVERIFY(QFile::exists(img));
        auto r = update(img);
        QVERIFY2(r && r->state == JobState::Succeeded, qPrintable(describe(r)));
        QCOMPARE(r->outcome->verification, Verification::Passed);
        auto after = integration::inspectGameRuntime(img);
        QVERIFY(after.ok() && after->runtime.bundled && !after->indexPath.isEmpty());

        auto rm = remove(img);
        QVERIFY2(rm && rm->state == JobState::Succeeded, qPrintable(describe(rm)));
        {
            auto tree = integration::openFileTree(img, {});
            QVERIFY(tree.ok());
            for (const integration::TreeItem& it : (*tree)->items())
                QVERIFY2(!it.path.startsWith(QStringLiteral("fakelib"), Qt::CaseInsensitive) && it.path != u"ampr_emu.index", qPrintable(it.path));
            QVERIFY((*tree)->find(QStringLiteral("eboot.bin")) >= 0);
        }
    }

    void pfsIsRefusedWithTheWayRound()
    {
        const QString f = m_root.filePath(QStringLiteral("images/game.ffpfsc"));
        QVERIFY(fwtest::writeTextFile(f, QByteArray(4096, 'x')));
        const QByteArray before = fileBytes(f);
        auto id = m_env->queue->enqueue(integration::kRuntimeJob, {{QStringLiteral("target"), f}, {QStringLiteral("mode"), QStringLiteral("update")}}, {});
        QVERIFY(!id.ok());
        QVERIFY2(id.error().message.contains(QStringLiteral("cannot be changed in place")), qPrintable(id.error().message));
        QVERIFY(id.error().message.contains(QStringLiteral("Convert")));
        QCOMPARE(fileBytes(f), before);
    }

    // A cancel while the image is being changed leaves it as it was.
    void cancelLeavesTheOriginal()
    {
        for (const QString& format : {QStringLiteral("exfat"), QStringLiteral("ffpkg")}) {
            const QString g = makeGame(QStringLiteral("cancel-") + format);
            const QString img = buildImage(g, format);
            const QByteArray before = sha(img);
            CancellationSource cancel;
            auto r = m_env->runDirect(
                integration::kRuntimeJob, {{QStringLiteral("target"), img}, {QStringLiteral("mode"), QStringLiteral("update")}},
                [&](const ProgressSnapshot& s) {
                    if (s.phaseIndex >= 1)
                        cancel.cancel();
                },
                cancel.token());
            QVERIFY2(!r.ok(), qPrintable(format));
            QCOMPARE(r.error().code, ErrorCode::Cancelled);
            QCOMPARE(sha(img), before);
            QVERIFY(!QFile::exists(img + QStringLiteral(".edit-journal")));
        }
        // A folder: cancelled before the new files take their names.
        const QString g = makeGame(QStringLiteral("cancel-folder"));
        const QStringList before = listAll(g);
        const QByteArray index = fileBytes(g + QStringLiteral("/ampr_emu.index"));
        CancellationSource cancel;
        auto r = m_env->runDirect(
            integration::kRuntimeJob, {{QStringLiteral("target"), g}, {QStringLiteral("mode"), QStringLiteral("update")}},
            [&](const ProgressSnapshot& s) {
                if (s.phaseIndex >= 1)
                    cancel.cancel();
            },
            cancel.token());
        QVERIFY(!r.ok());
        QCOMPARE(listAll(g), before);
        QCOMPARE(fileBytes(g + QStringLiteral("/fakelib/libSceAmpr.sprx")), m_old);
        QCOMPARE(fileBytes(g + QStringLiteral("/ampr_emu.index")), index);
    }

    void packedImageRemoveRefused()
    {
        const QString g = makeGame(QStringLiteral("packed-image"));
        const QString img = m_root.filePath(QStringLiteral("images/packed.exfat"));
        auto b = m_env->run(QStringLiteral("image.build.zstd"),
                            {{QStringLiteral("source"), g}, {QStringLiteral("output"), img}, {QStringLiteral("format"), QStringLiteral("exfat")}});
        QVERIFY2(b && b->state == JobState::Succeeded, qPrintable(describe(b)));
        const QByteArray before = sha(img);
        auto rm = remove(img);
        QVERIFY(rm && rm->state == JobState::Failed);
        QVERIFY2(rm->error->message.contains(QStringLiteral("zstd packs")), qPrintable(describe(rm)));
        QCOMPARE(sha(img), before);
        // It already has the bundled runtime: nothing to update.
        auto up = update(img);
        QVERIFY2(up && up->state == JobState::Succeeded, qPrintable(describe(up)));
        QCOMPARE(up->outcome->verification, Verification::NotRun);
        QCOMPARE(sha(img), before);
    }
};

QTEST_GUILESS_MAIN(TstGameRuntime)
#include "tst_game_runtime.moc"
