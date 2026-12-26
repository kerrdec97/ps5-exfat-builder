#pragma once

// DependencyRow (§4.22) and DependencyList: rows bound to DependencyRegistry
// results with Check again, Copy report and "how to fix".

#include "app/ui/Widgets.h"
#include "core/Dependencies.h"

#include <QHash>
#include <QWidget>

namespace fw {
class AppContext;
}

namespace fw::ui {

class DependencyRow : public QWidget {
    Q_OBJECT
public:
    explicit DependencyRow(const QString& id, const QString& name, QWidget* parent = nullptr);
    // `pathChosen`: the setting that holds the tool's path (info.settingKey)
    // has a value. A missing optional tool the user supplies is "Not set"
    // (neutral) until a path is chosen; a chosen one that is missing is an error.
    void setInfo(const DependencyInfo& info, bool pathChosen = false);
    void setChecking();
    Badge* badge() const { return m_badge; } // tests
    ElideLabel* detailLabel() const { return m_detail; } // tests
    // The probe's fixJob as a button ("Download Wine (about 64 MB)"), shown
    // while the tool is not ready; hidden otherwise.
    QPushButton* fixJobButton() const { return m_fixJob; }
    QString id() const { return m_id; }
    void setDivider(bool on);
signals:
    void fixRequested(const QString& id, const QString& howToFix, const QString& settingKey);
    void fixJobRequested(const QString& id, const QString& kind);

protected:
    void paintEvent(QPaintEvent* e) override;

private:
    QString m_id;
    QLabel* m_icon;
    ElideLabel* m_name;
    ElideLabel* m_detail;
    Badge* m_badge;
    QPushButton* m_fixJob;
    Link* m_fix;
    DependencyInfo m_info;
    bool m_divider = true;
};

// A card body listing dependencies (all, or a subset by id). Probes run on a
// worker thread through AppContext::checkDependenciesAsync().
class DependencyList : public QWidget {
    Q_OBJECT
public:
    DependencyList(AppContext& ctx, const QStringList& ids = {}, QWidget* parent = nullptr);
    int readyCount() const;
    int total() const { return int(m_rows.size()); }
    int problemCount() const; // Missing / Outdated / Error
    QString report() const;   // JSON text for the clipboard
    void refresh();           // re-read the registry's last results
    void checkAgain();
    bool isEmpty() const { return m_rows.isEmpty(); }
    DependencyRow* row(const QString& id) const { return m_rows.value(id); } // tests
signals:
    void changed();
    void fixRequested(const QString& id, const QString& howToFix, const QString& settingKey);
    void fixJobRequested(const QString& id, const QString& kind);

private:
    AppContext& m_ctx;
    QStringList m_ids;
    QHash<QString, DependencyRow*> m_rows;
    QStringList m_order; // row order
    QList<DependencyInfo> m_last;
};

} // namespace fw::ui
