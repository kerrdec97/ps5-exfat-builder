#pragma once

// One Shot: pick a game folder, the console's firmware and an output format;
// one queue job (oneshot.run, engines/integration/OneShot.h) backports the
// game with the bundled engine (the game folder is never changed) and builds
// the chosen format from it, verified. FPKG makes a clean base package and a
// small backport package.
//
//   Game        drop zone / Browse… → the game card (title, ID, version, SDK)
//   Firmware    "Your console's firmware" 4.xx … 13.xx (the Target SDK)
//   Format      the Build page's tiles (exFAT, FFPKG, PFS, FPKG, Packed
//               folder, ZSTD image)
//   Save to     the output folder; the name follows Settings › Build ›
//               Output name, with "(backport N.xx)" after it
//   Options     the Backport tab's PS5 Pro GPU fix, PS5 Pro console and
//               Offline mode; FPKG: both backport packages; keep the backport ZIP;
//               "Remove languages (beta)", off by default, with the beta note
//               and the game's languages
// A note under Save to says where the work happens (hard links, or a copy in
// the temporary folder when no link works) and roughly how much room it needs.

#include "app/pages/Page.h"
#include "app/services/GameInfo.h"
#include "app/ui/Components.h"

#include <QCheckBox>
#include <QComboBox>
#include <QHash>
#include <QJsonObject>
#include <QPointer>

namespace fw::pages {

class GameRootsBox;
class SpaceNote;

class OneShotPage : public JobFormPage {
    Q_OBJECT
public:
    OneShotPage(AppContext& ctx, JobQueueModel& queueModel, QWidget* parent = nullptr);

    bool acceptsDrop(const QList<QUrl>& urls) const override;
    void dropUrls(const QList<QUrl>& urls) override;
    void setDragHighlight(bool on) override;
    void navigateWith(const QVariantMap& args) override; // {"folder": game folder}
    void refresh() override;
    QStringList demoStates() const override;
    void applyDemoState(const QString& name) override;
    void clearDemoState() override;

    // The form as code sees it (tests).
    void setGameFolder(const QString& folder);
    bool hasGame() const { return m_summary.exists && m_summary.isGame; }
    const ui::GameSummary& game() const { return m_summary; }
    void setTargetSdk(int sdk);
    int targetSdk() const;
    void setFormat(const QString& format); // exfat, ffpkg, ffpfsc, ffpfs, fpkg, zstdfolder, zstdimage
    QString format() const;
    // "Which format do I need?" on the Format card, as on Build image.
    ui::Link* formatHelpLink() const { return m_formatHelp; }
    QWidget* formatHelperSheet() const { return m_helperSheet; }
    void openFormatHelper();
    void setOutputFolder(const QString& dir);
    QString outputFolder() const;
    // What the job is sent (oneshot.run's parameters).
    QJsonObject jobParameters() const;
    QString explanation() const;
    QString spaceNote() const;
    SpaceNote* freeSpaceNote() const { return m_free; } // "412 GB free on D:. About 52 GB is needed."
    GameRootsBox* gameRoots() const { return m_roots; } // the games below a folder that holds several
    bool languagesOn() const;
    QString betaNote() const;
    // The language codes the scan found (ticked or not), once it has answered.
    QStringList languageCodes() const;
    void setLanguageKept(const QString& code, bool keep);

protected:
    Result<QString> submit(bool buildNow) override;
    QString validateForm() override;

private:
    void buildExplainBar();
    void buildGameCard();
    void buildFirmwareCard();
    void buildFormatCard();
    void buildSaveCard();
    void buildOptionsCard();
    void browseGame();
    void onSummary(const ui::GameSummary& s);
    void showGame();
    void updateAll();
    void updateExplain();
    void updateFirmwareNote();
    void updateToolsRow();
    void updateNameLine();
    void updateSpaceNote();
    void scanLanguages();
    void fillLanguages(const QList<QPair<QString, qint64>>& byCode);
    QString nameStem() const;
    QString tempParent() const;
    std::optional<int> gameSdkMajor() const;

    ui::GameInfoReader* m_reader = nullptr;
    ui::GameSummary m_summary;
    ui::InfoBar* m_explain = nullptr;
    ui::DropZone* m_drop = nullptr;
    ui::Card* m_strip = nullptr;
    ui::Badge* m_gameBadge = nullptr;
    ui::ElideLabel* m_stripTitle = nullptr;
    ui::ElideLabel* m_stripMeta = nullptr;
    ui::ElideLabel* m_stripPath = nullptr;
    ui::MessageRow* m_gameMsg = nullptr;
    GameRootsBox* m_roots = nullptr;
    QComboBox* m_firmware = nullptr;
    QLabel* m_firmwareCaption = nullptr;
    ui::MessageRow* m_firmwareMsg = nullptr;
    OptionTiles* m_tiles = nullptr;
    ui::Link* m_formatHelp = nullptr;
    QPointer<QWidget> m_helperSheet;
    ui::Segmented* m_pfsKind = nullptr;
    QWidget* m_pfsRow = nullptr;
    ui::MessageRow* m_toolsMsg = nullptr;
    ui::Link* m_toolsLink = nullptr;
    ui::PathField* m_output = nullptr;
    QLabel* m_nameLine = nullptr;
    SpaceNote* m_free = nullptr;
    ui::MessageRow* m_spaceMsg = nullptr;
    ui::Switch* m_proFix = nullptr;
    ui::Switch* m_proConsole = nullptr;
    ui::Switch* m_offline = nullptr;
    QWidget* m_offlineRow = nullptr;
    ui::Switch* m_bothGroups = nullptr;
    QWidget* m_bothRow = nullptr;
    ui::Switch* m_keepZip = nullptr;
    ui::Switch* m_languages = nullptr;
    ui::MessageRow* m_betaNote = nullptr;
    QWidget* m_langBox = nullptr;
    QLabel* m_langStatus = nullptr;
    QWidget* m_langGrid = nullptr;
    QHash<QString, QCheckBox*> m_langChecks;
    quint64 m_langGen = 0;
    quint64 m_spaceGen = 0;
    QString m_spaceText;
    bool m_outputEdited = false;
    bool m_demo = false;
};

} // namespace fw::pages
