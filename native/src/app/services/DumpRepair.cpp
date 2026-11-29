#include "app/services/DumpRepair.h"

#include "app/AppContext.h"
#include "app/backport/BackportCore.h"
#include "app/services/JobSubmit.h"
#include "core/Log.h"
#include "core/Tr.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>

namespace fw::repair {

QJsonObject newState(const tools::DumpRepairPlan& plan, const QJsonObject& options, const QString& checkFolder)
{
    return QJsonObject{{QStringLiteral("plan"), plan.toJson()},
                       {QStringLiteral("options"), options},
                       {QStringLiteral("checkFolder"), checkFolder.isEmpty() ? plan.folder : checkFolder},
                       {QStringLiteral("steps"), QJsonArray()}};
}

QString checkFolderOf(const QJsonObject& state)
{
    const QString f = state.value(QStringLiteral("checkFolder")).toString();
    return f.isEmpty() ? planOf(state).folder : f;
}

tools::DumpRepairPlan planOf(const QJsonObject& state) { return tools::DumpRepairPlan::fromJson(state.value(QStringLiteral("plan")).toObject()); }

void addStep(QJsonObject& state, const QString& step, const QString& status, const QString& tr, const QStringList& args)
{
    QJsonObject s{{QStringLiteral("step"), step},
                  {QStringLiteral("status"), status},
                  {QStringLiteral("tr"), tr},
                  {QStringLiteral("args"), QJsonArray::fromStringList(args)}};
    s.insert(QStringLiteral("text"), stepText(s, false));
    QJsonArray steps = state.value(QStringLiteral("steps")).toArray();
    steps.append(s);
    state.insert(QStringLiteral("steps"), steps);
    const QString line = QStringLiteral("Repair of %1, %2 (%3): %4")
                             .arg(QDir::toNativeSeparators(planOf(state).gameFolder), step, status, s.value(QStringLiteral("text")).toString());
    const Log log(QStringLiteral("repair"));
    if (status == QLatin1String("done"))
        log.info(line);
    else
        log.warn(line);
}

QString stepText(const QJsonObject& step, bool translated)
{
    const QString tr = step.value(QStringLiteral("tr")).toString();
    QString text = translated ? i18n::translate(tr) : tr;
    for (const QJsonValue& a : step.value(QStringLiteral("args")).toArray())
        text = text.arg(a.toString());
    return text;
}

bool allDone(const QJsonObject& state)
{
    for (const QJsonValue& v : state.value(QStringLiteral("steps")).toArray())
        if (v.toObject().value(QStringLiteral("status")).toString() != QLatin1String("done"))
            return false;
    return true;
}

Result<QString> checkAgain(AppContext& ctx, const QJsonObject& state)
{
    const tools::DumpRepairPlan plan = planOf(state);
    auto id = jobs::submitDumpCheck(ctx, checkFolderOf(state), plan.title, state);
    if (id.ok())
        ctx.queue().startNow(id.value()); // this job only; a paused queue stays paused
    return id;
}

tools::RepairContext contextFor(const QString& gameFolder, int firmware, bool backport)
{
    tools::RepairContext c;
    c.firmware = firmware;
    c.backport = backport;
    if (qEnvironmentVariableIsSet("FW_OFFLINE") && !qEnvironmentVariableIsSet("D97BETA_CONFIG_DIR"))
        return c;
    if (gameFolder.isEmpty())
        return c;
    const QJsonObject record = bp::activeLedgerRecord(gameFolder);
    if (record.isEmpty())
        return c;
    c.ledgerState = record.value(QStringLiteral("state")).toString();
    const QString journal = record.value(QStringLiteral("journal")).toString();
    if (!journal.isEmpty() && QFileInfo(journal).isFile())
        c.backupRun = QDir::toNativeSeparators(QFileInfo(journal).absolutePath()); // the run folder, as a restore chosen by hand
    return c;
}

QString trashName()
{
#ifdef Q_OS_WIN
    return FW_TR("Recycle Bin");
#else
    return FW_TR("Trash");
#endif
}

} // namespace fw::repair
