#pragma once

// The one confirmation of a dump repair (GitHub #26; Library › Check dump ›
// Repair…). It lists exactly what will happen, in order: the junk that goes
// to the Recycle Bin / Trash (by name), the restore of the originals from the
// app's backup, the backport for the console's firmware (chosen here; the
// default is the Backport tab's Target SDK), and what the repair cannot do
// (files that need a new copy from the original dump, names to change by
// hand). Nothing in the dump changes before Repair is clicked. The plan is
// made again whenever the firmware or the backport switch changes.

#include "app/ui/Sheet.h"
#include "engines/tools/DumpRepair.h"

#include <QJsonObject>

#include <functional>

class QComboBox;

namespace fw::pages {

class DumpRepairSheet : public ui::Sheet {
    Q_OBJECT
public:
    // `planner` makes the plan for a firmware and the backport switch;
    // `options`: the Backport tab's options (LibraryStore::backportOptions()).
    using Planner = std::function<tools::DumpRepairPlan(int firmware, bool backport)>;
    DumpRepairSheet(QWidget* host, Planner planner, int firmware, const QJsonObject& options);

    tools::DumpRepairPlan plan() const { return m_plan; }
    int firmware() const;
    bool backportWanted() const;
    QComboBox* firmwareBox() { return m_firmware; }
    ui::Switch* backportSwitch() { return m_backport; }
    QPushButton* repairButton() { return m_repair; }
    // Every text the plan part shows, in order (tests).
    QStringList shownTexts() const;

    // Sample details for screenshots: a half-backported dump with junk and no cover.
    static QJsonObject demoDetails();

private:
    void refresh();
    Planner m_planner;
    QJsonObject m_options;
    tools::DumpRepairPlan m_plan;
    QComboBox* m_firmware = nullptr;
    ui::Switch* m_backport = nullptr;
    QWidget* m_backportRow = nullptr;
    QWidget* m_view = nullptr;
    QPushButton* m_repair = nullptr;
};

} // namespace fw::pages
