#pragma once

// Build (Main artboard): one page for every output the app makes.
//
//   Source       drop zone → game strip. A folder or an archived dump (.zip,
//                .7z, .rar; unpacked by the job) for every format; with FPKG also an
//                .exfat / .ffpfs / .ffpfsc / .ffpkg image or a .gp5 project.
//                A wrapper folder is searched for the game folder below it.
//   Format       six tiles (exFAT, FFPKG, PFS, FPKG, Packed folder, ZSTD image)
//                and, under them, the two or three settings people change for
//                that output. Packed folder is no image: the game folder with
//                its files in zstd packs (ampr.pack), for a USB drive or an FTP
//                upload. ZSTD image (experimental, GitHub #98) is one .zstd
//                file: an exFAT image with the game in zstd packs, for Kraken
//                Mount MOD (image.build.zstd, format exfat).
//   Package      FPKG only: package type (App, Add-on, Update, Backport),
//                content ID, title, version, add-on / update fields, and the
//                backport updates (4.xx / 5.xx+ backport files, folder or ZIP):
//                with App they are built as separate updates next to the new
//                package; Backport builds them against an existing base .pkg.
//   Save to      output folder and the file name (editable; preset from
//                Settings › Build › Output name).
//   Advanced     one folded section with the rest of that format's per-job
//                settings and "Verification & after the build".
//
// Each format has its own JobOptionsPanel (key filter per format); its rows
// are placed in the Format card or the Advanced section, so a format never
// shows another format's options. submit() sends the current format's
// overrides only.

#include "app/pages/Page.h"
#include "app/services/GameInfo.h"
#include "app/ui/Components.h"
#include "core/FileUtil.h"

#include <QComboBox>
#include <QEventLoop>
#include <QElapsedTimer>
#include <QHash>
#include <QPointer>
#include <QSet>

#include "core/Cancellation.h"

#include <atomic>
#include <functional>
#include <memory>

class QMenu;
class QTimer;

namespace fw::pages {

class GameRootsBox;

// Format values of the page (navigateWith {"format": ...}); images use the
// jobs::kFormat* values ("exfat", "ffpkg", "ffpfsc", "ffpfs").
inline const QString kFormatFpkg = QStringLiteral("fpkg");
// The game folder with its files in zstd packs (ampr.pack): a folder, no image.
inline const QString kFormatZstdFolder = QStringLiteral("zstd");

class BuildImagePage : public JobFormPage {
    Q_OBJECT
public:
    BuildImagePage(AppContext& ctx, JobQueueModel& queueModel, QWidget* parent = nullptr);
    bool acceptsDrop(const QList<QUrl>& urls) const override;
    void dropUrls(const QList<QUrl>& urls) override;
    void navigateWith(const QVariantMap& args) override;
    void refresh() override;
    void onShown() override;
    QString statusContext() const override;
    QStringList demoStates() const override;
    void applyDemoState(const QString& name) override;
    void clearDemoState() override;
    void setDragHighlight(bool on) override;
    bool openOutputWhenDone() const override;

    void setSource(const QString& path);
    QString source() const;
    // "exfat", "ffpkg", "ffpfsc", "ffpfs" (PFS tile, uncompressed), "fpkg", "zstd" (packed folder)
    // or "zstdimage" (jobs::kFormatZstdImage, the .zstd file).
    void setFormat(const QString& format);
    QString format() const;
    // Image formats: the file name with its extension; FPKG: the expected package name; packed folder: the folder name.
    QString fileName() const;
    void setFileStem(const QString& stem); // as if typed by the user
    void setOutputFolder(const QString& dir); // as if chosen with Browse…
    bool fileNameEdited() const { return m_nameEdited; }
    // Real flow + demo state. `reserve` is the free-space reserve that was counted on top of `needed`.
    void showSpaceError(qint64 needed, qint64 free, const QString& drive, qint64 reserve = 0);

    // Introspection for tests and screenshots.
    ui::JobOptionsPanel* optionsPanel(const QString& format) const; // panel of a tile ("ffpfs" → the PFS panel)
    QStringList visibleOptionKeys() const; // setting rows of the current format that are not hidden
    QStringList essentialOptionKeys() const; // the rows shown in the Format card
    ui::Disclosure* advancedSection() const { return m_advanced; }
    const ui::GameSummary& summary() const { return m_summary; }
    QWidget* packageCard() const { return m_packageCard; }
    QString sourceMessage() const;
    QStringList gameRootChoices() const { return m_rootChoices; }
    // The largest single file the output can have (what a FAT32 drive limits); 0 = no such limit known.
    qint64 largestOutputFileBytes() const;
    // The ZSTD image tile's note: what loads a .zstd and that it is experimental.
    QWidget* zstdImageNote() const { return m_zstdImageNote; }
    ui::Segmented* exfatKind() const { return m_exfatKind; } // exFAT: Standard / Compressed
    // "Which format do I need?" on the Format card, and the sheet it opens
    // (FormatHelperSheet; null while none is open).
    ui::Link* formatHelpLink() const { return m_formatHelp; }
    QWidget* formatHelperSheet() const { return m_helperSheet; }
    void openFormatHelper();
    // FPKG: "Title for all languages" (GitHub #94, default on).
    ui::Switch* titleAllLanguagesSwitch() const { return m_titleAll; }
    // FPKG App builds: "DLC to include" (GitHub #95), DLC folders packed with
    // the game as addcont<N>, each with a dlc_emu.ini entry. As if chosen with
    // "Add DLC folder…" (one entry per folder, kept in order, no repeats).
    void setDlcFolders(const QStringList& folders);
    QStringList dlcFolders() const { return m_dlcFolders; }
    QWidget* dlcField() const { return m_dlcField; }
    // A fresh answer from the output drive, waited for at most this long
    // before a job starts (A16; tests shorten it).
    void setSpaceWaitForTests(int ms) { m_spaceWaitMs = ms; }
    // Called on the probe's worker before the drive is asked (tests block in it
    // to play a drive that does not answer); an empty function removes it.
    static void setSpaceProbeHookForTests(std::function<void(const QString&)> hook);

protected:
    Result<QString> submit(bool buildNow) override;
    QString validateForm() override;

private:
    struct FormatOptions {
        QString tile; // exfat / ffpkg / ffpfsc / fpkg / zstd / zstdimage
        ui::JobOptionsPanel* panel = nullptr;
        QWidget* essentials = nullptr; // in the Format card
        QWidget* advanced = nullptr;   // in the Advanced section
        QStringList essentialKeys, advancedKeys;
        QHash<QString, QWidget*> headings; // bucket title → heading label (advanced)
        QHash<QString, QString> bucketOf;  // key → bucket title
    };
    void buildSourceCard();
    void buildFormatCard();
    void buildPackageCard();
    void buildSaveCard();
    void buildAdvanced();
    void buildSummaryCard();
    void buildFormatOptions(FormatOptions& fo, const QStringList& sections, const QStringList& keyFilter,
                            const QStringList& exclude, const QStringList& essentials);
    void onFormatChanged();
    void applyRowVisibility();
    void updateAdvancedSummary();
    void updateClusterNote();
    void updateSpeedNotes();
    void updatePfsRows();
    void browseSource();
    void onSummary(const ui::GameSummary& s);
    void refreshSourceState(); // strip, badge and messages for m_summary and the format
    QString archiveNote() const; // an archived dump: streamed, streamed with packs written first, or unpacked first
    void showGameRoots(const ui::GameSummary& s);
    void updateOutput();
    void renderFileName();
    void checkSpace();
    void checkSpaceNow(); // the same check, answered before it returns
    void keepZstdPackOn();
    void updateToolsStatus();
    void applyLiveCpuLimit();
    void pickFromDlcEmu();
    void addDlcFolder();
    void renderDlcFolders();
    void measureDlcFolders(); // their size, on a worker, for the free-space check
    bool includesDlc() const;  // FPKG App build with DLC folders
    void onPackageTypeChanged();
    void updateDlcEmuNote();
    void updateStartHint();
    enum class PackageType { App, Addon, Update, Backport };
    QString packageType() const;   // the tile's value: app / addon / update / backport
    PackageType packageTypeKind() const;
    // This job also builds the base package from the game folder: an App
    // package with backports, or the Backport type with a game folder and no
    // base package chosen (GitHub #102).
    bool buildsBasePackage() const;
    bool hasBackports() const;     // a 4.xx or 5.xx+ backport is chosen
    void inspectBase();            // reads the base .pkg (title, version) for Backport
    void browseBackport(ui::PathField* field, const QString& label);
    qint64 neededBytes() const;
    QString tile() const;
    bool isFpkg() const { return tile() == kFormatFpkg; }
    bool isZstdFolder() const { return tile() == kFormatZstdFolder; }
    bool isZstdImage() const;           // the ZSTD image tile (an exFAT image with zstd packs, .zstd)
    QString sourceKind() const; // folder / zip / exfat / ffpfsc / ffpkg / gp5
    QString outputFolder() const; // where the output goes (resolved defaults)
    QString expectedPackagePath() const;
    FormatOptions* current();
    const FormatOptions* current() const;

    ui::GameInfoReader* m_reader = nullptr;
    ui::GameSummary m_summary;
    QString m_sourcePath;
    QString m_sourceKind;              // sourceKindOf(m_sourcePath), decided when the source is set (never a stat per repaint)
    QSet<QString> m_liveLimitApplied;  // package builds whose live CPU limit was applied on start
    ui::Badge* m_sourceBadge = nullptr;
    QWidget* m_strip = nullptr;
    ui::ElideLabel* m_stripTitle = nullptr;
    ui::ElideLabel* m_stripMeta = nullptr;
    ui::ElideLabel* m_stripPath = nullptr;
    ui::IconTile* m_stripTile = nullptr;
    ui::DropZone* m_drop = nullptr;
    ui::MessageRow* m_sourceMsg = nullptr;
    GameRootsBox* m_rootsBox = nullptr; // the games below the chosen folder
    QStringList m_rootChoices;
    QString m_pendingRootNote;

    QWidget* m_formatTiles = nullptr; // FormatTiles (BuildImagePage.cpp)
    ui::Link* m_formatHelp = nullptr;
    QPointer<QWidget> m_helperSheet;
    QWidget* m_essentialsHost = nullptr;
    ui::Segmented* m_pfsKind = nullptr;
    QWidget* m_pfsKindRow = nullptr;
    QWidget* m_toolsRow = nullptr;
    QWidget* m_zstdImageNote = nullptr; // ZSTD image essentials: who mounts it, experimental
    // exFAT essentials: "Standard" or "Compressed" (the game's files in zstd
    // packs, still one .exfat). It is the tile's ampr.zstdPack switch, shown
    // as the choice it is; the switch row itself is hidden on this tile.
    ui::Segmented* m_exfatKind = nullptr;
    QWidget* m_exfatKindRow = nullptr;
    void syncExfatKind();
    bool m_demoCompressed = false; // the "format-exfat-compressed" screenshot state set the switch
    ui::Badge* m_toolsBadge = nullptr;
    QLabel* m_toolsDetail = nullptr;
    ui::Link* m_toolsLink = nullptr;
    std::vector<FormatOptions> m_formats;

    ui::Card* m_packageCard = nullptr;
    QLineEdit* m_contentId = nullptr;
    QLineEdit* m_title = nullptr;
    QLineEdit* m_version = nullptr;
    ui::Segmented* m_packageType = nullptr;
    QWidget* m_baseField = nullptr;
    ui::PathField* m_basePackage = nullptr;
    QWidget* m_addonField = nullptr;
    QWidget* m_titleRow = nullptr;
    QWidget* m_titleAllRow = nullptr;    // "Title for all languages" (#94)
    ui::Switch* m_titleAll = nullptr;
    QWidget* m_dlcEmuRow = nullptr;      // App builds of a game with dlc_emu.ini: its DLC data goes along
    QWidget* m_dlcField = nullptr;       // "DLC to include" (App builds, #95)
    QWidget* m_dlcRows = nullptr;
    QVBoxLayout* m_dlcRowsLayout = nullptr;
    QStringList m_dlcFolders;
    qint64 m_dlcBytes = 0;               // their size (measured on a worker)
    quint64 m_dlcGen = 0;
    QWidget* m_backportField = nullptr;  // the two backport pickers + note
    ui::PathField* m_backport4 = nullptr;
    ui::PathField* m_backport5 = nullptr;
    QLabel* m_backportNote = nullptr;
    ui::MessageRow* m_baseInfo = nullptr;
    QString m_baseTitleId;               // from the inspected base package
    QString m_autoVersion;               // the version this page filled in
    QString m_detailsFor;                // the source the Package fields were last filled from
    QString m_addonIdFor, m_addonId;     // "From dlc_emu.ini…": the payload folder and the entry's content ID
    quint64 m_baseGen = 0;
    QString m_inspectedBase;             // the base path last inspected
    std::shared_ptr<CancellationSource> m_baseCancel;
    QLineEdit* m_entitlementKey = nullptr;
    QComboBox* m_volumeType = nullptr;

    ui::PathField* m_output = nullptr;
    ui::Badge* m_saveStep = nullptr; // "Step 3", "Step 4" with the Package card
    ui::MessageRow* m_spaceRow = nullptr;
    ui::InfoBar* m_spaceBar = nullptr;
    QLabel* m_fileLabel = nullptr;
    QLineEdit* m_fileName = nullptr;
    QLabel* m_fileExt = nullptr;
    ui::IconButton* m_nameMenuButton = nullptr;
    ui::Link* m_resetName = nullptr;
    bool m_nameEdited = false;
    QString m_userStem; // what the user typed as the name (the FPKG tile borrows the field)

    ui::Disclosure* m_advanced = nullptr;
    QWidget* m_advancedHost = nullptr;
    ui::Switch* m_openWhenDone = nullptr; // "Open the output folder when done"
    ui::Link* m_settingsLink = nullptr;

    ui::Card* m_summaryCard = nullptr;
    QLabel* m_estSize = nullptr;
    QLabel* m_needSize = nullptr;
    QLabel* m_freeSpace = nullptr;
    QComboBox* m_liveCores = nullptr;
    QLabel* m_liveNote = nullptr;

    // The free-space check of the output folder; validateForm() refuses to
    // start on Insufficient and Unavailable, but only on a fresh answer: it
    // asks the drive again unless the last answer is positive and recent.
    enum class SpaceCheck { Unknown, Checking, Ok, Warn, Insufficient, Unavailable, NoAnswer };
    SpaceCheck m_spaceState = SpaceCheck::Unknown;
    QElapsedTimer m_spaceChecked; // since the last answer
    QTimer* m_spaceTimer = nullptr; // the check waits for a pause in typing the folder
    void applySpaceCheck(const Result<DiskSpace>& ds, const Result<QStringList>& vol, const QString& folder, qint64 needed, bool pkg, bool exists);
    quint64 m_spaceGen = 0;
    // m_spaceGen for the probe threads: a probe superseded before it started
    // never asks the drive (A16).
    std::shared_ptr<std::atomic<quint64>> m_spaceLatest = std::make_shared<std::atomic<quint64>>(0);
    quint64 nextSpaceGen(); // a new check: answers of the ones before are dropped
    void startSpaceProbe(const QString& folder, quint64 gen);
    QPointer<QEventLoop> m_spaceWait; // checkSpaceNow() is waiting in it
    int m_spaceWaitMs = 2000;
    bool m_spaceOk = true;
    QString m_spaceProblem;
    bool m_demo = false;
};

} // namespace fw::pages
