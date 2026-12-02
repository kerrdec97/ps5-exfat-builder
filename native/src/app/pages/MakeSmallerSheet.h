#pragma once

// "Make smaller…" (GitHub #101): the one sheet before image.smaller jobs, from
// Image tools (the open image) and the Library (the selected images or game
// folders). It looks inside every source on a worker thread (no file is
// read; a .pkg cannot be looked into without Sony's tools) and shows:
//
//   * the languages found, with their sizes, as boxes to keep (English and
//     the app's language ticked; every language when neither is there); for
//     a package every language the stripper knows, sizes unknown;
//   * the compression level where the format has one (FFPFSC, FPKG; 9), and a
//     note where it has none (.exfat, .ffpkg, .ffpfs: only the languages go);
//   * for a game folder, the format to build (FFPFSC by default);
//   * the output folder, and whether to keep a ZIP of the removed files;
//   * the room it needs per drive, and the package size note above ~162.5 GB.
//
// Make smaller queues one job per source (an existing image of that name is
// replaced only after the user said so). Nothing is written before that.

#include "app/ui/Sheet.h"
#include "engines/integration/Smaller.h"

#include <QJsonObject>
#include <QMap>

#include <functional>
#include <memory>
#include <vector>

class QCheckBox;
class QComboBox;

namespace fw {
class AppContext;
class CancellationSource;
}

namespace fw::ui {
class MessageRow;
class PathField;
class Switch;
} // namespace fw::ui

namespace fw::pages {

class MakeSmallerSheet : public ui::Sheet {
    Q_OBJECT
public:
    // `sources`: images, packages or game folders. They are looked into at
    // once unless `scans` are given (screenshots, tests).
    MakeSmallerSheet(AppContext& ctx, QWidget* host, const QStringList& sources,
                     const std::vector<integration::SmallerScan>& scans = {});
    ~MakeSmallerSheet() override;

    bool isScanning() const { return m_pending > 0; }
    const std::vector<integration::SmallerScan>& scans() const { return m_scans; }
    QStringList problems() const { return m_problems; } // sources that could not be looked into

    QStringList keepCodes() const;
    void setKeep(const QStringList& codes);
    QStringList shownCodes() const; // the language boxes, in order
    int level() const;
    void setLevel(int level);
    QString folderFormat() const; // a game folder's target format
    void setFolderFormat(const QString& format);
    QString outputFolder() const;
    void setOutputFolder(const QString& folder);
    bool keepBackup() const;
    void setKeepBackup(bool on);

    // The image.smaller parameters of every source that can be made smaller.
    QList<QJsonObject> jobParams() const;
    // The text under the options: the room needed, what goes, the package note.
    QString estimateText() const;
    bool packageWarningShown() const;
    // The beta note at the top (language removal is still being tested).
    QString betaNote() const;
    QPushButton* startButton() { return m_start; }
    QComboBox* levelBox() { return m_level; }

    // Queues the jobs (asks before replacing an existing image); the job ids.
    Result<QStringList> submit();
    // The same for parameters taken from a sheet that is closing (it goes
    // away after its answer): `host` holds the replace questions.
    static Result<QStringList> submitParams(AppContext& ctx, QWidget* host, const QList<QJsonObject>& params);

    // Opens the sheet over `host`'s window. Make smaller queues the jobs and
    // `toast` says what was queued (or why nothing was). The sheet goes away
    // by itself once it is answered.
    using Toast = std::function<void(ui::Tone, const QString&, const QString&)>;
    static MakeSmallerSheet* start(AppContext& ctx, QWidget* host, const QStringList& sources, Toast toast);

    // Specimen data for screenshots: a 48.5 GB exFAT image with six languages.
    static integration::SmallerScan demoScan(const QString& image);

signals:
    void scanned();

protected:
    // Once shown (the labels have their styled fonts), the height again.
    void showEvent(QShowEvent* e) override;

private:
    void onScanned(const QString& source, const Result<integration::SmallerScan>& result);
    void rebuildLanguages();
    void refresh();
    QString targetOf(const integration::SmallerScan& s) const;

    AppContext& m_ctx;
    QStringList m_sources;
    std::vector<integration::SmallerScan> m_scans;
    QStringList m_problems;
    int m_pending = 0;
    std::shared_ptr<CancellationSource> m_cancel;
    QMap<QString, bool> m_keep; // code -> ticked (kept across rebuilds)

    ui::MessageRow* m_betaNote = nullptr;
    QLabel* m_status = nullptr;
    QWidget* m_languages = nullptr;
    std::vector<QCheckBox*> m_boxes;
    QLabel* m_languageNote = nullptr;
    QWidget* m_levelRow = nullptr;
    QComboBox* m_level = nullptr;
    QLabel* m_levelNote = nullptr;
    QWidget* m_formatRow = nullptr;
    QComboBox* m_format = nullptr;
    ui::PathField* m_output = nullptr;
    ui::Switch* m_backup = nullptr;
    QLabel* m_estimate = nullptr;
    QLabel* m_packageNote = nullptr;
    QPushButton* m_start = nullptr;
};

} // namespace fw::pages
