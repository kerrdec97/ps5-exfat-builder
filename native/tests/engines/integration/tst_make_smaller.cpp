// Make smaller (image.smaller, GitHub #101): every image format in, the same
// format out, smaller and verified, without the languages that are not kept
// and with a ZIP of them next to it; a game folder into an image; a .pkg
// through the stand-in publisher (MOCK: no console evidence); the plan's
// refusals; the free-space check before anything is written; and a cancel
// in every stage leaves no output and the source as it was.

#include "connect/ps5/Module.h"
#include "core/FileUtil.h"
#include "core/Settings.h"
#include "core/Zip.h"
#include "engines/ampr/Module.h"
#include "engines/exfat/Module.h"
#include "engines/fpkg/FpkgSettings.h"
#include "engines/fpkg/Gp5.h"
#include "engines/fpkg/Module.h"
#include "engines/general/Module.h"
#include "engines/integration/GameSources.h"
#include "engines/integration/ImageFiles.h"
#include "engines/integration/Module.h"
#include "engines/integration/Smaller.h"
#include "engines/pfs/Module.h"
#include "engines/tools/Module.h"
#include "engines/ufs2/Module.h"
#include "jobs/JobQueue.h"
#include "support/TestSupport.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QJsonArray>
#include <QTemporaryDir>
#include <QTest>

using namespace fw;

namespace {

constexpr qint64 kKiB = 1024, kMiB = 1024 * 1024;

const QByteArray kParam =
    "{\"titleId\":\"PPSA04243\",\"contentId\":\"UP0000-PPSA04243_00-SMALLERTEST00000\",\"contentVersion\":\"01.000.000\","
    "\"applicationCategoryType\":0,\"applicationDrmType\":\"free\",\"localizedParameters\":{\"defaultLanguage\":\"en-US\","
    "\"en-US\":{\"titleName\":\"Smaller Test\"}}}";

struct Env {
    std::shared_ptr<SettingsSchema> schema = std::make_shared<SettingsSchema>();
    DependencyRegistry deps;
    JobFactory jobs;
    std::unique_ptr<SettingsStore> store;
    explicit Env(const QString& dir)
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
        store = std::make_unique<SettingsStore>(schema, dir + QStringLiteral("/settings.json"));
        (void)store->load();
        (void)store->setValue(general::keys::kFreeSpaceMarginMiB, 0);
    }
    // Runs a job on this thread so a test can act at a chosen moment.
    // `temp` (when given) is the job's temp folder, kept for the test to look
    // into; otherwise a folder of its own that goes afterwards.
    Result<JobOutcome> run(const QString& kind, const QJsonObject& params, const QVariantMap& overrides = {},
                           const std::function<void(const ProgressSnapshot&)>& watch = {},
                           const CancellationToken& token = {}, const QString& temp = {})
    {
        FW_TRY_ASSIGN(auto job, jobs.create(kind, params));
        QTemporaryDir own;
        const QString tempDir = temp.isEmpty() ? own.path() : temp;
        QDir().mkpath(tempDir);
        ProgressReporter reporter(
            [&](const ProgressSnapshot& s) {
                if (watch)
                    watch(s);
            },
            0);
        JobContext ctx{QStringLiteral("direct"), token, &reporter, Log(QStringLiteral("test")),
                       store->snapshot().withOverrides(overrides), tempDir};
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

bool put(const QString& root, const QString& rel, const QByteArray& data)
{
    return fwtest::writeTextFile(QDir(root).filePath(rel), data);
}

bool putRandom(const QString& root, const QString& rel, qint64 size, quint32 seed)
{
    return fwtest::writeRandomFile(QDir(root).filePath(rel), size, seed);
}

// A small game with English, Japanese and French data.
bool makeGame(const QString& d)
{
    return put(d, QStringLiteral("eboot.bin"), QByteArray("\x54\x14\xF5\xEE", 4) + QByteArray(60000, 'E'))
        && put(d, QStringLiteral("sce_sys/param.json"), kParam)
        && put(d, QStringLiteral("sce_sys/keystone"), QByteArray(96, 'K'))
        && put(d, QStringLiteral("sce_module/libc.prx"), QByteArray("\x54\x14\xF5\xEE", 4) + QByteArray(2000, 'c'))
        && putRandom(d, QStringLiteral("data/level1.bin"), 1 * kMiB + 7, 1)
        && putRandom(d, QStringLiteral("data/en-US/text.bin"), 300 * kKiB, 2)
        && putRandom(d, QStringLiteral("data/ja-JP/text.bin"), 3 * kMiB, 3)
        && putRandom(d, QStringLiteral("data/fr-FR/text.bin"), 2 * kMiB, 4)
        && putRandom(d, QStringLiteral("audio/en/vo.bin"), 200 * kKiB, 5)
        && putRandom(d, QStringLiteral("audio/ja/vo.bin"), 2 * kMiB, 6)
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

// Every file under a folder with its hash (a folder source must not change).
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

// The files (not folders) an image holds.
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

QStringList entriesOf(const QString& dir)
{
    return QDir(dir).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDir::Name);
}

QString buildKind(const QString& format)
{
    if (format == u"exfat")
        return QStringLiteral("image.exfat.build");
    if (format == u"ffpkg")
        return QStringLiteral("image.ffpkg.build");
    return QStringLiteral("image.pfs.build");
}

#ifdef Q_OS_WIN
void setEnvW(const char* name, const QString& value)
{
    _wputenv_s(reinterpret_cast<const wchar_t*>(QString::fromLatin1(name).utf16()), reinterpret_cast<const wchar_t*>(value.utf16()));
}
#else
void setEnvW(const char* name, const QString& value) { qputenv(name, value.toLocal8Bit()); }
#endif

} // namespace

class TstMakeSmaller : public QObject {
    Q_OBJECT
    QTemporaryDir m_root;
    std::unique_ptr<Env> m_env;
    QString m_game;
    QHash<QString, QString> m_images; // format -> source image

    QString path(const QString& rel) const { return m_root.filePath(rel); }
    QString freshDir(const QString& rel)
    {
        const QString d = path(rel);
        QDir(d).removeRecursively();
        QDir().mkpath(d);
        return d;
    }
    QString imageOf(const QString& format)
    {
        if (m_images.contains(format))
            return m_images.value(format);
        const QString out = path(QStringLiteral("sources/game.%1").arg(format));
        QJsonObject p{{QStringLiteral("source"), m_game}, {QStringLiteral("output"), out}};
        if (format.startsWith(u"ffpfs"))
            p.insert(QStringLiteral("format"), format);
        // The source at a low level, so level 9 has something to gain too.
        auto r = m_env->run(buildKind(format), p, {{pfs::keys::kCompressionLevel, 1}});
        if (!r.ok() || !QFileInfo(out).isFile()) {
            qWarning() << "could not build the source" << format << describe(r);
            return {};
        }
        m_images.insert(format, out);
        return out;
    }
    QJsonObject params(const QString& source, const QString& output, const QStringList& keep = {QStringLiteral("en")})
    {
        return {{QStringLiteral("source"), source}, {QStringLiteral("output"), output}, {QStringLiteral("keep"), QJsonArray::fromStringList(keep)}};
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_root.isValid());
        fwtest::isolateAppData(m_root);
        m_env = std::make_unique<Env>(path(QStringLiteral("env")));
        m_game = path(QStringLiteral("dumps/PPSA04243"));
        QVERIFY(makeGame(m_game));
    }

    // What the job and the sheet see before anything is extracted: the
    // languages inside each image, by code and size, and the room it needs.
    void scanLooksInsideEveryFormat()
    {
        const QStringList want{QStringLiteral("en"), QStringLiteral("fr"), QStringLiteral("ja")};
        for (const QString& f : {QStringLiteral("exfat"), QStringLiteral("ffpkg"), QStringLiteral("ffpfsc")}) {
            const QString img = imageOf(f);
            QVERIFY(!img.isEmpty());
            auto s = integration::scanForSmaller(img);
            QVERIFY2(s.ok(), qPrintable(s.ok() ? QString() : s.error().toLogString()));
            QCOMPARE(s->format, f);
            QVERIFY(s->contentKnown);
            QCOMPARE(s->codes(), want);
            QCOMPARE(s->bytesToRemove({QStringLiteral("en")}), 7 * kMiB);
            QCOMPARE(s->toRemove({QStringLiteral("en")}),
                     (QStringList{QStringLiteral("audio/ja"), QStringLiteral("data/fr-FR"), QStringLiteral("data/ja-JP")}));
            QCOMPARE(s->sourceBytes, QFileInfo(img).size());
            QVERIFY(s->contentBytes > 8 * kMiB);
            // Temp and output on one drive here: one need, all of it.
            const auto e = integration::estimateSmaller(*s, {QStringLiteral("en")}, f, path(QStringLiteral("out")),
                                                        path(QStringLiteral("tmp")), true);
            QCOMPARE(e.removed, 7 * kMiB);
            QCOMPARE(int(e.drives.size()), 1);
            QCOMPARE(e.drives.front().bytes, e.extracted + e.output + e.backup);
            QVERIFY(!e.packageMayFail);
        }
        auto folder = integration::scanForSmaller(m_game);
        QVERIFY(folder.ok());
        QCOMPARE(folder->format, QStringLiteral("folder"));
        QCOMPARE(folder->codes(), want);
        QCOMPARE(integration::smallerTargetFormat(m_game), QStringLiteral("ffpfsc"));
        QCOMPARE(integration::smallerDefaultOutput(imageOf(QStringLiteral("exfat")), path(QStringLiteral("sources"))),
                 path(QStringLiteral("sources/game (smaller).exfat")));
        // A package over the size Sony's tool has failed on is said, never refused.
        integration::SmallerScan big;
        big.format = QStringLiteral("pkg");
        big.sourceBytes = 170LL * 1000 * 1000 * 1000;
        big.contentBytes = 2 * big.sourceBytes;
        QVERIFY(integration::estimateSmaller(big, {QStringLiteral("en")}, QStringLiteral("pkg"), path(QStringLiteral("out")),
                                             path(QStringLiteral("tmp")), true)
                    .packageMayFail);
    }

    void eachFormatComesBackSmaller_data()
    {
        QTest::addColumn<QString>("format");
        for (const char* f : {"exfat", "ffpkg", "ffpfs", "ffpfsc"})
            QTest::newRow(f) << QString::fromLatin1(f);
    }

    void eachFormatComesBackSmaller()
    {
        QFETCH(QString, format);
        const QString src = imageOf(format);
        QVERIFY(!src.isEmpty());
        const QByteArray before = sha(src);
        const QString outDir = freshDir(QStringLiteral("out-%1").arg(format));
        const QString out = QDir(outDir).filePath(QStringLiteral("game.%1").arg(format));
        auto r = m_env->run(integration::kSmallerJob, params(src, out));
        QVERIFY2(r.ok(), qPrintable(describe(r)));
        QCOMPARE(r->verification, Verification::Passed);
        QVERIFY2(QFileInfo(out).isFile(), qPrintable(entriesOf(outDir).join(u", ")));
        QVERIFY2(QFileInfo(out).size() < QFileInfo(src).size(),
                 qPrintable(QStringLiteral("%1 -> %2").arg(QFileInfo(src).size()).arg(QFileInfo(out).size())));
        QCOMPARE(sha(src), before); // the source is only read

        // Every file of the game is there but the languages not kept.
        QStringList want = imageFiles(src);
        want.removeIf([](const QString& p) { return p.contains(QStringLiteral("ja")) || p.contains(QStringLiteral("fr-FR")); });
        QCOMPARE(imageFiles(out), want);
        QVERIFY(want.contains(QStringLiteral("data/en-US/text.bin")));
        QVERIFY(want.contains(QStringLiteral("audio/en/vo.bin")));

        // The removed files, in a ZIP next to it; nothing else there.
        const QString zip = r->details.value(QStringLiteral("backupZip")).toString();
        QCOMPARE(QFileInfo(zip).fileName(), QStringLiteral("game (removed languages).zip"));
        QCOMPARE(entriesOf(outDir), (QStringList{QStringLiteral("game (removed languages).zip"), QStringLiteral("game.%1").arg(format)}));
        QVERIFY(r->outputs.contains(out) && r->outputs.contains(zip));
        zip::Reader z;
        QVERIFY(z.open(zip).ok());
        QStringList names;
        for (const auto& e : z.entries())
            if (!e.isDirectory())
                names << e.name;
        names.sort();
        QCOMPARE(names, (QStringList{QStringLiteral("audio/ja/vo.bin"), QStringLiteral("data/fr-FR/text.bin"),
                                     QStringLiteral("data/ja-JP/text.bin"), QStringLiteral("farewell-language-strip.json")}));
        QCOMPARE(r->details.value(QStringLiteral("removedItems")).toInt(), 3);
        QCOMPARE(qint64(r->details.value(QStringLiteral("removedBytes")).toDouble()), 7 * kMiB);
        QVERIFY(r->summary.startsWith(QStringLiteral("Made game.%1 smaller").arg(format)));
    }

    // The promise of the restore ZIP: the smaller image, extracted, with the
    // ZIP put back through Library › Languages › Restore, is the game the
    // source image holds: the same files, byte for byte, and nothing more.
    void theZipPutsBackExactlyWhatWasRemoved_data() { eachFormatComesBackSmaller_data(); }

    void theZipPutsBackExactlyWhatWasRemoved()
    {
        QFETCH(QString, format);
        const QString src = imageOf(format);
        QVERIFY(!src.isEmpty());
        const QString dir = freshDir(QStringLiteral("back-%1").arg(format));
        const QString out = QDir(dir).filePath(QStringLiteral("small/game.%1").arg(format));
        QDir().mkpath(QFileInfo(out).absolutePath());
        auto r = m_env->run(integration::kSmallerJob, params(src, out));
        QVERIFY2(r.ok(), qPrintable(describe(r)));
        const QString zip = r->details.value(QStringLiteral("backupZip")).toString();
        QVERIFY(QFileInfo(zip).isFile());

        const auto extract = [&](const QString& image, const QString& to) {
            return m_env->run(integration::kGameExtractJob, {{QStringLiteral("source"), image}, {QStringLiteral("output"), to}});
        };
        const QString original = QDir(dir).filePath(QStringLiteral("original"));
        const QString smaller = QDir(dir).filePath(QStringLiteral("smaller"));
        auto a = extract(src, original);
        QVERIFY2(a.ok(), qPrintable(describe(a)));
        auto b = extract(out, smaller);
        QVERIFY2(b.ok(), qPrintable(describe(b)));
        const auto want = treeHashes(original);
        const auto without = treeHashes(smaller);
        QVERIFY(want.size() > without.size());

        // What the ZIP holds is what is missing, with the original bytes.
        zip::Reader z;
        QVERIFY(z.open(zip).ok());
        QStringList inZip;
        for (const auto& e : z.entries())
            if (!e.isDirectory() && e.name != u"farewell-language-strip.json")
                inZip << e.name;
        inZip.sort();
        QStringList missing;
        for (auto it = want.cbegin(); it != want.cend(); ++it)
            if (!without.contains(it.key()))
                missing << it.key();
        QCOMPARE(inZip, missing);
        for (auto it = without.cbegin(); it != without.cend(); ++it)
            QCOMPARE(it.value(), want.value(it.key())); // what stayed is unchanged

        auto restored = m_env->run(QStringLiteral("tools.languages.restore"),
                                   {{QStringLiteral("backupZip"), zip}, {QStringLiteral("gameRoot"), smaller}});
        QVERIFY2(restored.ok(), qPrintable(describe(restored)));
        QCOMPARE(restored->details.value(QStringLiteral("restored")).toInt(), int(missing.size()));
        QCOMPARE(restored->details.value(QStringLiteral("skippedExisting")).toInt(), 0);
        const auto after = treeHashes(smaller);
        QCOMPARE(after.keys(), want.keys());
        for (auto it = want.cbegin(); it != want.cend(); ++it)
            QVERIFY2(after.value(it.key()) == it.value(), qPrintable(it.key()));
        QCOMPARE(treeHashes(original), want);
    }

    // FFPFSC: the chosen level reaches the build (level 1 source, level 9 out),
    // and dropping the ZIP leaves only the image.
    void levelAndNoZip()
    {
        const QString src = imageOf(QStringLiteral("ffpfsc"));
        const QString outDir = freshDir(QStringLiteral("out-nozip"));
        const QString out = QDir(outDir).filePath(QStringLiteral("game.ffpfsc"));
        QJsonObject p = params(src, out, {QStringLiteral("en"), QStringLiteral("ja"), QStringLiteral("fr")});
        p.insert(QStringLiteral("keepBackup"), false);
        p.insert(QStringLiteral("level"), 9);
        auto r = m_env->run(integration::kSmallerJob, p);
        QVERIFY2(r.ok(), qPrintable(describe(r)));
        QCOMPARE(r->verification, Verification::Passed);
        QCOMPARE(entriesOf(outDir), QStringList{QStringLiteral("game.ffpfsc")});
        QCOMPARE(imageFiles(out), imageFiles(src)); // nothing removed: every language kept
        QCOMPARE(r->details.value(QStringLiteral("removedItems")).toInt(), 0);
        QVERIFY(!r->details.contains(QStringLiteral("backupZip")));
        // A level the format does not have is refused before anything runs.
        p.insert(QStringLiteral("level"), 0);
        auto bad = m_env->run(integration::kSmallerJob, p);
        QVERIFY(!bad.ok());
        QVERIFY2(bad.error().message.contains(QStringLiteral("level")), qPrintable(bad.error().toLogString()));
    }

    // A game folder becomes a compressed image without the languages; the
    // folder itself is never changed.
    void folderBecomesASmallerImage()
    {
        const auto before = treeHashes(m_game);
        const QString outDir = freshDir(QStringLiteral("out-folder"));
        const QString out = QDir(outDir).filePath(QStringLiteral("PPSA04243.ffpfsc"));
        auto r = m_env->run(integration::kSmallerJob, params(m_game, out));
        QVERIFY2(r.ok(), qPrintable(describe(r)));
        QCOMPARE(r->verification, Verification::Passed);
        QCOMPARE(treeHashes(m_game), before);
        QVERIFY(!imageFiles(out).contains(QStringLiteral("data/ja-JP/text.bin")));
        QVERIFY(imageFiles(out).contains(QStringLiteral("data/en-US/text.bin")));
        // The output may not be inside the game folder.
        auto inside = m_env->run(integration::kSmallerJob, params(m_game, QDir(m_game).filePath(QStringLiteral("x.ffpfsc"))));
        QVERIFY(!inside.ok());
    }

    void refusals()
    {
        const QString src = imageOf(QStringLiteral("exfat"));
        const QString outDir = freshDir(QStringLiteral("out-refused"));
        const QString out = QDir(outDir).filePath(QStringLiteral("game.exfat"));
        const auto refused = [&](const QJsonObject& p, const QString& words) {
            auto r = m_env->run(integration::kSmallerJob, p);
            if (r.ok()) {
                qWarning() << "not refused:" << p;
                return false;
            }
            if (!r.error().message.contains(words)) {
                qWarning() << "refused otherwise:" << r.error().toLogString();
                return false;
            }
            return entriesOf(outDir).isEmpty();
        };
        QVERIFY(refused(params(src, out, {}), QStringLiteral("at least one language")));
        QVERIFY(refused(params(src, out, {QStringLiteral("de")}), QStringLiteral("None of the languages to keep")));
        // exFAT has no compression: keeping every language leaves nothing to gain.
        QVERIFY(refused(params(src, out, {QStringLiteral("en"), QStringLiteral("ja"), QStringLiteral("fr")}),
                        QStringLiteral("has no compression")));
        QVERIFY(refused(params(src, QDir(outDir).filePath(QStringLiteral("game.ffpkg"))), QStringLiteral("must end in .exfat")));
        QJsonObject other = params(src, out);
        other.insert(QStringLiteral("format"), QStringLiteral("ffpfsc"));
        QVERIFY(refused(other, QStringLiteral("Use Convert")));
        QVERIFY(refused(params(src, src), QStringLiteral("cannot replace its source")));
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
        // The same file, spelled in other letters: the drive tells no difference.
        const QString shouted = QFileInfo(src).absolutePath() + u'/' + QFileInfo(src).completeBaseName().toUpper() + QStringLiteral(".exfat");
        QVERIFY(shouted != src);
        QJsonObject over = params(src, shouted);
        over.insert(QStringLiteral("replaceExisting"), true);
        QVERIFY(refused(over, QStringLiteral("cannot replace its source")));
        const QString suggested = integration::smallerDefaultOutput(shouted.chopped(6) + QStringLiteral(".EXFAT"), {}, {});
        QVERIFY2(suggested.contains(QStringLiteral("(smaller)")), qPrintable(suggested));
#endif
        QVERIFY(fwtest::writeTextFile(path(QStringLiteral("x.zstd")), "zstd"));
        QVERIFY(refused(params(path(QStringLiteral("x.zstd")), out), QStringLiteral("zstd packs")));
        // An existing output is replaced only when that was asked for.
        QVERIFY(fwtest::writeTextFile(out, "mine"));
        auto kept = m_env->run(integration::kSmallerJob, params(src, out));
        QVERIFY(!kept.ok() && kept.error().code == ErrorCode::AlreadyExists);
        QCOMPARE(QFile(out).size(), qint64(4));
        QFile::remove(out);
    }

    // The room for the extracted copy, the output and the ZIP is checked
    // before anything is written.
    void refusesEarlyWhenSpaceIsShort()
    {
        const QString src = imageOf(QStringLiteral("ffpkg"));
        const QString outDir = freshDir(QStringLiteral("out-space"));
        const QString temp = freshDir(QStringLiteral("temp-space"));
        auto r = m_env->run(integration::kSmallerJob, params(src, QDir(outDir).filePath(QStringLiteral("game.ffpkg"))),
                            {{general::keys::kFreeSpaceMarginMiB, qint64(1) << 30}}, {}, {}, temp);
        QVERIFY(!r.ok());
        QCOMPARE(r.error().code, ErrorCode::InsufficientSpace);
        QVERIFY2(entriesOf(temp).isEmpty(), qPrintable(entriesOf(temp).join(u", "))); // nothing extracted
        QVERIFY(entriesOf(outDir).isEmpty());
    }

    void cancelInEveryStage_data()
    {
        QTest::addColumn<QString>("format");
        QTest::addColumn<int>("phase");
        for (const char* f : {"ffpkg", "ffpfsc"})
            for (int phase = 0; phase < 3; ++phase)
                QTest::addRow("%s-%d", f, phase) << QString::fromLatin1(f) << phase;
    }

    void cancelInEveryStage()
    {
        QFETCH(QString, format);
        QFETCH(int, phase);
        const QString src = imageOf(format);
        const QByteArray before = sha(src);
        const QString outDir = freshDir(QStringLiteral("out-cancel"));
        const QString out = QDir(outDir).filePath(QStringLiteral("game.%1").arg(format));
        CancellationSource cancel;
        bool cancelled = false;
        auto r = m_env->run(integration::kSmallerJob, params(src, out), {},
                            [&](const ProgressSnapshot& s) {
                                // Once the stage has begun its work.
                                if (!cancelled && s.phaseIndex == phase && (phase == 1 || s.overallFraction > 0.0)) {
                                    cancelled = true;
                                    cancel.cancel();
                                }
                            },
                            cancel.token());
        QVERIFY(cancelled);
        QVERIFY2(!r.ok() && r.error().isCancelled(), qPrintable(describe(r)));
        QVERIFY2(entriesOf(outDir).isEmpty(), qPrintable(entriesOf(outDir).join(u", "))); // no image, no ZIP, no work folder
        QCOMPARE(sha(src), before);
    }

    // .pkg in, .pkg out through the stand-in prospero-pub-cmd (MOCK: says
    // nothing about Sony's real tool or the console).
    void packageThroughTheStandInPublisher()
    {
        qunsetenv("SCE_PROSPERO_PUBTOOLS");
        const QString sysTemp = path(QStringLiteral("sys-temp")), programData = path(QStringLiteral("program-data"));
        QVERIFY(QDir().mkpath(sysTemp) && QDir().mkpath(programData));
        for (const char* v : {"TMP", "TEMP", "TMPDIR"})
            setEnvW(v, QDir::toNativeSeparators(sysTemp));
        setEnvW("ProgramData", QDir::toNativeSeparators(programData));

        // Without the user's tools a package is refused before anything runs,
        // in the engine's own words.
        const QString pkgDir = freshDir(QStringLiteral("pkg-src"));
        QVERIFY(fwtest::writeTextFile(QDir(pkgDir).filePath(QStringLiteral("game.pkg")), "not a package"));
        auto noTools = m_env->run(integration::kSmallerJob, params(QDir(pkgDir).filePath(QStringLiteral("game.pkg")), pkgDir));
        QVERIFY(!noTools.ok());
        QCOMPARE(noTools.error().code, ErrorCode::DependencyMissing);

        const QString tools = path(QStringLiteral("tools"));
        QVERIFY(QDir().mkpath(QDir(tools).filePath(QStringLiteral("toolchain/ext"))));
        QVERIFY(QFile::copy(QStringLiteral(FW_FAKE_PUBCMD), QDir(tools).filePath(QStringLiteral("toolchain/prospero-pub-cmd.exe"))));
        QVERIFY(QFile::copy(QStringLiteral(FW_FAKE_PUBCMD), QDir(tools).filePath(QStringLiteral("prospero-dds2png.exe"))));
        QVERIFY(put(tools, QStringLiteral("toolchain/libScePubTools.dll"), ""));
        QVERIFY(m_env->store->setValue(fpkg::keys::kPubToolsPath, tools).ok());
        const QVariantMap keepProject{{fpkg::keys::kKeepIntermediate, true}, {fpkg::keys::kPlayGoChunkCount, 4}};

        // The source package (built by the stand-in from the game).
        auto built = m_env->run(QStringLiteral("fpkg.build"), {{QStringLiteral("source"), m_game}, {QStringLiteral("output"), pkgDir}},
                                keepProject);
        QVERIFY2(built.ok(), qPrintable(describe(built)));
        QStringList pkgs = QDir(pkgDir).entryList({QStringLiteral("*.pkg")}, QDir::Files);
        pkgs.removeAll(QStringLiteral("game.pkg"));
        QCOMPARE(pkgs.size(), 1);
        const QString pkg = QDir(pkgDir).filePath(pkgs.first());
        const QByteArray before = sha(pkg);

        // The stand-in's img_extract writes a fixed tree; these are the game's languages.
        qputenv("FAKE_PUBCMD_EXTRACT_FILES", "Data/en-US/text.bin:4000;Data/ja-JP/text.bin:5000;Data/fr-FR/text.bin:3000");
        const QString log = path(QStringLiteral("pubcmd.log"));
        setEnvW("FAKE_PUBCMD_LOG", log);
        const QString outDir = freshDir(QStringLiteral("out-pkg"));
        auto r = m_env->run(integration::kSmallerJob, params(pkg, outDir), keepProject);
        qunsetenv("FAKE_PUBCMD_EXTRACT_FILES");
        qunsetenv("FAKE_PUBCMD_LOG");
        QVERIFY2(r.ok(), qPrintable(describe(r)));
        QVERIFY(r->verification != Verification::Failed);
        QCOMPARE(sha(pkg), before);
        const QStringList newPkgs = QDir(outDir).entryList({QStringLiteral("*.pkg")}, QDir::Files);
        QCOMPARE(newPkgs.size(), 1);
        // The project handed to img_create has the kept language only.
        const QStringList gp5s = QDir(outDir).entryList({QStringLiteral("*.gp5")}, QDir::Files);
        QCOMPARE(gp5s.size(), 1);
        auto project = fpkg::readGp5(QDir(outDir).filePath(gp5s.first()));
        QVERIFY2(project.ok(), project.ok() ? "" : qPrintable(project.error().toLogString()));
        QStringList dst;
        for (const fpkg::Gp5FileEntry& e : project->files)
            dst << e.dst;
        QVERIFY2(dst.contains(QStringLiteral("Data/en-US/text.bin")), qPrintable(dst.join(u", ")));
        QVERIFY2(dst.contains(QStringLiteral("Data/shared.pak")), qPrintable(dst.join(u", ")));
        for (const QString& d : dst)
            QVERIFY2(!d.startsWith(u"Data/ja-JP") && !d.startsWith(u"Data/fr-FR"), qPrintable(d));
        // Maximum compression unless asked otherwise.
        QFile runs(log);
        QVERIFY(runs.open(QIODevice::ReadOnly));
        const QByteArray lines = runs.readAll();
        QVERIFY2(lines.contains("img_create") && lines.contains("--compression_level") && lines.contains("\"9\""),
                 lines.constData());
        QVERIFY(QFileInfo::exists(r->details.value(QStringLiteral("backupZip")).toString()));
        QCOMPARE(r->details.value(QStringLiteral("removedItems")).toInt(), 2);
    }
};

QTEST_GUILESS_MAIN(TstMakeSmaller)
#include "tst_make_smaller.moc"
