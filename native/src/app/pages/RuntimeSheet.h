#pragma once

// "Update runtime…" and "Remove runtime…" (Library › Games and Images, Image
// tools): the confirmation that lists the games, says which are left out and
// why, and for an update where the new runtime comes from (the bundled pinned
// ampr-emu-ng, or a libSceAmpr.sprx the user picks, identified before it can
// be used). Each game it keeps becomes one game.runtime job
// (engines/integration/GameRuntime.h), which checks everything again.

#include "app/ui/Sheet.h"

#include <QFutureWatcher>
#include <QList>
#include <QString>
#include <QStringList>

#include <functional>

namespace fw {
class AppContext;
}

namespace fw::ui {
class PathField;
class Switch;
} // namespace fw::ui

namespace fw::pages {

class RuntimeSheet : public ui::Sheet {
    Q_OBJECT
public:
    enum class Mode { Update, Remove };
    struct Target {
        QString path;            // game folder or image
        bool known = false;      // the fields below were read (else the job finds out)
        bool hasRuntime = false;
        bool packed = false;     // zstd or LZ4 packs
        QString runtime;         // ui::runtimeLabel(), "" = none
    };

    RuntimeSheet(QWidget* host, Mode mode, QList<Target> targets);

    Mode mode() const { return m_mode; }
    // The games that get a job, in the order given.
    QStringList chosen() const;
    // "" = the bundled runtime.
    QString sprx() const;
    bool allowNewer() const;
    QPushButton* goButton() const { return m_go; }
    ui::Switch* ownFileSwitch() const { return m_own; }
    ui::PathField* fileField() const { return m_file; }
    // Every line the list shows (tests).
    QStringList shownTexts() const;
    // Why `t` is left out ("" when it gets a job).
    static QString skipReason(Mode mode, const Target& t);

private:
    void refresh();
    void checkFile(const QString& path);

    Mode m_mode;
    QList<Target> m_targets;
    ui::Switch* m_own = nullptr;
    ui::PathField* m_file = nullptr;
    QLabel* m_fileNote = nullptr;
    QCheckBox* m_newer = nullptr;
    QPushButton* m_go = nullptr;
    QStringList m_lines;
    QString m_checkedFile; // the chosen file, once it was identified as a runtime
    quint64 m_check = 0;
};

// Queues one game.runtime job per path (started now, in this order) and
// says what happened through `toast` (tone, title, body). Returns the job ids.
QStringList queueRuntimeChanges(AppContext& ctx, RuntimeSheet::Mode mode, const QStringList& paths, const QString& sprx,
                                bool allowNewer, const std::function<void(ui::Tone, const QString&, const QString&)>& toast);

// The sheet over `host` and, when confirmed, the jobs. Returns their ids.
QStringList changeRuntime(AppContext& ctx, QWidget* host, RuntimeSheet::Mode mode, const QList<RuntimeSheet::Target>& targets,
                          const std::function<void(ui::Tone, const QString&, const QString&)>& toast);

} // namespace fw::pages
