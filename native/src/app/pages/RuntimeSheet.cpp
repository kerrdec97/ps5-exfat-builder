#include "app/pages/RuntimeSheet.h"

#include "app/AppContext.h"
#include "app/services/JobSubmit.h"
#include "app/services/RuntimeInfo.h"
#include "core/FileUtil.h"
#include "core/Tr.h"
#include "engines/ampr/Runtime.h"
#include "engines/integration/GameRuntime.h"
#include "engines/integration/ZstdImage.h"

#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrentRun>

namespace fw::pages {

using namespace ui;
using namespace theme;

namespace {

constexpr int kShownGames = 12;

QString countText(qint64 n, const QString& one, const QString& many) { return (n == 1 ? one : many).arg(formatCount(n)); }

QString nameOf(const QString& path) { return QFileInfo(path).fileName(); }

} // namespace

QString RuntimeSheet::skipReason(Mode mode, const Target& t)
{
    const QString f = integration::imageFormatByName(t.path);
    if (f == u"ffpfs" || f == u"ffpfsc")
        return FW_TR("a PFS image cannot be changed in place: convert it to .exfat or .ffpkg first (Image tools › Convert)");
    if (!t.known)
        return {};
    if (mode == Mode::Remove && t.packed)
        return FW_TR("its files are in packs, so it cannot run without the runtime");
    if (!t.hasRuntime)
        return mode == Mode::Update ? FW_TR("no runtime: the game does not use one") : FW_TR("no runtime to remove");
    return {};
}

RuntimeSheet::RuntimeSheet(QWidget* host, Mode mode, QList<Target> targets)
    : Sheet(host, mode == Mode::Update ? FW_TR("Update the AMPR runtime") : FW_TR("Remove the AMPR runtime"), Icon::None, size::dialogWide),
      m_mode(mode), m_targets(std::move(targets))
{
    if (mode == Mode::Update) {
        addText(FW_TR("fakelib/libSceAmpr.sprx is replaced and ampr_emu.index is brought up to date. Other files in fakelib stay as "
                      "they are. Images are changed in place and verified, folders file by file."));
        auto* row = new QWidget(this);
        auto* h = hbox(row, space::md);
        auto* l = label(FW_TR("Use a libSceAmpr.sprx of my own"), TextStyle::Body, color::fg_1, row);
        l->setWordWrap(true);
        m_own = new Switch(row);
        m_own->setAccessibleName(FW_TR("Use a libSceAmpr.sprx of my own"));
        h->addWidget(l, 1);
        h->addWidget(m_own, 0, Qt::AlignVCenter);
        body()->addWidget(row);
        m_file = new PathField(PathField::Mode::OpenFile, this);
        m_file->setDialogTitle(FW_TR("Choose a libSceAmpr.sprx"));
        m_file->setFilter(FW_TR("AMPR runtime (*.sprx)"));
        m_file->setPlaceholder(FW_TR("libSceAmpr.sprx from an ampr-emu-ng release"));
        body()->addWidget(m_file);
        m_fileNote = caption(FW_TR("The bundled ampr-emu-ng %1 is used.").arg(QString::fromLatin1(ampr::kBundledRuntimeVersion)), this);
        m_fileNote->setWordWrap(true);
        body()->addWidget(m_fileNote);
        m_newer = addCheckbox(FW_TR("Also replace a newer ampr-emu-ng"));
        m_newer->setToolTip(FW_TR("Off: a game whose runtime is a newer ampr-emu-ng than the chosen one keeps it."));
        connect(m_own, &QAbstractButton::toggled, this, [this](bool) { refresh(); });
        connect(m_file, &PathField::pathChanged, this, [this](const QString& p) { checkFile(p); });
    } else {
        addText(FW_TR("fakelib/libSceAmpr.sprx and ampr_emu.index are removed, so the game starts without the AMPR emulator, as Kraken "
                      "Mount 0.4.3 recommends for games that carry their own. Other files in fakelib stay. Update runtime… puts the "
                      "bundled one back."));
    }

    // The games, with what they hold now or why they are left out.
    m_lines.clear();
    QStringList kept, skipped;
    for (const Target& t : m_targets) {
        const QString why = skipReason(mode, t);
        if (why.isEmpty())
            kept << (t.runtime.isEmpty() ? nameOf(t.path) : QStringLiteral("%1 · %2").arg(nameOf(t.path), t.runtime));
        else
            skipped << QStringLiteral("%1 · %2").arg(nameOf(t.path), why);
    }
    const auto list = [this](const QStringList& lines) {
        QStringList shown = lines.mid(0, kShownGames);
        if (lines.size() > shown.size())
            shown << FW_TR("… and %1 more").arg(formatCount(lines.size() - shown.size()));
        auto* l = monoLabel(shown.join(u'\n'), this, color::fg_2);
        l->setWordWrap(true);
        keepLeftToRight(l);
        body()->addWidget(l);
        m_lines << shown;
    };
    if (!kept.isEmpty()) {
        body()->addWidget(label(mode == Mode::Update ? countText(kept.size(), FW_TR("%1 game is updated"), FW_TR("%1 games are updated"))
                                                     : countText(kept.size(), FW_TR("%1 game loses its runtime"), FW_TR("%1 games lose their runtime")),
                                TextStyle::BodyStrong, color::fg_0, this));
        list(kept);
    }
    if (!skipped.isEmpty()) {
        body()->addWidget(label(countText(skipped.size(), FW_TR("%1 game is left out"), FW_TR("%1 games are left out")), TextStyle::BodyStrong,
                                color::fg_0, this));
        list(skipped);
    }

    addButton(FW_TR("Cancel"), Role::Safe);
    m_go = addButton(mode == Mode::Update ? FW_TR("Update") : FW_TR("Remove"), mode == Mode::Update ? Role::Primary : Role::Destructive);
    m_go->setObjectName(QStringLiteral("runtime-go"));
    refresh();
}

QStringList RuntimeSheet::chosen() const
{
    QStringList out;
    for (const Target& t : m_targets)
        if (skipReason(m_mode, t).isEmpty())
            out << t.path;
    return out;
}

QString RuntimeSheet::sprx() const { return m_own && m_own->isChecked() ? m_checkedFile : QString(); }

bool RuntimeSheet::allowNewer() const { return m_newer && m_newer->isChecked(); }

QStringList RuntimeSheet::shownTexts() const { return m_lines; }

void RuntimeSheet::refresh()
{
    bool ready = !chosen().isEmpty();
    if (m_own) {
        const bool own = m_own->isChecked();
        m_file->setVisible(own);
        if (!own)
            m_fileNote->setText(FW_TR("The bundled ampr-emu-ng %1 is used.").arg(QString::fromLatin1(ampr::kBundledRuntimeVersion)));
        else if (m_file->path().isEmpty())
            m_fileNote->setText(FW_TR("Choose the libSceAmpr.sprx to put in the games."));
        ready = ready && (!own || !m_checkedFile.isEmpty());
    }
    m_go->setEnabled(ready);
    refit();
}

// The chosen file is read and identified on a worker (it may be on a slow
// drive); only a libSceAmpr build of ampr-emu-ng or ampr_emu can be used.
void RuntimeSheet::checkFile(const QString& path)
{
    m_checkedFile.clear();
    m_file->setError({});
    const quint64 id = ++m_check;
    if (path.isEmpty()) {
        refresh();
        return;
    }
    m_fileNote->setText(FW_TR("Reading %1…").arg(nameOf(path)));
    refresh();
    QPointer<RuntimeSheet> self(this);
    (void)QtConcurrent::run([self, path, id] {
        QString error;
        ampr::RuntimeInfo info;
        QFile f(toLongPath(path));
        if (!f.open(QIODevice::ReadOnly) || f.size() > 64LL * 1024 * 1024) {
            error = FW_TR("This file cannot be read, or it is far too large for a runtime.");
        } else {
            auto checked = integration::checkRuntimeCandidate(f.readAll(), QFileInfo(path).fileName());
            if (checked.ok())
                info = checked.value();
            else
                error = FW_TR("This is not a libSceAmpr.sprx of ampr-emu-ng or ampr_emu.");
        }
        QMetaObject::invokeMethod(QCoreApplication::instance(), [self, path, id, error, info] {
            if (!self || id != self->m_check)
                return;
            if (error.isEmpty()) {
                self->m_checkedFile = path;
                self->m_fileNote->setText(FW_TR("%1 is used.").arg(runtimeLabel(info)));
            } else {
                self->m_file->setError(error);
                self->m_fileNote->setText(QString());
            }
            self->refresh();
        }, Qt::QueuedConnection);
    });
}

QStringList queueRuntimeChanges(AppContext& ctx, RuntimeSheet::Mode mode, const QStringList& paths, const QString& sprx, bool allowNewer,
                                const std::function<void(Tone, const QString&, const QString&)>& toast)
{
    QStringList started, failed;
    for (const QString& p : paths) {
        auto r = jobs::submitRuntimeChange(ctx, p, mode == RuntimeSheet::Mode::Remove, sprx, allowNewer);
        if (r.ok())
            started << r.value();
        else
            failed << QStringLiteral("%1: %2").arg(nameOf(p), r.error().message);
    }
    ctx.queue().startNow(started); // in this order; a paused queue stays paused for the rest
    if (toast && !started.isEmpty())
        toast(Tone::Info, countText(started.size(), FW_TR("%1 runtime job queued"), FW_TR("%1 runtime jobs queued")),
              FW_TR("Each game is checked again before it is changed. Follow them in the Queue."));
    if (toast && !failed.isEmpty())
        toast(started.isEmpty() ? Tone::Err : Tone::Warn,
              countText(failed.size(), FW_TR("%1 game not changed"), FW_TR("%1 games not changed")),
              failed.mid(0, 4).join(u'\n') + (failed.size() > 4 ? FW_TR("\n… and %1 more").arg(failed.size() - 4) : QString()));
    return started;
}

QStringList changeRuntime(AppContext& ctx, QWidget* host, RuntimeSheet::Mode mode, const QList<RuntimeSheet::Target>& targets,
                          const std::function<void(Tone, const QString&, const QString&)>& toast)
{
    if (targets.isEmpty())
        return {};
    auto* s = new RuntimeSheet(host, mode, targets);
    if (s->exec() != 1)
        return {};
    return queueRuntimeChanges(ctx, mode, s->chosen(), s->sprx(), s->allowNewer(), toast);
}

} // namespace fw::pages
