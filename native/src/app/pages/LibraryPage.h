#pragma once

// Library: tabs Games, Images, Languages and DLC emulator.
//
//  * Games  — the dumps found in the library folders as a cover-art grid or a
//             list (LibraryGrid): title, ID, version, size and the formats this
//             game exists in (its folder plus any image of it found in the
//             library and output folders); search, filter, sort; bulk build /
//             backport / remove; per game build, FPKG, pack with zstd,
//             backport, languages, DLC list, rename, show in folder; "Check
//             dump…" (tools.dump.check, read-only) for one game or the
//             selection, with the result in a toast and a details sheet
//             (DumpCheckSheet) that stays available as "Show last check".
//  * Images — .exfat / .ffpkg / .ffpfs / .ffpfsc files in the library folders,
//             their sub-folders and the default output folder, with the title
//             and ID read from inside each image (services/ImageInfo); open in
//             Image tools, verify, rename (by title ID, name and version, or a
//             template): "Rename images…" in the tool row for the whole list,
//             "Rename…" in the selection bar and the context menu.
//  * Languages — the language stripper: scan, keep/remove per language, backup, restore.
//  * DLC emulator — the dlc_emu.ini editor (DlcEmuEditor).

#include "app/pages/DlcEmuEditor.h"
#include "app/pages/Page.h"
#include "app/services/AppStores.h"
#include "app/services/ImageInfo.h"

#include <QCheckBox>
#include <QDateTime>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QPointer>
#include <QStackedWidget>
#include <QTabBar>
#include <QTableWidget>

#include <functional>
#include <vector>

class QMenu;

namespace fw::ui {
class DropZone;
class LibraryGrid;
class RuntimeProbe;
class Sheet;
} // namespace fw::ui

namespace fw::pages {

class DumpCheckSheet;
class DumpRepairSheet;
class MakeSmallerSheet;

// The library after a scan of `scanFolders` listed `scanned`. Games that were
// already known keep what is not read from disk (when they were first seen,
// their status and backport notes); new ones are stamped `now`. A known game
// the scan did not list is dropped when it lives under a scan folder that can
// be reached (it is gone), and kept when its scan folder cannot be reached
// right now, or when it was added by hand from outside every scan folder and
// `stillThere(folder)` says so.
std::vector<ui::LibraryGame> mergeScanResult(const std::vector<ui::LibraryGame>& known, std::vector<ui::LibraryGame> scanned,
                                             const QStringList& scanFolders, const QDateTime& now,
                                             const std::function<bool(const QString&)>& stillThere);

// The file name an image is renamed to: `typed`, made safe, with the
// extension of the image it is (a name typed without it keeps the image an image).
QString imageRenameTarget(const QString& typed, const QString& sourcePath);

class LibraryPage : public Page {
    Q_OBJECT
public:
    enum Tab { GamesTab = 0, ImagesTab, LanguagesTab, DlcTab };

    LibraryPage(AppContext& ctx, JobQueueModel& queueModel, ui::LibraryStore& library, QWidget* parent = nullptr);
    void refresh() override;
    bool acceptsDrop(const QList<QUrl>& urls) const override;
    void dropUrls(const QList<QUrl>& urls) override;
    void setDragHighlight(bool on) override;
    void navigateWith(const QVariantMap& args) override;
    QString statusContext() const override;
    // Unsaved edits in the dlc_emu.ini editor ("" when there are none).
    QString unsavedChanges() const override;
    QStringList demoStates() const override;
    void applyDemoState(const QString& name) override;
    void clearDemoState() override;

    void setTab(Tab tab);
    Tab tab() const { return Tab(m_tabs->currentIndex()); }
    ui::LibraryGrid* gamesView() { return m_gamesGrid; }
    ui::LibraryGrid* imagesView() { return m_imagesGrid; }
    // The image scan: library folders, their sub-folders and the default output folder.
    void scanImages();
    bool isScanningImages() const;
    const QList<ui::ImageSummary>& images() const { return m_images; }
    QStringList imageFolders() const;

    // "PPSA01325 Astro Bot (01.002.000).exfat" for preset "id" | "id-title" | "id-title-version";
    // "PPSA01325 - Astro Bot.exfat" for "id-dash-title"; for "custom" the name
    // `customTemplate` renders (the Build page's tokens, gameinfo::renderImageName).
    // An image without a title ID keeps its name.
    static QString imageFileName(const ui::ImageSummary& image, const QString& preset, const QString& customTemplate = {});
    // Renames image files (never over an existing file). Returns how many were renamed.
    int renameImages(const QList<QPair<QString, QString>>& renames, QStringList* skipped = nullptr);

    // Dump check: one read-only tools.dump.check job per game folder, started
    // now. Returns how many were started. When one finishes, a toast says what
    // it found and offers the details.
    int checkDumps(const QStringList& folders);
    // The last check of `folder` in this session.
    bool hasDumpCheck(const QString& folder) const { return m_dumpChecks.contains(folder); }
    // Opens its details sheet (nullptr when the folder was not checked).
    DumpCheckSheet* showDumpCheck(const QString& folder);
    // Dump repair (#26): the confirmation for the last check of `folder`
    // (nullptr when there is none, or a repair of it is under way). Repair
    // starts it: tools.dump.tidy, then the Backport tab, then the check again,
    // whose result opens by itself (app/services/DumpRepair.h).
    DumpRepairSheet* openRepair(const QString& folder);
    // A repair of this folder is in its junk step.
    bool isRepairing(const QString& folder) const { return m_repairing.contains(folder); }
    // Make smaller (GitHub #101) for images or game folders: the sheet
    // (nullptr when none of them can be made smaller, e.g. .zstd images).
    MakeSmallerSheet* makeSmaller(const QStringList& sources);

private:
    // Games
    QWidget* buildGamesTab();
    QWidget* buildImagesTab();
    QWidget* buildLanguagesTab();
    void rebuildGames();
    void rebuildFolders();
    void updateGameSelection();
    void addFolders();
    void addFolder(const QString& dir);
    void scan();
    void renameGame(const QString& folder);
    void renameDumps();
    void showRenamePreview(const QJsonArray& items, const QString& preset);
    void applyRename(const QJsonArray& items);
    void gameMenu(const QString& folder, const QPoint& pos);
    void buildSelected();
    const std::vector<ui::LibraryGame>& games() const;
    void removeGames(const QStringList& folders);
    const ui::LibraryGame* game(const QString& folder) const;
    QStringList formatsOf(const ui::GameSummary& g) const;
    QString gameTitle(const QString& folder) const; // the game's title, else the folder's name
    void toastWithAction(ui::Tone tone, const QString& title, const QString& body, const QString& actionText, std::function<void()> action);
    // Images
    void rebuildImages();
    void updateImageSelection();
    void imageMenu(const QString& path, const QPoint& pos);
    void openInImageTools(const QString& image, const QString& action);
    void verifyImages(const QStringList& paths);
    void renameImagesSheet(const QStringList& paths);
    ui::Sheet* buildRenameImagesSheet(const QList<ui::ImageSummary>& list, std::function<QList<QPair<QString, QString>>()>& renames);
    const ui::ImageSummary* image(const QString& path) const;
    // Languages
    void languageScan();
    void rebuildLanguages();
    void applyQuickKeep(const QStringList& keepCodes);
    void stripLanguages();
    void restoreLanguages();
    void updateLanguageSummary();
    void onJobFinished(const QString& id);
    // Dump repair steps run from here.
    void startRepair(QJsonObject state);
    void repairAfterJunk(QJsonObject state);
    // AMPR runtime (game folders and images): "Update runtime…" / "Remove
    // runtime…" with what is known of each (RuntimeSheet), and the menu of both.
    void changeRuntimes(const QStringList& paths, bool remove);
    void addRuntimeActions(QMenu* menu, const QStringList& paths);
    ui::RuntimeProbe* m_runtimes = nullptr; // the runtime of each game folder

    ui::LibraryStore& m_library;
    ui::GameInfoReader* m_reader;
    ui::ImageScanner* m_scanner;
    QTabBar* m_tabs;
    QStackedWidget* m_stack;
    // Rescan, Add folder… and the overflow menu (last): Games and Images only,
    // the tabs they act on.
    QWidget* m_headerActions = nullptr;
    QPushButton* m_rescan = nullptr;
    QPushButton* m_addFolder = nullptr;
    void updateHeaderActions();

    // games
    QLineEdit* m_search;
    QComboBox* m_filter;
    QComboBox* m_sort;
    QLabel* m_gamesCount;
    ui::Segmented* m_gamesView;
    QWidget* m_folders;
    ui::Card* m_gamesSelection;
    QLabel* m_gamesSelectionText;
    QPushButton* m_gamesCheck;
    QPushButton* m_gamesSmaller = nullptr; // Make smaller… (game folders into a smaller image)
    struct DumpCheck {
        QJsonObject details; // JobOutcome::details of the job
        QString summary;
        QString title;
        QDateTime checkedAt;
    };
    QHash<QString, DumpCheck> m_dumpChecks; // game folder -> its last check (this session)
    QHash<QString, QJsonObject> m_repairJobs; // tools.dump.tidy job id -> the repair's account
    QSet<QString> m_repairing;                // checked folders whose repair is in its junk step
    ui::LibraryGrid* m_gamesGrid;
    ui::DropZone* m_gamesDrop;
    ui::EmptyState* m_gamesNoMatch;
    ui::EmptyState* m_gamesNone;
    QString m_scanJobId;
    QStringList m_pendingAdds;
    QString m_renamePreviewId, m_renameApplyId, m_renameUndoId;
    QString m_renameSource, m_renamePreset, m_renameDest;

    // images
    QLineEdit* m_imageSearch;
    QComboBox* m_imageFormat;
    QComboBox* m_imageSort;
    QLabel* m_imagesCount;
    ui::Segmented* m_imagesView;
    ui::Card* m_imagesSelection;
    QLabel* m_imagesSelectionText;
    QPushButton* m_imagesOpen;
    QPushButton* m_imagesSmaller = nullptr; // Make smaller…
    QPushButton* m_imagesRename; // tool row: rename every listed image (shown while nothing is selected)
    QString m_imageRenamePattern = QStringLiteral("id-title-version"); // the rename sheet's last pattern and template
    QString m_imageRenameTemplate;
    ui::LibraryGrid* m_imagesGrid;
    ui::EmptyState* m_imagesEmpty;
    ui::EmptyState* m_imagesNoMatch;
    QList<ui::ImageSummary> m_images;
    QString m_imageFoldersKey; // the folders the last scan covered

    // languages
    ui::PathField* m_langFolder;
    QCheckBox* m_langBatch;
    QPushButton* m_langScan;
    ui::UnavailableState* m_langUnavailable;
    ui::Card* m_langCard;
    QTableWidget* m_langTable;
    ui::EmptyState* m_langEmpty;
    QWidget* m_chips;
    QLabel* m_langSummary;
    QPushButton* m_langStrip;
    QPushButton* m_langRestore;
    DlcEmuEditor* m_dlc;
    QString m_langJobId;
    QJsonArray m_langGames; // last scan result

    // screenshots
    bool m_demo = false;
    QPointer<QWidget> m_demoSheet;
    std::vector<ui::LibraryGame> m_demoGames;
};

} // namespace fw::pages
