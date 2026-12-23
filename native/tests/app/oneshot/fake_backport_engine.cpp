// A stand-in PS5 Backport engine worker for the One Shot tests (MOCK: it
// speaks the worker protocol of app/backport/BackportHost.h and writes a
// made-up backport ZIP; it is never evidence of what the real engine does).
//
//   fw_fake_backport_engine --worker <job.json>
//
// Controlled through the folder named by FW_FAKE_ENGINE_DIR:
//   mode       "done" (default), "hold" (waits for "cancel" on stdin, or for
//              go.flag and then does "done"), "fail", "nochange", "meddle" (writes a file into the game folder, then "done")
//   starts.log one line per job: "<cmd> <target_sdk>"
//   job-<n>.json   a copy of every job file; last-job.json the newest
//   overlap.log    written when a job starts while another one runs (two
//              workers at once: what the engine lock must prevent)
//
// "done" writes, in output_root: "FW <N>xx <ID> <title> (<version>) backport
// files.zip" holding eboot.bin (new bytes), fakelib/libSceFakeBackport.sprx
// (added) and, when the game has one, sce_module/libc.prx (new bytes); a
// _backport_details folder; in backup_root an originals ZIP.

#include "core/Zip.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QThread>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>

namespace {

QString g_dir;

QByteArray readAll(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

void append(const QString& name, const QByteArray& line)
{
    QFile f(QDir(g_dir).filePath(name));
    if (f.open(QIODevice::Append))
        f.write(line + '\n');
}

void emitLine(const QJsonObject& o)
{
    const QByteArray b = QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n';
    std::fwrite(b.constData(), 1, size_t(b.size()), stdout);
    std::fflush(stdout);
}

void progress(const QString& stage, const QString& label, int pct, const QString& phase)
{
    emitLine({{QStringLiteral("event"), QStringLiteral("progress")},
              {QStringLiteral("stage"), stage},
              {QStringLiteral("label"), label},
              {QStringLiteral("detail"), QString()},
              {QStringLiteral("pct"), pct},
              {QStringLiteral("phase"), phase}});
}

void result(const QJsonObject& r)
{
    QJsonObject o = r;
    o.insert(QStringLiteral("event"), QStringLiteral("result"));
    emitLine(o);
}

int done(const QJsonObject& job, const QJsonObject& more = {})
{
    const QJsonObject game = job.value(QStringLiteral("game")).toObject();
    const QJsonObject options = job.value(QStringLiteral("options")).toObject();
    const int sdk = options.value(QStringLiteral("target_sdk")).toInt();
    const QString gamePath = QDir::fromNativeSeparators(game.value(QStringLiteral("path")).toString());
    const QString out = QDir::fromNativeSeparators(job.value(QStringLiteral("output_root")).toString());
    const QString bak = QDir::fromNativeSeparators(job.value(QStringLiteral("backup_root")).toString());
    progress(QStringLiteral("BASELINE"), QStringLiteral("Reading the game"), 10, QStringLiteral("engine"));
    progress(QStringLiteral("ENGINE"), QStringLiteral("Patching, signing and packaging"), 50, QStringLiteral("engine"));
    QDir().mkpath(out);
    QDir().mkpath(bak);
    const QString prefix = QStringLiteral("%1 %2 (%3)").arg(game.value(QStringLiteral("title_id")).toString(),
                                                           game.value(QStringLiteral("title")).toString(),
                                                           game.value(QStringLiteral("version")).toString());
    const QString zipPath = QDir(out).filePath(QStringLiteral("FW %1xx %2 backport files.zip").arg(sdk).arg(prefix));
    progress(QStringLiteral("EXPORT"), QStringLiteral("Writing the backport ZIP"), 90, QStringLiteral("export"));
    fw::zip::Writer w;
    if (!w.open(zipPath).ok())
        return 3;
    const QByteArray eboot = QByteArray("FAKE BACKPORT EBOOT sdk=") + QByteArray::number(sdk) + QByteArray(4000, 'B');
    bool ok = w.addData(QStringLiteral("eboot.bin"), eboot).ok()
              && w.addData(QStringLiteral("fakelib/libSceFakeBackport.sprx"), QByteArray("fake library sdk=") + QByteArray::number(sdk)).ok();
    if (QFileInfo(QDir(gamePath).filePath(QStringLiteral("sce_module/libc.prx"))).isFile())
        ok = ok && w.addData(QStringLiteral("sce_module/libc.prx"), QByteArray("FAKE BACKPORT LIBC sdk=") + QByteArray::number(sdk)).ok();
    ok = ok && w.finish().ok();
    if (!ok)
        return 3;
    QDir().mkpath(QDir(out).filePath(QStringLiteral("_backport_details")));
    QFile rep(QDir(out).filePath(QStringLiteral("_backport_details/report.json")));
    if (rep.open(QIODevice::WriteOnly))
        rep.write("{}");
    rep.close();
    const QString originals = QDir(bak).filePath(prefix + QStringLiteral(" original files.zip"));
    fw::zip::Writer o;
    if (o.open(originals).ok()) {
        (void)o.addData(QStringLiteral("eboot.bin"), readAll(QDir(gamePath).filePath(QStringLiteral("eboot.bin"))));
        (void)o.finish();
    }
    QJsonObject r{{QStringLiteral("status"), QStringLiteral("DONE")},
            {QStringLiteral("headline"), QStringLiteral("Backport files created by the fake engine")},
            {QStringLiteral("zip"), QJsonObject{{QStringLiteral("path"), QDir::toNativeSeparators(zipPath)}}},
            {QStringLiteral("originals_zip"), QJsonObject{{QStringLiteral("path"), QDir::toNativeSeparators(originals)}}},
            {QStringLiteral("output_dir"), QDir::toNativeSeparators(QDir(out).filePath(QStringLiteral("_backport_details")))}};
    for (auto it = more.begin(); it != more.end(); ++it)
        r.insert(it.key(), it.value());
    result(r);
    return 0;
}

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    const QStringList args = app.arguments();
    if (args.size() < 3 || args.at(1) != QLatin1String("--worker"))
        return 2;
    g_dir = qEnvironmentVariable("FW_FAKE_ENGINE_DIR");
    if (g_dir.isEmpty())
        g_dir = QFileInfo(args.at(0)).absolutePath();
    QDir().mkpath(g_dir);
    const QByteArray raw = readAll(args.at(2));
    const QJsonObject job = QJsonDocument::fromJson(raw).object();
    const QString cmd = job.value(QStringLiteral("cmd")).toString();
    if (cmd == QLatin1String("selftest")) {
        append(QStringLiteral("starts.log"), "selftest");
        result({{QStringLiteral("status"), QStringLiteral("DONE")}, {QStringLiteral("revision"), QStringLiteral("fake-oneshot")}});
        return 0;
    }

    // Two workers at once would share the engine's work folders.
    const QString running = QDir(g_dir).filePath(QStringLiteral("running-%1.flag").arg(QCoreApplication::applicationPid()));
    for (const QString& other : QDir(g_dir).entryList({QStringLiteral("running-*.flag")}, QDir::Files))
        append(QStringLiteral("overlap.log"), other.toUtf8());
    {
        QFile f(running);
        (void)f.open(QIODevice::WriteOnly);
    }
    struct Flag {
        QString path;
        ~Flag() { QFile::remove(path); }
    } flag{running};

    int n = 0;
    while (QFileInfo::exists(QDir(g_dir).filePath(QStringLiteral("job-%1.json").arg(n))))
        ++n;
    QFile::copy(args.at(2), QDir(g_dir).filePath(QStringLiteral("job-%1.json").arg(n)));
    QFile::remove(QDir(g_dir).filePath(QStringLiteral("last-job.json")));
    QFile::copy(args.at(2), QDir(g_dir).filePath(QStringLiteral("last-job.json")));
    append(QStringLiteral("starts.log"),
           cmd.toUtf8() + ' ' + QByteArray::number(job.value(QStringLiteral("options")).toObject().value(QStringLiteral("target_sdk")).toInt()));

    const QString mode = QString::fromUtf8(readAll(QDir(g_dir).filePath(QStringLiteral("mode")))).trimmed();
    if (mode == QLatin1String("fail")) {
        progress(QStringLiteral("BASELINE"), QStringLiteral("Reading the game"), 10, QStringLiteral("engine"));
        result({{QStringLiteral("status"), QStringLiteral("FAILED")},
                {QStringLiteral("headline"), QStringLiteral("BuildRefused: the fake engine refuses this game")}});
        return 0;
    }
    if (mode == QLatin1String("meddle")) {
        // An engine that writes into the game although Apply is off.
        const QString gamePath = QDir::fromNativeSeparators(job.value(QStringLiteral("game")).toObject().value(QStringLiteral("path")).toString());
        QFile f(QDir(gamePath).filePath(QStringLiteral("sce_sys/left-by-the-engine.txt")));
        if (f.open(QIODevice::WriteOnly))
            f.write("written with Apply off");
        f.close();
        return done(job);
    }
    if (mode == QLatin1String("findings")) // 0.3.6: built, with an import gap and module files left as they were
        return done(job, {{QStringLiteral("engine"),
                           QJsonObject{{QStringLiteral("import_check"),
                                        QJsonObject{{QStringLiteral("verdict"), QStringLiteral("AT_RISK")},
                                                    {QStringLiteral("summary"), QStringLiteral("Import check: 2 functions are missing on FW 4.03")}}}}},
                          {QStringLiteral("dump"), QJsonObject{{QStringLiteral("incomplete_note"), QStringLiteral("1 possible module was not converted")}}}});
    if (mode == QLatin1String("nochange")) {
        progress(QStringLiteral("BASELINE"), QStringLiteral("Reading the game"), 10, QStringLiteral("engine"));
        result({{QStringLiteral("status"), QStringLiteral("NO_CHANGE")},
                {QStringLiteral("headline"), QStringLiteral("No change needed for this firmware")}});
        return 0;
    }
    if (mode == QLatin1String("hold")) {
        progress(QStringLiteral("BASELINE"), QStringLiteral("Waiting in the test"), 5, QStringLiteral("engine"));
        std::atomic_bool cancelled{false}, eof{false};
        std::thread reader([&] {
            std::string line;
            while (std::getline(std::cin, line)) {
                if (line.rfind("cancel", 0) == 0) {
                    cancelled = true;
                    return;
                }
            }
            eof = true;
        });
        reader.detach();
        const QString go = QDir(g_dir).filePath(QStringLiteral("go.flag"));
        while (!cancelled && !eof && !QFileInfo::exists(go))
            QThread::msleep(20);
        if (cancelled || eof) {
            result({{QStringLiteral("status"), QStringLiteral("CANCELLED")}, {QStringLiteral("headline"), QStringLiteral("Cancelled by the test")}});
            std::fflush(stdout);
            QFile::remove(running);
            std::_Exit(0); // the reader thread is still blocked on stdin
        }
        QFile::remove(go);
    }
    return done(job);
}
