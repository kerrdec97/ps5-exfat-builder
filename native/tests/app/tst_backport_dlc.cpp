// Add DLC of the Backport tab (PS5 Backport GUI 0.3.6-test9, dlc.py ported in
// app/backport/BackportDlc) and the job keys test5 reads: the "dlc" job, the
// fakelib job's omit_appcontent / game_dir, the GTA VI title-package result.
// Everything here is MOCK: canned web pages, synthetic folders and ZIPs, and
// the fake worker (fw_test_helper --worker). Nothing reaches a web site.

#include "app/backport/BackportDlc.h"
#include "app/backport/BackportHost.h"
#include "app/pages/BackportPage.h"
#include "core/Zip.h"
#include "support/TestSupport.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>

using namespace fw;
using namespace fw::bp;

namespace {

const QString kBase = QStringLiteral("EP1234-PPSA01234_00-GAMEBASE00000001");
const QString kDlcA = QStringLiteral("EP1234-PPSA01234_00-MAPPACK000000001");
const QString kDlcB = QStringLiteral("EP1234-PPSA01234_00-CARPACK000000002");
const QString kPass = QStringLiteral("EP1234-PPSA01234_00-SEASONPASS000003");
const QString kOtherRegion = QStringLiteral("UP9999-PPSA01234_00-MAPPACK000000001");

QByteArray param(const QString& cid, const QString& title)
{
    return QJsonDocument(QJsonObject{{QStringLiteral("contentId"), cid},
                                     {QStringLiteral("contentVersion"), QStringLiteral("01.000.000")},
                                     {QStringLiteral("localizedParameters"),
                                      QJsonObject{{QStringLiteral("defaultLanguage"), QStringLiteral("en-GB")},
                                                  {QStringLiteral("en-GB"), QJsonObject{{QStringLiteral("titleName"), title}}}}}})
        .toJson();
}

bool write(const QString& path, const QByteArray& data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
}

// Pages as the two sites send them, cut to what dlc.py reads.
QByteArray prosperoPage()
{
    return QByteArrayLiteral("<html><p><strong>Content ID </strong> ") + kBase.toUtf8()
        + QByteArrayLiteral("</p><div id=\"dynac\" class=\"x\" data-key=\"0123456789abcdef0123\"></div></html>");
}
QByteArray prosperoList()
{
    return QJsonDocument(QJsonObject{{QStringLiteral("items"),
                                      QJsonArray{QJsonObject{{QStringLiteral("contentid"), kDlcA.toLower()},
                                                             {QStringLiteral("name"), QStringLiteral("Map\tPack\u2028One")},
                                                             {QStringLiteral("filesize"), QStringLiteral("1.2 GB")}},
                                                 QJsonObject{{QStringLiteral("contentid"), QStringLiteral("EP1234-PPSA99999_00-NOTTHISGAME00001")},
                                                             {QStringLiteral("name"), QStringLiteral("Other game")}}}}})
        .toJson();
}
QByteArray storePage()
{
    const QJsonObject state{
        {QStringLiteral("props"),
         QJsonObject{{QStringLiteral("product"),
                      QJsonArray{QJsonObject{{QStringLiteral("__typename"), QStringLiteral("Product")}, {QStringLiteral("id"), kBase},
                                             {QStringLiteral("name"), QStringLiteral("The Game")},
                                             {QStringLiteral("storeDisplayClassification"), QStringLiteral("FULL_GAME")}},
                                 QJsonObject{{QStringLiteral("__typename"), QStringLiteral("Product")}, {QStringLiteral("id"), kDlcB},
                                             {QStringLiteral("name"), QStringLiteral("Car Pack")},
                                             {QStringLiteral("storeDisplayClassification"), QStringLiteral("ADD_ON_PACK")}},
                                 QJsonObject{{QStringLiteral("__typename"), QStringLiteral("Product")}, {QStringLiteral("id"), kPass},
                                             {QStringLiteral("name"), QStringLiteral("Season Pass")},
                                             {QStringLiteral("storeDisplayClassification"), QStringLiteral("SEASON_PASS")}},
                                 QJsonObject{{QStringLiteral("__typename"), QStringLiteral("Product")}, {QStringLiteral("id"), kDlcA},
                                             {QStringLiteral("name"), QStringLiteral("Map Pack (store name)")},
                                             {QStringLiteral("localizedStoreDisplayClassification"), QStringLiteral("Map")}}}}}}};
    return QByteArrayLiteral("<html><script id=\"x\" type=\"application/json\">") + QJsonDocument(state).toJson(QJsonDocument::Compact)
        + QByteArrayLiteral("</script><script type=\"application/json\">not json</script></html>");
}

struct FakeWeb {
    QStringList asked;
    QByteArray posted;
    bool prosperoDown = false;
    dlc::Fetch fetch()
    {
        return [this](const QString& url, const QByteArray* post, const QList<QPair<QByteArray, QByteArray>>& headers) -> QPair<int, QByteArray> {
            asked << url;
            if (url == QLatin1String("https://www.prosperopatches.com/PPSA01234"))
                return prosperoDown ? QPair<int, QByteArray>{-1, QByteArrayLiteral("TimeoutError: timed out")}
                                    : QPair<int, QByteArray>{200, prosperoPage()};
            if (url == QLatin1String("https://www.prosperopatches.com/api/internal/loadac")) {
                posted = post ? *post : QByteArray();
                bool json = false;
                for (const auto& h : headers)
                    json = json || (h.first == "Content-Type" && h.second == "application/json");
                return json ? QPair<int, QByteArray>{200, prosperoList()} : QPair<int, QByteArray>{400, {}};
            }
            if (url == QStringLiteral("https://store.playstation.com/en-gb/product/") + kBase)
                return {200, storePage()};
            return {404, {}};
        };
    }
};

} // namespace

class TestBackportDlc : public QObject {
    Q_OBJECT
private slots:
    void initTestCase()
    {
        // Online lookups are refused in tests whatever the fetch: FW_OFFLINE.
        QVERIFY(!dlc::onlineAllowed());
    }

    void contentAndTitleIds()
    {
        QVERIFY(dlc::isContentId(kBase));
        QVERIFY(!dlc::isContentId(kBase.toLower()));
        QVERIFY(!dlc::isContentId(kBase.left(35)));
        QVERIFY(dlc::isTitleId(QStringLiteral("PPSA01234")));
        QVERIFY(!dlc::isTitleId(QStringLiteral("PPSA0123")));
        QCOMPARE(dlc::parseQuery(QStringLiteral("  ppsa01234 ")), (QPair<QString, QString>{QStringLiteral("PPSA01234"), QString()}));
        QCOMPARE(dlc::parseQuery(QStringLiteral("https://store.playstation.com/en-gb/product/") + kBase.toLower()),
                 (QPair<QString, QString>{QStringLiteral("PPSA01234"), kBase}));
        QCOMPARE(dlc::parseQuery(QStringLiteral("XPPSA01234")), (QPair<QString, QString>{})); // a letter before it
        QCOMPARE(dlc::parseQuery(QStringLiteral("PPSA012345")), (QPair<QString, QString>{})); // a sixth digit
        QCOMPARE(dlc::parseQuery(QString()), (QPair<QString, QString>{}));
    }

    void paramJsonIdentity()
    {
        dlc::Identity id = dlc::paramIdentity(QByteArray("\xEF\xBB\xBF") + param(kBase.toLower(), QStringLiteral("  The Game ")));
        QCOMPARE(id.contentId, kBase);
        QCOMPARE(id.titleId, QStringLiteral("PPSA01234")); // from the content ID
        QCOMPARE(id.title, QStringLiteral("The Game"));
        QCOMPARE(id.version, QStringLiteral("01.000.000"));
        id = dlc::paramIdentity(R"({"titleId":"ppsa05555","localizedParameters":{"en-US":{"titleName":"US name"}}})");
        QCOMPARE(id.titleId, QStringLiteral("PPSA05555"));
        QVERIFY(id.contentId.isEmpty());
        QCOMPARE(id.title, QStringLiteral("US name")); // no defaultLanguage: en-US
        QVERIFY(dlc::paramIdentity("not json").titleId.isEmpty());
    }

    void iniEntries()
    {
        const QString text = QStringLiteral("# dlc_emu.ini made by someone\r\n"
                                            "; Map Pack\r\n"
                                            "[PSAC]\r\n"
                                            "content_id=%1\r\n"
                                            "mountable=false\r\n"
                                            "\n"
                                            "Car Pack\n"
                                            "[psac]\n"
                                            "content_id = %2\n"
                                            "mount_point=/app0/addcont0\n"
                                            "[PSAC]\n"
                                            "content_id=not-an-id\n"
                                            "[PSAC]\n"
                                            "name=Named by key\n"
                                            "content_id=%3\n")
                                 .arg(kDlcA, kDlcB.toLower(), kPass);
        const std::vector<dlc::IniEntry> e = dlc::parseIni(text);
        QCOMPARE(e.size(), size_t(3));
        QCOMPARE(e[0].name, QStringLiteral("Map Pack"));
        QCOMPARE(e[0].contentId, kDlcA);
        QCOMPARE(e[1].section, QStringLiteral("PSAC"));
        QCOMPARE(e[1].name, QStringLiteral("Car Pack")); // a bare name line
        QCOMPARE(e[1].contentId, kDlcB.toLower());     // as written; offlineFind upper-cases it
        QCOMPARE(e[1].mountPoint, QStringLiteral("/app0/addcont0"));
        QCOMPARE(e[2].name, QStringLiteral("Named by key"));
    }

    // An existing dlc_emu.ini keeps what it sets: section type, settings,
    // entries without a content ID; what dlc_emu 0.3 would not read is named.
    void anExistingIniKeepsItsSettings()
    {
        const QString key = QStringLiteral("00112233445566778899AABBCCDDEEFF");
        const QString text = QStringLiteral("\uFEFF[PSAC] ; first\ncontent_id=%1\nentitlement_key=%3\ndownload_status=NO_EXTRA_DATA\n"
                                            "# Cars\n[PSAL]\ncontent_id=%2\ncolour=red\n"
                                            "# Coins\n[PSAC]\nentitlement_label=COINS\nconsumable=true\nmount_point=/app0/dlc1\n"
                                            "[PSVC]\ncontent_id=%2\n[PSAC]\ncontent_id=EP12\n[PSAC]\nmountable=true\n")
                                 .arg(kDlcA.toLower(), kDlcB, key);
        const dlc::IniRead r = dlc::iniEntries(text);
        QCOMPARE(r.entries.size(), size_t(2));
        QCOMPARE(r.entries[0].contentId, kDlcA);
        QVERIFY(r.entries[0].hasKey() && r.entries[0].hasOwnSettings());
        QCOMPARE(r.entries[1].section, QStringLiteral("PSAL"));
        QCOMPARE(r.entries[1].name, QStringLiteral("Cars"));
        QVERIFY(!r.entries[1].hasKey() && r.entries[1].hasOwnSettings());
        QCOMPARE(r.notes, (QStringList{QStringLiteral("dlc_emu.ini: colour of CARPACK000000002 is not a dlc_emu 0.3 setting and is left out (dlc_emu "
                                                      "skips an entry that has one)"),
                                       QStringLiteral("dlc_emu.ini: [PSVC] is not a dlc_emu 0.3 section, so CARPACK000000002 is left out"),
                                       QStringLiteral("dlc_emu.ini: EP12 is not a 36-character content ID, so it is left out"),
                                       QStringLiteral("dlc_emu.ini: an entry without a content ID is not a 36-character content ID, so it is left out")}));
        // What the worker's job gets (worker.dlc_job: entries and kept).
        QCOMPARE(r.entries[0].toJob(),
                 (QJsonObject{{QStringLiteral("content_id"), kDlcA}, {QStringLiteral("name"), QString()}, {QStringLiteral("mount_point"), QString()},
                              {QStringLiteral("section"), QStringLiteral("PSAC")},
                              {QStringLiteral("settings"), QJsonObject{{QStringLiteral("entitlement_key"), key},
                                                                       {QStringLiteral("download_status"), QStringLiteral("NO_EXTRA_DATA")}}}}));
        QCOMPARE(dlc::keptJob(r.kept),
                 (QJsonArray{QJsonObject{{QStringLiteral("section"), QStringLiteral("PSAC")}, {QStringLiteral("name"), QStringLiteral("Coins")},
                                         {QStringLiteral("settings"), QJsonObject{{QStringLiteral("entitlement_label"), QStringLiteral("COINS")},
                                                                                  {QStringLiteral("consumable"), QStringLiteral("true")},
                                                                                  {QStringLiteral("mount_point"), QStringLiteral("/app0/dlc1")}}}}}));
        // The key is never shown, only that one is set.
        QVERIFY(dlc::entryText(r.entries[0]).endsWith(QStringLiteral("entitlement key")));
        QVERIFY(dlc::entryText(r.entries[1]).endsWith(QStringLiteral("own settings")));
        const QString tip = dlc::entryTip(r.entries[0]);
        QVERIFY2(tip.endsWith(QStringLiteral("Kept from the dlc_emu.ini: [PSAC] entitlement_key=(set), download_status=NO_EXTRA_DATA")), qPrintable(tip));
        QVERIFY(!tip.contains(key));
    }

    // The package's own list through findDlc: settings survive the store's
    // copy of an entry, another region's entries are said with what to do.
    void theOwnListSurvivesTheSearch()
    {
        QTemporaryDir root;
        const QString game = root.filePath(QStringLiteral("game"));
        QVERIFY(write(game + QStringLiteral("/sce_sys/param.json"), param(kBase, QStringLiteral("The Game"))));
        QVERIFY(write(game + QStringLiteral("/dlc_emu.ini"),
                      QStringLiteral("[PSAL]\ncontent_id=%1\nentitlement_key=AB\n[PSAC]\ncontent_id=UP9999-PPSA01234_00-REGIONONLY000001\n"
                                     "[PSAC]\nlabel=SERVICE\n")
                          .arg(kDlcA)
                          .toUtf8()));
        FakeWeb web;
        const auto r = dlc::findDlc(QString(), {game, game}, true, web.fetch());
        QVERIFY(r.ok());
        const dlc::Found& f = r.value();
        const auto a = std::find_if(f.entries.begin(), f.entries.end(), [](const dlc::Entry& e) { return e.contentId == kDlcA; });
        QVERIFY(a != f.entries.end());
        QCOMPARE(a->name, QStringLiteral("Map Pack (store name)"));
        QCOMPARE(a->section, QStringLiteral("PSAL"));
        QVERIFY(a->hasKey());
        QCOMPARE(f.kept.size(), size_t(1)); // once, though the folder was read twice
        const QString lost = QStringLiteral("the package's dlc_emu.ini lists 1 DLC with another store region's content ID (UP9999, this game is EP1234): "
                                            "left out. If they belong to this copy of the game, add them with \"Read a dlc_emu.ini\u2026\".");
        QVERIFY2(f.warnings.contains(lost), qPrintable(f.warnings.join(u'\n')));
        const QString status = dlc::statusText(f);
        QVERIFY2(status.contains(QStringLiteral("\nFrom a dlc_emu.ini: 1 DLC keep their own settings (1 with an entitlement key); 1 other entry of it (no "
                                                "content ID) is kept as it is.\n")),
                 qPrintable(status));
        QVERIFY(status.contains(lost)); // whole: what to do is at its end
    }

    // "Read a dlc_emu.ini...": into the found list, or a new one.
    void readingAnIniTheUserPicks()
    {
        QTemporaryDir root;
        const QString ini = root.filePath(QStringLiteral("mine.ini"));
        QVERIFY(write(ini, QStringLiteral("\uFEFF[PSAC]\ncontent_id=%1\nentitlement_key=AB\n[PSAC]\ncontent_id=%2\n"
                                          "[PSAC]\ncontent_id=EP1234-PPSA99999_00-NOTTHISGAME00001\n")
                               .arg(kPass, kDlcB)
                               .toUtf8()));
        dlc::Found have;
        have.titleId = QStringLiteral("PPSA01234");
        dlc::Entry pass, map;
        pass.contentId = kPass;
        pass.name = QStringLiteral("Season Pass");
        pass.ticked = false;
        pass.reason = QStringLiteral("a season pass");
        map.contentId = kDlcA;
        have.entries = {map, pass};
        dlc::setTicks(have, {{map.label(), false}});
        QVERIFY(!have.entries[0].ticked);
        auto r = dlc::readIniFile(ini, have, QString(), {});
        QVERIFY2(r.ok(), qPrintable(r.ok() ? QString() : r.error().message));
        QCOMPARE(r.value().warnings, (QStringList{QStringLiteral("Read mine.ini: 1 DLC took its settings, 1 added."),
                                                  QStringLiteral("1 entry of that file belongs to another game and is not used")}));
        QCOMPARE(r.value().entries.size(), size_t(3));
        QCOMPARE(r.value().entries[2].contentId, kDlcA); // the user's own untick stays
        QVERIFY(!r.value().entries[2].ticked);
        const auto p = std::find_if(r.value().entries.begin(), r.value().entries.end(), [](const dlc::Entry& e) { return e.contentId == kPass; });
        QVERIFY(p->ticked && p->reason.isEmpty() && p->hasKey());
        QCOMPARE(p->sources, QStringList{QStringLiteral("the dlc_emu.ini you chose")});

        // Nothing found yet: the file itself names the game; then what is typed.
        r = dlc::readIniFile(ini, std::nullopt, QString(), {});
        QVERIFY(r.ok());
        QCOMPARE(r.value().titleId, QStringLiteral("PPSA01234"));
        QCOMPARE(r.value().entries.size(), size_t(2));
        r = dlc::readIniFile(ini, std::nullopt, QStringLiteral("PPSA05555"), {});
        QVERIFY(!r.ok());
        QCOMPARE(r.error().message, QStringLiteral("mine.ini was not read: That file has no dlc_emu entry for PPSA05555"));
        QVERIFY(write(ini, QByteArray(32 * 1024 + 1, '#')));
        QCOMPARE(dlc::readIniFile(ini, have, QString(), {}).error().message,
                 QStringLiteral("mine.ini was not read: That file is larger than the 32 KiB dlc_emu reads"));
        QVERIFY(write(ini, "[PSAC]\nlabel=X\n"));
        QCOMPARE(dlc::readIniFile(ini, std::nullopt, QString(), {}).error().message,
                 QStringLiteral("mine.ini was not read: Type the game's ID first, or press Find DLC"));

        // Mounting DLC data needs AppContent, also for an entry that is only kept.
        QVERIFY(!dlc::needsAppContent(have));
        have.kept.push_back({QStringLiteral("PSAC"), {}, {{QStringLiteral("label"), QStringLiteral("X")}, {QStringLiteral("mount_point"), QStringLiteral("/app0/dlc1")}}});
        QVERIFY(dlc::needsAppContent(have));
    }

    // A list or param.json too large to be one is not read, and that is said.
    void filesThatAreTooLargeAreNotRead()
    {
        QTemporaryDir root;
        const QString game = root.filePath(QStringLiteral("game"));
        QVERIFY(write(game + QStringLiteral("/dlc_emu.ini"), QByteArray((8 << 20) + 1, ' ')));
        QCOMPARE(dlc::offlineFind(game, QStringLiteral("PPSA01234")).notes,
                 QStringList{QStringLiteral("game could not be read completely: dlc_emu.ini is larger than 8 MiB; it is not read")});
        const QString zipPath = root.filePath(QStringLiteral("a.zip"));
        zip::Writer w;
        QVERIFY(w.open(zipPath).ok());
        QVERIFY(w.addData(QStringLiteral("dlc_emu.ini"), QByteArray((8 << 20) + 1, ' ')).ok());
        QVERIFY(w.finish().ok());
        QCOMPARE(dlc::offlineFind(zipPath, QStringLiteral("PPSA01234")).notes,
                 QStringList{QStringLiteral("a.zip could not be read completely: dlc_emu.ini in the ZIP is larger than 8 MiB; it is not read")});

        // A password-protected member (the flag set in both of its headers).
        const QString locked = root.filePath(QStringLiteral("b.zip"));
        zip::Writer l;
        QVERIFY(l.open(locked).ok());
        QVERIFY(l.addData(QStringLiteral("dlc_emu.ini"), "[PSAC]\n").ok());
        QVERIFY(l.finish().ok());
        QFile f(locked);
        QVERIFY(f.open(QIODevice::ReadWrite));
        QByteArray b = f.readAll();
        const qsizetype central = b.indexOf("PK\x01\x02");
        QVERIFY(central > 0);
        b[6] = char(b[6] | 1);
        b[central + 8] = char(b[central + 8] | 1);
        QVERIFY(f.seek(0) && f.write(b) == b.size());
        f.close();
        QCOMPARE(dlc::offlineFind(locked, QStringLiteral("PPSA01234")).notes,
                 QStringList{QStringLiteral("b.zip could not be read completely: the file dlc_emu.ini in the ZIP is password-protected (encrypted). This "
                                            "program cannot open a password-protected ZIP: make the ZIP again without a password")});
    }

    void contentIdsInAStream()
    {
        // IDs of this title only, whole (no letter or digit glued to either
        // end), first seen first, also across the reads' boundaries.
        const QByteArray data = QByteArray(100, 'x') + "|" + kDlcA.toLatin1() + "|junk|" + kDlcA.toLatin1() + "|" + kDlcB.toLatin1()
            + "|Z" + kPass.toLatin1() + "|" + kPass.toLatin1() + "9|EP1234-PPSA99999_00-NOTTHISGAME00001";
        qsizetype at = 0;
        const QStringList found = dlc::scanContentIds(
            [&](qint64) {
                const QByteArray piece = data.mid(at, 7); // small reads: every ID crosses a boundary
                at += piece.size();
                return piece;
            },
            QStringLiteral("PPSA01234"));
        QCOMPARE(found, (QStringList{kDlcA, kDlcB}));
        // The limit: nothing after the first n bytes is read.
        at = 0;
        QCOMPARE(dlc::scanContentIds([&](qint64) { const QByteArray p = data.mid(at, 50); at += p.size(); return p; },
                                     QStringLiteral("PPSA01234"), 100),
                 QStringList{});
    }

    void namesAreCleaned()
    {
        QCOMPARE(dlc::cleanName(QStringLiteral(" Map\tPack\u2028One \u00a0 \uff21 ")), QStringLiteral("Map Pack One A"));
        QCOMPARE(dlc::cleanName(QString(300, u'a')).size(), 120);
    }

    void aGameFolderAndItsZipAreSearched()
    {
        QTemporaryDir root;
        const QString game = root.filePath(QStringLiteral("PPSA01234 Game"));
        QVERIFY(write(game + QStringLiteral("/SCE_SYS/Param.JSON"), param(kBase, QStringLiteral("The Game"))));
        QVERIFY(write(game + QStringLiteral("/DLC_EMU.ini"), QStringLiteral("# Old list\n[PSAC]\ncontent_id=%1\n").arg(kDlcB.toLower()).toUtf8()));
        QVERIFY(write(game + QStringLiteral("/addcont0/sce_sys/param.json"), param(kDlcA, QStringLiteral("Map Pack data"))));
        QVERIFY(write(game + QStringLiteral("/addcont1/readme.txt"), "no param"));
        QVERIFY(write(game + QStringLiteral("/notdlc/sce_sys/param.json"), param(kPass, QStringLiteral("ignored"))));
        QVERIFY(write(game + QStringLiteral("/eboot.bin"), QByteArray("\x7f" "ELF....") + kPass.toLatin1() + "\0"));

        const dlc::Identity id = dlc::identity(game);
        QCOMPARE(id.contentId, kBase);
        const dlc::Offline off = dlc::offlineFind(game, QStringLiteral("PPSA01234"));
        QCOMPARE(off.entries.size(), size_t(3));
        QCOMPARE(off.entries[0].contentId, kDlcB); // the ini first, upper-cased
        QCOMPARE(off.entries[0].sources, QStringList{QStringLiteral("the package's dlc_emu.ini")});
        QCOMPARE(off.entries[1].contentId, kDlcA);
        QCOMPARE(off.entries[1].mountPoint, QStringLiteral("/app0/addcont0"));
        QCOMPARE(off.entries[1].name, QStringLiteral("Map Pack data"));
        QCOMPARE(off.entries[2].contentId, kPass);
        QCOMPARE(off.entries[2].sources, QStringList{QStringLiteral("eboot.bin")});
        QCOMPARE(off.notes.size(), 1);
        QVERIFY(off.notes.first().startsWith(QStringLiteral("addcont1 ")));

        // The same as a backport ZIP (names in other letter cases).
        const QString zipPath = root.filePath(QStringLiteral("PPSA01234 backport files.zip"));
        zip::Writer w;
        QVERIFY(w.open(zipPath).ok());
        QVERIFY(w.addData(QStringLiteral("sce_sys/param.json"), param(kBase, QStringLiteral("The Game"))).ok());
        QVERIFY(w.addData(QStringLiteral("Dlc_Emu.ini"), QStringLiteral("[PSAC]\ncontent_id=%1\n").arg(kDlcB).toUtf8()).ok());
        QVERIFY(w.addData(QStringLiteral("AddCont0/sce_sys/param.json"), param(kDlcA, QStringLiteral("Map Pack data"))).ok());
        QVERIFY(w.addData(QStringLiteral("EBOOT.BIN"), QByteArray(5000000, 'x') + kPass.toLatin1() + "\0").ok()); // past the first 4 MiB read
        QVERIFY(w.finish().ok());
        QCOMPARE(dlc::identity(zipPath).titleId, QStringLiteral("PPSA01234"));
        const dlc::Offline z = dlc::offlineFind(zipPath, QStringLiteral("PPSA01234"));
        QCOMPARE(z.entries.size(), size_t(3));
        QCOMPARE(z.entries[1].mountPoint, QStringLiteral("/app0/addcont0")); // the lower-case folder name, as dlc.py
        QCOMPARE(z.entries[2].contentId, kPass);
        QVERIFY(z.notes.isEmpty());
    }

    void theTwoSitesAreRead()
    {
        FakeWeb web;
        const dlc::Lookup pp = dlc::prosperoLookup(QStringLiteral("PPSA01234"), web.fetch());
        QCOMPARE(pp.found, kBase);
        QCOMPARE(pp.entries.size(), size_t(1)); // the other title's package is not this game's
        QCOMPARE(pp.entries[0].contentId, kDlcA);
        QCOMPARE(pp.entries[0].name, QStringLiteral("Map Pack One"));
        QCOMPARE(pp.entries[0].size, QStringLiteral("1.2 GB"));
        QCOMPARE(web.posted, QByteArray("{\"titleid\": \"PPSA01234\", \"key\": \"0123456789abcdef0123\"}"));

        const dlc::Lookup st = dlc::storeLookup(kBase, web.fetch());
        QCOMPARE(st.found, QStringLiteral("The Game"));
        QCOMPARE(st.entries.size(), size_t(3));
        QCOMPARE(st.entries[0].kind, QStringLiteral("Add On Pack")); // the classification, as str.title()
        QVERIFY(st.entries[0].ticked);
        QCOMPARE(st.entries[1].contentId, kPass);
        QVERIFY(!st.entries[1].ticked);
        QVERIFY(st.entries[1].reason.contains(QStringLiteral("season pass")));
        QCOMPARE(st.entries[2].kind, QStringLiteral("Map"));

        web.prosperoDown = true;
        const dlc::Lookup down = dlc::prosperoLookup(QStringLiteral("PPSA01234"), web.fetch());
        QVERIFY(down.entries.empty());
        QCOMPARE(down.warnings.size(), 1);
        QVERIFY(down.warnings.first().contains(QStringLiteral("could not be reached (TimeoutError")));
        // A page of another locale: Japan's prefix asks ja-jp.
        web.asked.clear();
        (void)dlc::storeLookup(QStringLiteral("JP0000-PPSA01234_00-GAMEBASE00000001"), web.fetch());
        QCOMPARE(web.asked, QStringList{QStringLiteral("https://store.playstation.com/ja-jp/product/JP0000-PPSA01234_00-GAMEBASE00000001")});
    }

    // PS5 Backport GUI 0.3.5-test6 (GTA VI, PPSA38500): a site that does
    // not list the game says so, not "answered HTTP 404"; a Store page without
    // any product on it is not "no add-ons"; a listed game without add-ons is.
    void sitesThatDoNotListTheGameSaySo()
    {
        const auto fetchOf = [](int status, const QByteArray& body) {
            return dlc::Fetch([status, body](const QString&, const QByteArray*, const QList<QPair<QByteArray, QByteArray>>&) {
                return QPair<int, QByteArray>{status, body};
            });
        };
        const dlc::Lookup pp = dlc::prosperoLookup(QStringLiteral("PPSA38500"), fetchOf(404, {}));
        QVERIFY(pp.entries.empty());
        QCOMPARE(pp.warnings, QStringList{QStringLiteral("ProsperoPatches has no page for PPSA38500")});
        // Another HTTP status is still named.
        QCOMPARE(dlc::prosperoLookup(QStringLiteral("PPSA38500"), fetchOf(503, {})).warnings,
                 QStringList{QStringLiteral("ProsperoPatches answered HTTP 503")});

        const QString cid = QStringLiteral("UP1004-PPSA38500_00-GAMEBASE00000001");
        const dlc::Lookup empty = dlc::storeLookup(cid, fetchOf(200, QByteArrayLiteral("<html><body>nothing</body></html>")));
        QCOMPARE(empty.warnings, QStringList{QStringLiteral("The PlayStation Store has no product page for %1 (en-us store)").arg(cid)});

        // The game itself is on the page, without add-ons.
        const QByteArray onlyGame = QByteArrayLiteral("<script type=\"application/json\">{\"p\":{\"__typename\":\"Product\",\"id\":\"")
            + cid.toLatin1() + QByteArrayLiteral("\",\"name\":\"The Game\"}}</script>");
        const dlc::Lookup game = dlc::storeLookup(cid, fetchOf(200, onlyGame));
        QCOMPARE(game.found, QStringLiteral("The Game"));
        QVERIFY(game.entries.empty());
        QCOMPARE(game.warnings, QStringList{QStringLiteral("The PlayStation Store lists the game but no add-ons for it")});
        // A page with add-ons has no warning.
        FakeWeb web;
        QVERIFY(dlc::storeLookup(kBase, web.fetch()).warnings.isEmpty());
    }

    void mergeRules()
    {
        auto entry = [](const QString& cid, const QString& name, const QString& source, bool ticked = true, const QString& reason = {}) {
            dlc::Entry e;
            e.contentId = cid;
            e.name = name;
            e.sources = {source};
            e.ticked = ticked;
            e.reason = reason;
            return e;
        };
        const std::vector<std::vector<dlc::Entry>> groups{
            {entry(kBase, QStringLiteral("game"), QStringLiteral("eboot.bin")), entry(kDlcA, {}, QStringLiteral("eboot.bin")),
             entry(kOtherRegion, {}, QStringLiteral("eboot.bin")), entry(QStringLiteral("EP1234-PPSA01234_00-ONLYINEBOOT00001"), {}, QStringLiteral("eboot.bin"))},
            {entry(kDlcA, QStringLiteral("zeta map"), QStringLiteral("Sony add-on package (ProsperoPatches)"))},
            {entry(kDlcA, QStringLiteral("Alpha Map"), QStringLiteral("PlayStation Store")),
             entry(kPass, QStringLiteral("Season Pass"), QStringLiteral("PlayStation Store"), false, QStringLiteral("a season pass")),
             entry(kDlcB, QStringLiteral("Beta Car"), QStringLiteral("PlayStation Store"))}};
        const std::vector<dlc::Entry> m = dlc::merge(groups, kBase, true);
        QCOMPARE(m.size(), size_t(4)); // the game and the other region's copy are gone
        QCOMPARE(m[0].contentId, kDlcA);
        QCOMPARE(m[0].name, QStringLiteral("Alpha Map")); // the store's name reads best
        QCOMPARE(m[0].sources.size(), 3);
        QVERIFY(m[0].ticked);
        QCOMPARE(m[1].contentId, kDlcB);
        QVERIFY(!m[2].ticked); // unticked ones after the ticked, by name ("ONLYINEBOOT00001" < "season pass")
        QCOMPARE(m[2].contentId, QStringLiteral("EP1234-PPSA01234_00-ONLYINEBOOT00001"));
        QVERIFY(m[2].reason.contains(QStringLiteral("eboot.bin")));
        QCOMPARE(m[3].contentId, kPass);
        QCOMPARE(m[3].reason, QStringLiteral("a season pass"));
        // Without the online lists an eboot.bin find is ticked.
        const std::vector<dlc::Entry> off = dlc::merge({groups[0]}, kBase, false);
        QCOMPARE(off.size(), size_t(2));
        QVERIFY(off[0].ticked && off[1].ticked);
    }

    void findDlcEndToEnd()
    {
        QTemporaryDir root;
        const QString game = root.filePath(QStringLiteral("game"));
        QVERIFY(write(game + QStringLiteral("/sce_sys/param.json"), param(kBase, QStringLiteral("The Game"))));
        QVERIFY(write(game + QStringLiteral("/eboot.bin"), QByteArray("..") + kDlcA.toLatin1() + "\0"));
        FakeWeb web;
        auto found = dlc::findDlc(QString(), {game}, true, web.fetch());
        QVERIFY2(found.ok(), qPrintable(found.ok() ? QString() : found.error().message));
        QCOMPARE(found.value().titleId, QStringLiteral("PPSA01234"));
        QCOMPARE(found.value().contentId, kBase);
        QCOMPARE(found.value().title, QStringLiteral("The Game"));
        QCOMPARE(found.value().sourcesOk, (QStringList{QStringLiteral("ProsperoPatches"), QStringLiteral("PlayStation Store")}));
        QCOMPARE(found.value().entries.size(), size_t(3)); // Map Pack, Car Pack, Season Pass
        QCOMPARE(web.asked.size(), 3);

        // Offline: the game's own files only, and nothing is asked.
        web.asked.clear();
        auto offline = dlc::findDlc(QStringLiteral("PPSA01234"), {game}, false, web.fetch());
        QVERIFY(offline.ok());
        QVERIFY(web.asked.isEmpty());
        QCOMPARE(offline.value().entries.size(), size_t(1));
        QVERIFY(offline.value().entries[0].ticked);

        // No ID anywhere: the user's sentence.
        auto none = dlc::findDlc(QString(), {root.filePath(QStringLiteral("nothing"))}, false, web.fetch());
        QVERIFY(!none.ok());
        QCOMPARE(none.error().code, ErrorCode::InvalidArgument);
        std::atomic_bool cancel{true};
        auto stopped = dlc::findDlc(QStringLiteral("PPSA01234"), {game}, true, web.fetch(), &cancel);
        QVERIFY(!stopped.ok() && stopped.error().isCancelled());
        // The real fetch refuses everything while FW_OFFLINE is set.
        QCOMPARE(dlc::httpFetch()(QStringLiteral("https://www.prosperopatches.com/PPSA01234"), nullptr, {}).first, -1);
        // ...and in a test program also without it (nothing is sent either way).
        const QByteArray offlineEnv = qgetenv("FW_OFFLINE");
        qunsetenv("FW_OFFLINE");
        const auto [code, why] = dlc::httpFetch()(QStringLiteral("https://www.prosperopatches.com/PPSA01234"), nullptr, {});
        qputenv("FW_OFFLINE", offlineEnv.isEmpty() ? QByteArray("1") : offlineEnv);
        QCOMPARE(code, -1);
        QVERIFY(why.contains("test program"));
        QCOMPARE(dlc::httpFetch()(QStringLiteral("http://www.prosperopatches.com/PPSA01234"), nullptr, {}).first, -1); // not https
    }

    // The keys worker.dlc_job (0.3.5-test5) reads, as the page sends them, and
    // the file the worker gets (through the fake worker: MOCK).
    void theDlcJob()
    {
        pages::BackportPage::DlcChoice c;
        c.titleId = QStringLiteral("PPSA01234");
        dlc::Entry e;
        e.contentId = kDlcA;
        e.name = QStringLiteral("Map Pack");
        e.mountPoint = QStringLiteral("/app0/addcont0");
        c.entries = QJsonArray{e.toJob()};
        c.appcontent = false;
        const QString zip = QDir::fromNativeSeparators(QDir::tempPath()) + QStringLiteral("/x/PPSA01234 backport files.zip");
        const QJsonObject job = pages::BackportPage::dlcJob(zip, QString(), c, QStringLiteral("Row title"), QStringLiteral("01.002.001"));
        QCOMPARE(job.value(QStringLiteral("cmd")).toString(), QStringLiteral("dlc"));
        QCOMPARE(job.value(QStringLiteral("package")).toString(), QDir::toNativeSeparators(zip));
        QCOMPARE(job.value(QStringLiteral("output_root")).toString(), QDir::toNativeSeparators(QFileInfo(zip).absolutePath()));
        QCOMPARE(job.value(QStringLiteral("title_id")).toString(), QStringLiteral("PPSA01234"));
        QCOMPARE(job.value(QStringLiteral("title")).toString(), QStringLiteral("Row title")); // the lookup found no name
        QCOMPARE(job.value(QStringLiteral("version")).toString(), QStringLiteral("01.002.001"));
        QCOMPARE(job.value(QStringLiteral("appcontent")).toBool(), false);
        const QJsonObject first = job.value(QStringLiteral("entries")).toArray().first().toObject();
        QCOMPARE(first.keys(), (QStringList{QStringLiteral("content_id"), QStringLiteral("mount_point"), QStringLiteral("name")}));
        QCOMPARE(first.value(QStringLiteral("content_id")).toString(), kDlcA);
        QVERIFY(!job.contains(QStringLiteral("game_dir"))); // the window does not send it for this job
        c.title = QStringLiteral("Store name");
        QCOMPARE(pages::BackportPage::dlcJob(zip, QStringLiteral("D:/Out"), c, QStringLiteral("Row title"), {}).value(QStringLiteral("title")).toString(),
                 QStringLiteral("Store name"));

        // What the worker reads is exactly that JSON.
        QTemporaryDir cfg, data;
        const QByteArray envBefore = qgetenv("FW_BACKPORT_ENGINE");
        qputenv("D97BETA_CONFIG_DIR", QDir::toNativeSeparators(cfg.path()).toUtf8());
        qputenv("D97BETA_DATA_DIR", QDir::toNativeSeparators(data.path()).toUtf8());
        qputenv("FW_BACKPORT_ENGINE", QDir::toNativeSeparators(fwtest::helperPath()).toUtf8());
        const auto back = qScopeGuard([&] {
            if (envBefore.isEmpty())
                qunsetenv("FW_BACKPORT_ENGINE");
            else
                qputenv("FW_BACKPORT_ENGINE", envBefore);
        });
        Worker w;
        QJsonObject result;
        bool done = false;
        QObject::connect(&w, &Worker::finished, [&](const QJsonObject& r) {
            result = r;
            done = true;
        });
        QString err;
        QVERIFY2(w.start(job, &err), qPrintable(err));
        QTRY_VERIFY_WITH_TIMEOUT(done, 30000);
        QCOMPARE(result.value(QStringLiteral("status")).toString(), QStringLiteral("DONE"));
        QFile sent(QDir(folders().dataDir).filePath(QStringLiteral("fake_last_job.json")));
        QVERIFY(sent.open(QIODevice::ReadOnly));
        QCOMPARE(QJsonDocument::fromJson(sent.readAll()).object(), job);
    }

    // The fakelib job: omit_appcontent only when ticked and only for a ZIP;
    // game_dir only for the row's own ZIP; nothing new for an older engine.
    void theFakelibJob()
    {
        QTemporaryDir root;
        const QString zip = root.filePath(QStringLiteral("a backport files.zip"));
        QVERIFY(write(zip, "PK"));
        const QString folder = root.filePath(QStringLiteral("game"));
        QVERIFY(QDir().mkpath(folder));
        const QJsonObject plain = pages::BackportPage::fakelibJob(zip, QString(), QStringLiteral("ampr-x"), QJsonValue(QJsonValue::Null), false, QString());
        QCOMPARE(plain.value(QStringLiteral("cmd")).toString(), QStringLiteral("fakelib"));
        QCOMPARE(plain.value(QStringLiteral("ampr")).toString(), QStringLiteral("ampr-x"));
        QVERIFY(plain.value(QStringLiteral("playgo")).isNull());
        QVERIFY(!plain.contains(QStringLiteral("omit_appcontent")) && !plain.contains(QStringLiteral("game_dir")));
        const QJsonObject own = pages::BackportPage::fakelibJob(zip, QString(), QJsonValue(QJsonValue::Null), QJsonValue(QJsonValue::Null), true,
                                                                QStringLiteral("D:/Games/PPSA1"));
        const QJsonObject onFolder = pages::BackportPage::fakelibJob(folder, QString(), QStringLiteral("ampr-x"), QJsonValue(QJsonValue::Null), true,
                                                                     folder);
        QVERIFY(!onFolder.contains(QStringLiteral("omit_appcontent")) && !onFolder.contains(QStringLiteral("game_dir")));
        if (pages::BackportPage::engineHasDlc()) {
            QCOMPARE(own.value(QStringLiteral("omit_appcontent")).toBool(), true);
            QCOMPARE(own.value(QStringLiteral("game_dir")).toString(), QDir::toNativeSeparators(QStringLiteral("D:/Games/PPSA1")));
        } else {
            QVERIFY(!own.contains(QStringLiteral("omit_appcontent")) && !own.contains(QStringLiteral("game_dir")));
        }
    }

    // The GTA VI title package (worker.recipe_build) in a result's details;
    // the PS5 Pro option is the job's existing "pssr2" key.
    void theTitlePackageIsShown()
    {
        const QJsonObject used{{QStringLiteral("status"), QStringLiteral("DONE")},
                               {QStringLiteral("title_recipe"),
                                QJsonObject{{QStringLiteral("used"), true}, {QStringLiteral("label"), QStringLiteral("V24 PRO")},
                                            {QStringLiteral("firmware"), QStringLiteral("PS5 Pro FW 9.05+")},
                                            {QStringLiteral("evidence"), QStringLiteral("Console results: users")}}}};
        const auto d = pages::BackportPage::newerEngineDetails(used);
        QCOMPARE(d.size(), 1);
        QCOMPARE(d.first().first, QStringLiteral("Proven title package"));
        QCOMPARE(d.first().second, QStringLiteral("V24 PRO (PS5 Pro FW 9.05+). Console results: users"));
        const QJsonObject note{{QStringLiteral("title_recipe"), QJsonObject{{QStringLiteral("used"), false}, {QStringLiteral("note"), QStringLiteral("Another version")}}}};
        QCOMPARE(pages::BackportPage::newerEngineDetails(note).first().second, QStringLiteral("Another version"));
        if (QLatin1String(kEngineVersion) != QLatin1String("0.3.4") && QLatin1String(kEngineVersion) != QLatin1String("0.3.5-test4"))
            QVERIFY(pages::BackportPage::engineHasDlc());
    }
};

QTEST_MAIN(TestBackportDlc)
#include "tst_backport_dlc.moc"
