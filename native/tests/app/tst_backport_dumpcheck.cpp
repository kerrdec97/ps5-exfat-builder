// The dump check (app/backport/BackportDumpCheck.h) on synthetic game folders
// made here. The verdicts, summaries, row statuses and texts of folderReport()
// were written by the original (dumpcheck.py of PS5 Backport GUI 0.3.6-test9)
// for the same files; the one difference is the name of the app's own section,
// "Backups & support", where the original says "Settings". MOCK: no real game
// file is involved.

#include "app/backport/BackportDumpCheck.h"
#include "core/FileUtil.h"
#include "support/TestSupport.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QTest>
#include <QtEndian>

#include <optional>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

using namespace fw;
using namespace fw::bp::dumpcheck;
using namespace Qt::StringLiterals;

// Relative path -> content; nullopt leaves one of the usual files out.
using Files = QList<std::pair<QString, std::optional<QByteArray>>>;
Q_DECLARE_METATYPE(Files)

namespace {

constexpr quint32 kProc = 0x61000001, kModule = 0x61000002; // process and module parameter segments
constexpr quint32 kGarbage = 0x79A6EB9E;                    // the "magic number" of the encrypted files in real reports

template<typename T> void put(QByteArray& b, qsizetype at, T value) { qToLittleEndian<T>(value, b.data() + at); }

struct Options {
    quint32 sdk = 0x09000001;
    quint32 magic = 0; // 0: the right one
    quint64 flags = 0; // of the container's data block: bit 1 encrypted, bit 3 compressed
    bool param = true;
    QByteArray extra = {};    // more bytes in the loaded segment
    quint64 versionBlock = 0; // size of a version block segment, which has no data block
    QByteArray tail = {};     // after everything else
};

struct Elf {
    QByteArray headers, segment;
};

// The ELF header with its program headers, and the one loaded segment (at
// 0x1000) that holds the parameter block.
Elf elf(quint32 kind, const Options& o)
{
    Elf e;
    e.segment = QByteArray(0x200, '\0');
    put<quint32>(e.segment, 0x40, 0x40);
    put<quint32>(e.segment, 0x48, o.magic ? o.magic : kind == kProc ? 0x4942524F : 0x3C13F4BF);
    put<quint32>(e.segment, 0x54, o.sdk);
    e.segment += o.extra;
    const auto header = [&](quint32 type, quint64 offset, quint64 size) {
        QByteArray p(56, '\0');
        put<quint32>(p, 0, type);
        put<quint64>(p, 8, offset);
        put<quint64>(p, 32, size);
        put<quint64>(p, 40, size);
        e.headers += p;
    };
    header(1, 0x1000, quint64(e.segment.size()));
    if (o.param)
        header(kind, 0x1040, 0x40);
    if (o.versionBlock)
        header(0x6FFFFF01, 0x9000, o.versionBlock);
    QByteArray h(64, '\0');
    h.replace(0, 8, QByteArray("\x7f" "ELF\2\1\1\11", 8));
    put<quint64>(h, 32, 64);
    put<quint16>(h, 54, 56);
    put<quint16>(h, 56, quint16(e.headers.size() / 56));
    e.headers.prepend(h);
    return e;
}

// A small fake-signed PS5 executable with one data block.
QByteArray signedFile(quint32 kind = kProc, const Options& o = {})
{
    const Elf e = elf(kind, o);
    QByteArray f(64, '\0');
    f.replace(0, 8, QByteArray("\x4f\x15\x3d\x1d\0\1\1\x12", 8));
    put<quint16>(f, 24, 1);
    put<quint64>(f, 32, (1ULL << 11) | o.flags);
    put<quint64>(f, 40, 0x200);
    put<quint64>(f, 48, quint64(e.segment.size()));
    put<quint64>(f, 56, quint64(e.segment.size()));
    return (f + e.headers).leftJustified(0x200, '\0') + e.segment + o.tail;
}

QByteArray plainFile()
{
    const Elf e = elf(kModule, {});
    return e.headers.leftJustified(0x1000, '\0') + e.segment;
}

// Marked as encrypted, and its parameter block lies in no data block.
QByteArray encryptedFile()
{
    QByteArray f = signedFile(kModule, {.flags = 1 << 1});
    put<quint64>(f, 64 + 64 + 56 + 8, 0x91040);
    return f;
}

// The strings a Unity eboot loads its modules by.
QByteArray asks(const QByteArrayList& modules)
{
    QByteArray out;
    for (const QByteArray& m : modules)
        out += '\0' + ("%s/Modules/" + m) + '\0';
    return out;
}

Files numbered(const QString& pattern, int count, const QByteArray& data)
{
    Files out;
    for (int i = 0; i < count; ++i)
        out.append({pattern.arg(i, count > 10 ? 2 : 1, 10, QLatin1Char('0')), data});
    return out;
}

// eboot.bin, sce_module/libc.prx and sce_sys/param.json, then `files` over them.
void makeGame(const QString& root, const Files& files)
{
    Files all = {{u"eboot.bin"_s, signedFile()}, {u"sce_module/libc.prx"_s, signedFile(kModule)}, {u"sce_sys/param.json"_s, QByteArray("{}")}};
    all.removeIf([&](const auto& usual) {
        return std::any_of(files.begin(), files.end(), [&](const auto& f) { return f.first == usual.first; });
    });
    QVERIFY(QDir().mkpath(root));
    for (const auto& [rel, data] : all + files) {
        if (!data)
            continue;
        const QString path = QDir(root).filePath(rel);
        QVERIFY(QDir().mkpath(QFileInfo(path).path()));
        QFile f(toLongPath(path));
        QVERIFY2(f.open(QIODevice::WriteOnly), qPrintable(path));
        QCOMPARE(f.write(*data), data->size());
    }
}

// Every file and folder with its size, time and hash.
QStringList snapshot(const QString& root)
{
    QStringList out;
    QDirIterator it(root, QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QFileInfo fi(it.next());
        out << fi.filePath() + u' ' + fi.lastModified().toString(Qt::ISODateWithMs)
                   + (fi.isFile() ? sha256File(fi.filePath(), {}).value() : QString());
    }
    out.sort();
    return out;
}

QStringList found(const Report& r)
{
    QStringList out;
    for (const Finding& f : r.findings)
        out << f.level + u' ' + f.code + u": "_s + f.text;
    return out;
}

QStringList codes(const Report& r)
{
    QStringList out;
    for (const Finding& f : r.findings)
        out << f.level + u' ' + f.code;
    return out;
}

} // namespace

class TestBackportDumpCheck : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    int m_games = 0;
    QString newFolder() { return m_dir.filePath(u"PPSA%1 Game"_s.arg(20000 + ++m_games)); }

private slots:
    void initTestCase() { QVERIFY(m_dir.isValid()); }

    void folderReport_data();
    void folderReport();
    void oneFile();
    void sizesThatDoNotFitIn64Bits();
    void reportText();
    void knownPackageFiles();
    void shippedKnownPackages();
    void filesThatCannotBeOpened();
    void folderThatCannotBeListed();
    void linksAndLongPaths();
    void missingFolderAndCancel();
};

void TestBackportDumpCheck::folderReport_data()
{
    QTest::addColumn<Files>("files");
    QTest::addColumn<QString>("sdk");
    QTest::addColumn<bool>("own");
    QTest::addColumn<QString>("verdict");
    QTest::addColumn<QString>("status");
    QTest::addColumn<QString>("summary");
    QTest::addColumn<QStringList>("texts");

    QTest::newRow("clean dump")
        << Files{}
        << u"9.00"_s << false << u"OK"_s
        << u""_s
        << u"Dump check: nothing wrong found in 2 executable files."_s
        << QStringList{};
    QTest::newRow("no eboot.bin")
        << Files{{u"eboot.bin"_s, std::nullopt}}
        << u""_s << false << u"STOP"_s
        << u"Damaged dump"_s
        << u"Dump check: a backport cannot be made from this folder as it is (no eboot.bin)."_s
        << QStringList{u"STOP NO_EBOOT: There is no eboot.bin in this folder, so it is not a game folder. Choose the folder that holds eboot.bin."_s};
    QTest::newRow("empty eboot.bin")
        << Files{{u"eboot.bin"_s, QByteArray()}}
        << u""_s << false << u"STOP"_s
        << u"Damaged dump"_s
        << u"Dump check: a backport cannot be made from this folder as it is (eboot.bin is damaged)."_s
        << QStringList{u"STOP EBOOT_DAMAGED: eboot.bin is empty (0 bytes): a damaged copy. Copy the game from the console again."_s};
    QTest::newRow("zero-filled eboot.bin")
        << Files{{u"eboot.bin"_s, QByteArray(5000, '\0')}}
        << u""_s << false << u"STOP"_s
        << u"Damaged dump"_s
        << u"Dump check: a backport cannot be made from this folder as it is (eboot.bin is damaged)."_s
        << QStringList{u"STOP EBOOT_DAMAGED: eboot.bin holds only zero bytes: a damaged copy. Copy the game from the console again."_s};
    QTest::newRow("other eboot.bin")
        << Files{{u"eboot.bin"_s, QByteArray("PACK").leftJustified(68, 'x')}}
        << u""_s << false << u"STOP"_s
        << u"Damaged dump"_s
        << u"Dump check: a backport cannot be made from this folder as it is (eboot.bin is damaged)."_s
        << QStringList{u"STOP EBOOT_DAMAGED: eboot.bin is not a PS5 executable: a damaged copy. Copy the game from the console again."_s};
    QTest::newRow("tiny eboot.bin")
        << Files{{u"eboot.bin"_s, signedFile().first(40)}}
        << u""_s << false << u"STOP"_s
        << u"Damaged dump"_s
        << u"Dump check: a backport cannot be made from this folder as it is (eboot.bin is damaged)."_s
        << QStringList{u"STOP EBOOT_DAMAGED: eboot.bin is only 40 bytes, shorter than any executable's header: a damaged copy. Copy the game from the console again."_s};
    QTest::newRow("own backport")
        << Files{}
        << u"9.00"_s << true << u"STOP"_s
        << u"Already backported"_s
        << u"Dump check: a backport cannot be made from this folder as it is (already backported)."_s
        << QStringList{u"STOP OWN_BACKPORT: This game folder is already backported: its fakelib folder holds the backport libraries this program installs. Use an unmodified game folder, or restore its originals first (Backups & support)."_s};
    QTest::newRow("nested backport")
        << Files{{u"FW 4xx backport files/fakelib/libSceAgc.sprx"_s, signedFile(kModule)}}
        << u""_s << false << u"STOP"_s
        << u"Backport inside"_s
        << u"Dump check: a backport cannot be made from this folder as it is (another backport inside it)."_s
        << QStringList{u"STOP NESTED_BACKPORT: This game folder contains another backport inside it: 'FW 4xx backport files' has its own fakelib folder (an earlier output copied into the game folder?). Move it out of the game folder."_s};
    QTest::newRow("two nested backports")
        << Files{{u"a/fakelib/x"_s, QByteArray("x")},
                 {u"b/c/fakelib/x"_s, QByteArray("x")}}
        << u""_s << false << u"STOP"_s
        << u"Backport inside"_s
        << u"Dump check: a backport cannot be made from this folder as it is (another backport inside it)."_s
        << QStringList{u"STOP NESTED_BACKPORT: This game folder contains another backport inside it: 'a', 'b/c' have their own fakelib folder (an earlier output copied into the game folder?). Move it out of the game folder."_s};
    QTest::newRow("cut-off module")
        << Files{{u"sce_module/libc.prx"_s, signedFile(kModule).chopped(100)}}
        << u""_s << false << u"STOP"_s
        << u"Incomplete dump"_s
        << u"Dump check: a backport cannot be made from this folder as it is (a file is cut off)."_s
        << QStringList{u"STOP CUT_OFF: sce_module/libc.prx is incomplete: the file is 924 bytes, but its own header needs at least 1,024 (data block 0). The copy was cut off: copy this file from the console again."_s};
    QTest::newRow("cut-off version block")
        << Files{{u"sce_module/libc.prx"_s, signedFile(kModule, {.versionBlock = 0x30, .tail = QByteArray(0x20, 'v')})}}
        << u""_s << false << u"STOP"_s
        << u"Incomplete dump"_s
        << u"Dump check: a backport cannot be made from this folder as it is (a file is cut off)."_s
        << QStringList{u"STOP CUT_OFF: sce_module/libc.prx is incomplete: the file is 1,056 bytes, but its own header needs at least 1,072 (version block). The copy was cut off: copy this file from the console again."_s};
    QTest::newRow("cut-off plain modules")
        << Files{{u"a.prx"_s, plainFile().chopped(16)},
                 {u"b.prx"_s, signedFile(kModule).chopped(100)}}
        << u""_s << false << u"STOP"_s
        << u"Incomplete dump"_s
        << u"Dump check: a backport cannot be made from this folder as it is (a file is cut off)."_s
        << QStringList{u"STOP CUT_OFF: a.prx, b.prx are incomplete: each file is shorter than its own header says. The copy was cut off: copy these files from the console again."_s};
    QTest::newRow("seven cut-off modules")
        << numbered(u"m%1.prx"_s, 7, signedFile(kModule).chopped(3))
        << u""_s << false << u"STOP"_s
        << u"Incomplete dump"_s
        << u"Dump check: a backport cannot be made from this folder as it is (a file is cut off)."_s
        << QStringList{u"STOP CUT_OFF: m0.prx, m1.prx, m2.prx, m3.prx, m4.prx and 2 more are incomplete: each file is shorter than its own header says. The copy was cut off: copy these files from the console again."_s};
    QTest::newRow("garbled module")
        << Files{{u"sce_module/libc.prx"_s, signedFile(kModule, {.magic = kGarbage})}}
        << u""_s << false << u"STOP"_s
        << u"Unreadable dump"_s
        << u"Dump check: a backport cannot be made from this folder as it is (a file is not readable, most likely still encrypted)."_s
        << QStringList{u"STOP NOT_READABLE: sce_module/libc.prx has a PS5 file header, but the content behind it is not what the header describes. It is most likely still encrypted (or damaged), and the build stops at this file: use a fully decrypted dump."_s};
    QTest::newRow("no module information")
        << Files{{u"sce_module/libc.prx"_s, signedFile(kModule, {.param = false})},
                 {u"x.sprx"_s, signedFile(kModule, {.param = false})}}
        << u""_s << false << u"STOP"_s
        << u"Unreadable dump"_s
        << u"Dump check: a backport cannot be made from this folder as it is (a module file is not a PS5 executable)."_s
        << QStringList{u"STOP NO_MODULE_INFO: sce_module/libc.prx, x.sprx are in an executable format but have no PS5 module information, although the name or the folder says the console loads them as code. The build stops at the first of them. If they are not part of the game, move them out of the game folder; otherwise copy the game from the console again."_s};
    QTest::newRow("missing Unity modules")
        << Files{{u"eboot.bin"_s, signedFile(kProc, {.extra = asks({"GameAssembly.prx", "UnityPlayer.prx"})})},
                 {u"media/modules/unityplayer.PRX"_s, signedFile(kModule)}}
        << u"9.00"_s << false << u"STOP"_s
        << u"Incomplete dump"_s
        << u"Dump check: a backport cannot be made from this folder as it is (game modules are missing)."_s
        << QStringList{u"STOP MODULES_MISSING: This dump is incomplete: Media/Modules/GameAssembly.prx is missing from the game folder. The game loads it when it starts, so a backport made without it cannot start on an older firmware. Copy the whole game folder from the console again."_s};
    QTest::newRow("Unity module in decrypted")
        << Files{{u"eboot.bin"_s, signedFile(kProc, {.extra = asks({"GameAssembly.prx", "UnityPlayer.prx"})})},
                 {u"media/modules/unityplayer.PRX"_s, signedFile(kModule)},
                 {u"decrypted/Media/Modules/GameAssembly.prx"_s, signedFile(kModule)}}
        << u"9.00"_s << false << u"OK"_s
        << u""_s
        << u"Dump check: nothing wrong found in 3 executable files."_s
        << QStringList{u"INFO DECRYPTED_FOLDER: This dump has a 'decrypted' folder. Where the game folder has no copy of a file at its real place, the build uses the decrypted copy."_s};
    QTest::newRow("empty modules")
        << Files{{u"sce_module/libc.prx"_s, QByteArray()},
                 {u"Media/Modules/a.prx"_s, QByteArray(5000, '\0')}}
        << u""_s << false << u"STOP"_s
        << u"Damaged dump"_s
        << u"Dump check: a backport cannot be made from this folder as it is (a module is empty or zero-filled)."_s
        << QStringList{u"STOP MODULE_DAMAGED: Media/Modules/a.prx, sce_module/libc.prx are empty or zero-filled (a damaged copy). The build would leave them as they are, and the game cannot load such files on any firmware. Copy these files from the console again."_s};
    QTest::newRow("empty module with a decrypted copy")
        << Files{{u"sce_module/libc.prx"_s, QByteArray()},
                 {u"decrypted/sce_module/libc.prx"_s, signedFile(kModule)}}
        << u""_s << false << u"OK"_s
        << u""_s
        << u"Dump check: nothing wrong found in 1 executable file."_s
        << QStringList{u"INFO DECRYPTED_FOLDER: This dump has a 'decrypted' folder. Where the game folder has no copy of a file at its real place, the build uses the decrypted copy."_s};
    QTest::newRow("empty placeholder")
        << Files{{u"Media/Plugins/dummy.prx"_s, QByteArray()}}
        << u""_s << false << u"WARN"_s
        << u""_s
        << u"Dump check: a build can be made, with one thing to know first (a module-named file is empty)."_s
        << QStringList{u"WARN MODULE_EMPTY: Media/Plugins/dummy.prx has a module's name but is empty or zero-filled. The build leaves it as it is. If the game loads it as a module, that fails on every firmware: it is then a damaged copy, and the file has to be copied from the console again. A game's own empty placeholder file is harmless."_s};
    QTest::newRow("empty about module")
        << Files{{u"sce_sys/about/right.sprx"_s, QByteArray()}}
        << u""_s << false << u"WARN"_s
        << u""_s
        << u"Dump check: a build can be made, with one thing to know first (the \"about\" module is empty or zero-filled)."_s
        << QStringList{u"WARN ABOUT_MODULE_DAMAGED: sce_sys/about/right.sprx is empty or zero-filled (a damaged copy of Sony's \"about\" module, which is not the game's code). The build leaves it as it is."_s};
    QTest::newRow("other content")
        << Files{{u"data/thing.prx"_s, QByteArray("PACK").leftJustified(68, 'x')}}
        << u""_s << false << u"WARN"_s
        << u""_s
        << u"Dump check: a build can be made, with one thing to know first (a file with a module's name is not an executable)."_s
        << QStringList{u"WARN MODULE_NOT_EXECUTABLE: data/thing.prx has a module's name but is not in an executable format (other content). The build leaves it as it is; if the game loads it as a module, that fails on every firmware. If it should be a module, copy it from the console again."_s};
    QTest::newRow("fakelib: a folder inside")
        << Files{{u"fakelib/debug/libSceA.sprx"_s, signedFile(kModule)},
                 {u"fakelib/__MACOSX/x"_s, QByteArray("x")},
                 {u"fakelib/debug/._x"_s, QByteArray("\0\5\x16\7data", 8)}}
        << u""_s << false << u"STOP"_s
        << u"Damaged dump"_s
        << u"Dump check: a backport cannot be made from this folder as it is (the fakelib folder cannot be used)."_s
        << QStringList{u"STOP FAKELIB_UNUSABLE: This dump's fakelib folder cannot be used: fakelib/debug/libSceA.sprx is in a folder inside fakelib (for example a copied folder or an emulator's debug build). The console loads libraries only from fakelib itself, and the build is refused. Move or delete it."_s};
    QTest::newRow("fakelib: small, cut off, other")
        << Files{{u"fakelib/small.sprx"_s, QByteArray("x")},
                 {u"fakelib/cut.sprx"_s, signedFile(kModule).chopped(100)},
                 {u"fakelib/other.prx"_s, QByteArray("PACK").leftJustified(68, 'x')},
                 {u"fakelib/libSceAgc.sprx"_s, signedFile(kModule).chopped(100)},
                 {u"fakelib/readme.txt"_s, QByteArray("x")}}
        << u""_s << false << u"STOP"_s
        << u"Damaged dump"_s
        << u"Dump check: a backport cannot be made from this folder as it is (the fakelib folder cannot be used; the fakelib folder cannot be used)."_s
        << QStringList{u"STOP FAKELIB_UNUSABLE: This dump's fakelib folder cannot be used: fakelib/small.sprx is too small to be a library (a damaged or incomplete file), and the build is refused. Copy it from the console again, or remove it from the fakelib folder if the game does not need it."_s,
                       u"STOP FAKELIB_UNUSABLE: fakelib/cut.sprx is incomplete: the file is shorter than its own header says, and the build's final check refuses such a library. Copy it from the console again, or remove it from the fakelib folder if the game does not need it."_s,
                       u"WARN FAKELIB_NOT_LIBRARY: fakelib/other.prx has a library's name but is not in an executable format. The build's final check is likely to refuse such a file: remove it from the fakelib folder, or copy the library from the console again."_s};
    QTest::newRow("marked as encrypted, content readable")
        << Files{{u"eboot.bin"_s, signedFile(kProc, {.flags = 1 << 1})}}
        << u"9.00"_s << false << u"OK"_s
        << u""_s
        << u"Dump check: nothing wrong found in 2 executable files."_s
        << QStringList{};
    QTest::newRow("marked as encrypted")
        << Files{{u"sce_module/libc.prx"_s, encryptedFile()}}
        << u"9.00"_s << false << u"INCOMPLETE"_s
        << u""_s
        << u"Dump check: not complete. One thing could not be judged here (a file is marked as encrypted and could not be read), so this check cannot say whether a backport can be made from this folder; the build's own checks decide."_s
        << QStringList{u"WARN MARKED_ENCRYPTED: sce_module/libc.prx is marked as encrypted or compressed, and its content could not be read here. If it really is, the build stops at this file (\"could not be converted\"): use a fully decrypted dump."_s};
    QTest::newRow("header not read")
        << Files{{u"sce_module/libc.prx"_s, plainFile().replace(4, 1, "\x01")}}
        << u"9.00"_s << false << u"INCOMPLETE"_s
        << u""_s
        << u"Dump check: not complete. One thing could not be judged here (a file's header could not be read), so this check cannot say whether a backport can be made from this folder; the build's own checks decide."_s
        << QStringList{u"WARN HEADER_UNREAD: sce_module/libc.prx starts like a PS5 executable, but its header is not in a form this check reads, so it was not judged here. The build's own checks decide."_s};
    QTest::newRow("data without a suffix")
        << Files{{u"Data/00/0012887C492A3A41"_s, signedFile(kModule, {.param = false})},
                 {u"Data/00/0012887C492A3A42"_s, signedFile(kModule, {.magic = kGarbage})},
                 {u"Data/thing.elf"_s, signedFile(kModule, {.param = false})}}
        << u""_s << false << u"INCOMPLETE"_s
        << u""_s
        << u"Dump check: not complete. One thing could not be judged here (a file that may be a module is left out), so this check cannot say whether a backport can be made from this folder; the build's own checks decide."_s
        << QStringList{u"WARN POSSIBLE_MODULE_LEFT_OUT: Data/00/0012887C492A3A42 has no file suffix and cannot be converted (cut off, or not readable), so the build leaves it out as game data. Its own header says it is a PS5 executable or module, so a build made without it is not known to be complete."_s,
                       u"INFO DATA_FILES: 2 file(s) in an executable format are not PS5 modules: the build leaves them out as game data (Data/00/0012887C492A3A41, Data/thing.elf)."_s};
    QTest::newRow("45 files without a suffix")
        << numbered(u"Data/%1"_s, 45, signedFile(kModule, {.param = false}))
        << u""_s << false << u"OK"_s
        << u""_s
        << u"Dump check: nothing wrong found in 42 executable files."_s
        << QStringList{u"INFO DATA_FILES: 40 file(s) in an executable format are not PS5 modules (and maybe some of 5 more files without a suffix that were not read): the build leaves them out as game data (Data/00, Data/01, Data/02, Data/03, Data/04 and 35 more)."_s};
    QTest::newRow("lower SDK in eboot.bin")
        << Files{{u"eboot.bin"_s, signedFile(kProc, {.sdk = 0x04000031})}}
        << u"11.00"_s << false << u"WARN"_s
        << u""_s
        << u"Dump check: a build can be made, with one thing to know first (may already be backported by another tool)."_s
        << QStringList{u"WARN SDK_LOWERED: eboot.bin is built for SDK 4.00, but param.json says SDK 11.00: this dump may already be backported by another tool. A build is still made. If the result does not start, use an unmodified dump (a crash in code another tool changed cannot be undone here, GitHub #30)."_s};
    QTest::newRow(".esbak")
        << Files{{u"sce_module/libc.prx.esbak"_s, QByteArray("x")}}
        << u"9.00"_s << false << u"WARN"_s
        << u""_s
        << u"Dump check: a build can be made, with one thing to know first (already processed by another tool)."_s
        << QStringList{u"WARN OTHER_TOOL: This dump was already processed by another backport tool: it holds that tool's .esbak backups (sce_module/libc.prx.esbak). The build reads the game's files as they are now. If the result does not start, use an unmodified dump."_s};
    QTest::newRow("copies")
        << Files{{u"backup/eboot.bin"_s, signedFile()},
                 {u"eboot - Copy.bin"_s, signedFile()}}
        << u"9.00"_s << false << u"WARN"_s
        << u""_s
        << u"Dump check: a build can be made, with one thing to know first (copies kept in the game folder)."_s
        << QStringList{u"WARN STRAY_COPIES: backup/eboot.bin, eboot - Copy.bin look like copies kept in the game folder. The build converts them like the game's own files; if they are not part of the game, move them out first."_s};
    QTest::newRow("no param.json")
        << Files{{u"sce_sys/param.json"_s, std::nullopt}}
        << u""_s << false << u"WARN"_s
        << u""_s
        << u"Dump check: a build can be made, with one thing to know first (param.json is missing or damaged)."_s
        << QStringList{u"WARN PARAM_JSON: sce_sys/param.json is missing. The console reads the game's title, version and settings from it, so this dump is incomplete; a build is still made, with the details taken from the folder name and eboot.bin."_s};
    QTest::newRow("damaged param.json")
        << Files{{u"sce_sys/param.json"_s, QByteArray("{")}}
        << u""_s << false << u"WARN"_s
        << u""_s
        << u"Dump check: a build can be made, with one thing to know first (param.json is missing or damaged)."_s
        << QStringList{u"WARN PARAM_JSON: sce_sys/param.json cannot be read (it is damaged). A build is still made, with the details taken from the folder name and eboot.bin; copy the file from the console again if you can."_s};
    QTest::newRow("dump tool's files")
        << Files{{u"dump_runner.elf"_s, plainFile()},
                 {u"decrypted/eboot.bin"_s, QByteArray(5000, '\0')}}
        << u""_s << false << u"OK"_s
        << u""_s
        << u"Dump check: nothing wrong found in 2 executable files."_s
        << QStringList{u"INFO DECRYPTED_FOLDER: This dump has a 'decrypted' folder. Where the game folder has no copy of a file at its real place, the build uses the decrypted copy."_s,
                       u"INFO DUMP_LAUNCHER: dump_runner.elf: the dump tool's own launcher, left out of the build."_s};
    QTest::newRow("AppleDouble files")
        << Files{{u"._eboot.bin"_s, QByteArray("\0\5\x16\7data", 8)},
                 {u"sce_module/._libc.prx"_s, QByteArray("\0\5\x16\7data", 8)},
                 {u"__MACOSX/a.prx"_s, QByteArray()},
                 {u"fakelib/._a.sprx"_s, QByteArray("\0\5\x16\7data", 8)}}
        << u""_s << false << u"OK"_s
        << u""_s
        << u"Dump check: nothing wrong found in 2 executable files."_s
        << QStringList{};
    QTest::newRow("names with place markers")
        << Files{{u"a%1.prx"_s, signedFile(kModule).chopped(3)},
                 {u"b%2.prx"_s, signedFile(kModule).chopped(3)}}
        << u""_s << false << u"STOP"_s
        << u"Incomplete dump"_s
        << u"Dump check: a backport cannot be made from this folder as it is (a file is cut off)."_s
        << QStringList{u"STOP CUT_OFF: a%1.prx, b%2.prx are incomplete: each file is shorter than its own header says. The copy was cut off: copy these files from the console again."_s};
}

void TestBackportDumpCheck::folderReport()
{
    QFETCH(Files, files);
    QFETCH(QString, sdk);
    QFETCH(bool, own);
    QFETCH(QString, verdict);
    QFETCH(QString, status);
    QFETCH(QString, summary);
    QFETCH(QStringList, texts);
    const QString game = newFolder();
    makeGame(game, files);
    const QStringList before = snapshot(game);

    const Report r = check(game, sdk, own);
    QCOMPARE(found(r), texts);
    QCOMPARE(r.verdict, verdict);
    QCOMPARE(r.summary, summary);
    QCOMPARE(pill(r), status);
    QCOMPARE(stops(r), verdict == u"STOP"_s);
    QCOMPARE(stopText(r).isEmpty(), !stops(r));
    QVERIFY(!r.cancelled);
    QCOMPARE(snapshot(game), before); // read only
}

void TestBackportDumpCheck::oneFile()
{
    const QString path = m_dir.filePath(u"one.bin"_s);
    const auto state = [&](const QByteArray& data) {
        QFile f(path);
        if (!f.open(QIODevice::WriteOnly) || f.write(data) != data.size())
            qFatal("cannot write the test file");
        f.close();
        return inspectFile(path);
    };
    FileState st = state(signedFile());
    QCOMPARE(QStringList({st.kind, st.param, st.sdk, st.need}), QStringList({u"self"_s, u"ok"_s, u"9.00"_s, QString()}));
    QVERIFY(st.moduleInfo == true && !st.encrypted && !st.compressed);
    st = state(plainFile());
    QCOMPARE(QStringList({st.kind, st.param, st.sdk, st.need}), QStringList({u"elf"_s, u"ok"_s, u"9.00"_s, QString()}));
    QCOMPARE(state(signedFile(kModule, {.sdk = 0x10000001})).sdk, u"10.00"_s);
    QCOMPARE(state(signedFile(kModule, {.sdk = 0x0A000001})).sdk, QString()); // not a decimal version

    // A mark alone decides nothing: the content is plain and is read.
    st = state(signedFile(kProc, {.flags = 1 << 1}));
    QVERIFY(st.encrypted && st.param == u"ok"_s);
    QVERIFY(state(signedFile(kProc, {.flags = 1 << 3})).compressed);

    st = state(signedFile().chopped(0x80));
    QCOMPARE(QStringList({st.need, st.what, st.param}), QStringList({u"1024"_s, u"data block 0"_s, u"unknown"_s}));
    st = state(signedFile().first(50));
    QCOMPARE(QStringList({st.need, st.what}), QStringList({u"64"_s, u"file header"_s}));
    st = state(signedFile().first(100));
    QCOMPARE(QStringList({st.need, st.what}), QStringList({u"128"_s, u"ELF header"_s}));
    st = state(plainFile().first(100));
    QCOMPARE(QStringList({st.need, st.what}), QStringList({u"176"_s, u"program header table"_s}));
    st = state(plainFile().chopped(1));
    QCOMPARE(QStringList({st.need, st.what}), QStringList({u"4608"_s, u"segment PT_LOAD"_s}));

    st = state(signedFile(kModule, {.param = false}));
    QVERIFY(st.param == u"none"_s && st.moduleInfo == false);
    QCOMPARE(state({}).kind, u"empty"_s);
    QCOMPARE(state(QByteArray(4096, '\0')).kind, u"zero"_s);
    QCOMPARE(state("PACK....").kind, u"other"_s);
    st = inspectFile(m_dir.filePath(u"absent.bin"_s));
    QCOMPARE(QStringList({st.kind, st.error}), QStringList({u"unreadable"_s, u"FileNotFoundError"_s}));
}

// The fields of a damaged header can be anything: a sum that wraps round to a
// small number would pass a file no build can be made from.
void TestBackportDumpCheck::sizesThatDoNotFitIn64Bits()
{
    QByteArray data = plainFile();
    put<quint64>(data, 64 + 8, ~0ULL - 4);
    put<quint64>(data, 64 + 32, ~0ULL - 6);
    const QString game = newFolder();
    makeGame(game, {{u"sce_module/libc.prx"_s, data}});
    const Report r = check(game, {}, false);
    QCOMPARE(codes(r), QStringList{u"STOP CUT_OFF"_s});
    QVERIFY2(r.findings[0].text.contains(u"the file is 4,608 bytes, but its own header needs at least 36,893,488,147,419,103,220 "
                                         "(segment PT_LOAD). "_s),
             qPrintable(r.findings[0].text));
}

void TestBackportDumpCheck::reportText()
{
    const QString game = newFolder();
    makeGame(game, {{u"eboot.bin"_s, signedFile(kProc, {.sdk = 0x04000031})}, {u"dump_runner.elf"_s, plainFile()}});
    const Report r = check(game, u"11.00"_s, false);
    QCOMPARE(r.executables, 2);
    QCOMPARE(r.ebootSdk, u"4.00"_s);
    QCOMPARE(reportLines(r, u"Some Game (PPSA20000)"_s),
             QStringList({u"Dump check: Some Game (PPSA20000)"_s,
                          u"Dump check: a build can be made, with one thing to know first (may already be backported by another tool)."_s,
                          u"eboot.bin is built for SDK 4.00. Executable files read: 2."_s, QString(), u"TO KNOW FIRST:"_s,
                          u"  \u2022 "_s + r.findings[0].text, QString(), u"FOR INFORMATION:"_s,
                          u"  \u2022 dump_runner.elf: the dump tool's own launcher, left out of the build."_s, QString(),
                          u"This check reads file headers only. It cannot see a file that is complete but has wrong content, or code "
                          "another tool changed inside an executable; the build's own checks name those."_s}));

    makeGame(game, {{u"eboot.bin"_s, QByteArray()}});
    const QStringList lines = reportLines(check(game, {}, true), {});
    QCOMPARE(lines.first(), u"Dump check"_s);
    QCOMPARE(lines.mid(2, 2), QStringList({QString(), u"CANNOT BE BUILT:"_s}));
    QVERIFY(!lines.last().startsWith(u"This check reads"_s)); // said only when a build can be made
    // Both reasons, and nothing of the folder's place on this computer.
    QVERIFY(stopText(check(game, {}, true)).contains(u"from the console again. This game folder is already backported"_s));
    QVERIFY(!lines.join(u'\n').contains(m_dir.path()));
}

// The Call of Duty 01.113.000 package everybody has holds libraries that are
// shorter than their own headers say. The proven package is made from exactly
// those files, so they must not stop the build; any other cut-off file does.
void TestBackportDumpCheck::knownPackageFiles()
{
    const QByteArray eboot = signedFile(), cut = signedFile(kModule).chopped(0x80), other = signedFile(kModule).chopped(0x60);
    const auto entry = [](const QString& rel, const QByteArray& data) { return KnownFile{rel, data.size(), sha256Hex(data)}; };
    const std::vector<KnownPackage> known = {
        {u"Some Game 01.002.003"_s,
         {entry(u"eboot.bin"_s, eboot), entry(u"sce_module/libc.prx"_s, cut), entry(u"Lib/Thing.prx"_s, cut)}}};
    const auto run = [&](const Files& files, const std::vector<KnownPackage>& packages) {
        const QString game = newFolder();
        makeGame(game, files);
        return check(game, {}, false, nullptr, packages);
    };

    // Names are compared without letter case.
    Report r = run({{u"sce_module/libc.prx"_s, cut}, {u"lib/thing.PRX"_s, cut}}, known);
    QCOMPARE(found(r), QStringList{u"INFO KNOWN_PACKAGE_FILES: lib/thing.PRX, sce_module/libc.prx are shorter than their own header says, "
                                   "exactly as in the known Some Game 01.002.003 package. The proven package for this game is made from "
                                   "these files as they are, so nothing has to be copied again."_s});
    QCOMPARE(r.verdict, u"OK"_s);
    QCOMPARE(pill(r) + stopText(r), QString());

    // Another cut-off copy is not that file: only the known one is let through.
    r = run({{u"sce_module/libc.prx"_s, other}, {u"Lib/Thing.prx"_s, cut}}, known);
    QCOMPARE(codes(r), QStringList({u"INFO KNOWN_PACKAGE_FILES"_s, u"STOP CUT_OFF"_s}));
    QVERIFY(r.findings[0].text.startsWith(u"Lib/Thing.prx is shorter than its own header says"_s));
    QCOMPARE(r.findings[1].files, QStringList{u"sce_module/libc.prx"_s});
    // Neither is a file the package does not hold.
    r = run({{u"sce_module/libc.prx"_s, cut}, {u"Lib/Thing.prx"_s, cut}, {u"x.prx"_s, cut}}, known);
    QCOMPARE(r.findings[1].files, QStringList{u"x.prx"_s});
    // A folder without every file of the package is another game.
    QCOMPARE(codes(run({{u"sce_module/libc.prx"_s, cut}}, known)), QStringList{u"STOP CUT_OFF"_s});
    QCOMPARE(codes(run({{u"sce_module/libc.prx"_s, cut}}, {})), QStringList{u"STOP CUT_OFF"_s});
}

void TestBackportDumpCheck::shippedKnownPackages()
{
    const auto& packages = knownPackages();
    QStringList names;
    static const QRegularExpression sha(u"^[0-9a-f]{64}$"_s);
    for (const KnownPackage& p : packages) {
        names << p.name;
        QSet<QString> rels;
        for (const KnownFile& f : p.files) {
            QVERIFY2(f.size > 0 && sha.match(f.sha256).hasMatch(), qPrintable(f.rel));
            QVERIFY2(!f.rel.contains(u'@') && !rels.contains(f.rel.toLower()), qPrintable(f.rel));
            rels << f.rel.toLower();
        }
        QVERIFY(rels.contains(u"eboot.bin"_s));
    }
    QCOMPARE(names, QStringList({u"Grand Theft Auto VI 01.003.001"_s, u"Call of Duty 01.113.000"_s, u"Pure Pool Pro 01.011.000"_s,
                                 u"Phantom Blade Zero 01.304.642"_s, u"Grand Theft Auto VI 01.002.001"_s}));
    QCOMPARE(packages[1].files.size(), size_t(27));
}

// A file that could not be read is said, never called fine or damaged.
void TestBackportDumpCheck::filesThatCannotBeOpened()
{
    const QString game = newFolder();
    makeGame(game, {{u"sce_module/other.prx"_s, signedFile(kModule)}});
    const QString path = QDir(game).filePath(u"sce_module/libc.prx"_s);
#ifdef Q_OS_WIN
    const HANDLE held = CreateFileW(reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(path).utf16()), GENERIC_READ, 0, nullptr,
                                    OPEN_EXISTING, 0, nullptr);
    QVERIFY(held != INVALID_HANDLE_VALUE);
    const Report r = check(game, {}, false);
    CloseHandle(held);
#else
    QVERIFY(QFile::setPermissions(path, {}));
    if (QFile f(path); f.open(QIODevice::ReadOnly))
        QSKIP("this account reads every file (root)");
    const Report r = check(game, {}, false);
#endif
    QCOMPARE(found(r), QStringList{u"WARN UNREADABLE: sce_module/libc.prx could not be opened (PermissionError), so it was not checked. A "
                                   "build reads every file of the game folder: close other programs that use the folder, check the drive, "
                                   "then check again."_s});
    QCOMPARE(r.verdict, u"INCOMPLETE"_s);
    QCOMPARE(r.unreadable, QStringList{u"sce_module/libc.prx"_s});
    QCOMPARE(r.summary, u"Dump check: not complete. One thing could not be judged here (a file or folder could not be opened), so this "
                        "check cannot say whether a backport can be made from this folder; the build's own checks decide."_s);
    QVERIFY(reportLines(r, {}).contains(u"COULD NOT BE JUDGED:"_s));
}

void TestBackportDumpCheck::folderThatCannotBeListed()
{
    const QString game = newFolder();
    makeGame(game, {{u"Lib/a.prx"_s, signedFile(kModule)}});
    const auto denied = [](const QString& dir) {
        const bool ok = fwtest::denyListing(dir, true);
        return ok && QDir(dir).isEmpty(QDir::AllEntries | QDir::NoDotAndDotDot);
    };
    const QString lib = QDir(game).filePath(u"Lib"_s);
    const bool canDeny = denied(lib);
    const Report inside = check(game, {}, false);
    fwtest::denyListing(lib, false);
    if (!canDeny)
        QSKIP("this account can list every folder");
    QCOMPARE(inside.unreadable, QStringList{u"Lib/"_s});
    QCOMPARE(inside.verdict, u"INCOMPLETE"_s);

    // The game folder itself: not known, so not called a folder without eboot.bin.
    QVERIFY(denied(game));
    const Report whole = check(game, {}, false);
    fwtest::denyListing(game, false);
    QCOMPARE(whole.unreadable, QStringList{u"./"_s});
    QVERIFY(!codes(whole).contains(u"STOP NO_EBOOT"_s));
}

void TestBackportDumpCheck::linksAndLongPaths()
{
    // A link back to the game folder must not be walked for ever.
    const QString game = newFolder(), link = QDir(game).filePath(u"loop"_s);
    makeGame(game, {});
#ifdef Q_OS_WIN
    QProcess::execute(u"cmd.exe"_s, {u"/c"_s, u"mklink"_s, u"/J"_s, QDir::toNativeSeparators(link), QDir::toNativeSeparators(game)});
#else
    QVERIFY(QFile::link(game, link));
#endif
    QVERIFY(QFileInfo::exists(link + u"/eboot.bin"_s));
    const Report looped = check(game, {}, false);
#ifdef Q_OS_WIN
    QVERIFY(QDir().rmdir(link)); // the junction, not what it leads to
#endif
    QVERIFY(QFileInfo::exists(QDir(game).filePath(u"eboot.bin"_s)));
    QCOMPARE(looped.verdict, u"OK"_s);
    QCOMPARE(looped.executables, 2);

    // Deeper than Windows' 260 characters.
    const QString deep = newFolder(), rel = QStringList(8, QString(40, u'd')).join(u'/') + u"/cut.prx"_s;
    makeGame(deep, {{rel, signedFile(kModule).chopped(1)}});
    const Report r = check(deep, {}, false);
    QCOMPARE(codes(r), QStringList{u"STOP CUT_OFF"_s});
    QCOMPARE(r.findings[0].files, QStringList{rel});
}

void TestBackportDumpCheck::missingFolderAndCancel()
{
    const Report none = check(newFolder(), {}, false);
    QCOMPARE(codes(none), QStringList({u"STOP NO_EBOOT"_s, u"WARN PARAM_JSON"_s}));

    // A cancelled check judges nothing: half a folder read is no finding.
    const QString game = newFolder();
    makeGame(game, {{u"eboot.bin"_s, QByteArray()}});
    const std::atomic_bool cancel{true};
    const Report r = check(game, {}, true, &cancel);
    QVERIFY(r.cancelled);
    QVERIFY(r.findings.empty() && r.verdict.isEmpty() && r.summary.isEmpty());
    QVERIFY(!stops(r));
}

QTEST_GUILESS_MAIN(TestBackportDumpCheck)
#include "tst_backport_dumpcheck.moc"
