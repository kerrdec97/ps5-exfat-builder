#include "app/pages/OneShotPage.h"

#include "app/pages/FormatHelperSheet.h"
#include "app/pages/GameRoots.h"
#include "app/pages/SpaceNote.h"

#include "app/AppContext.h"
#include "app/backport/BackportHost.h"
#include "app/services/JobSubmit.h"
#include "app/ui/Icons.h"
#include "app/ui/Theme.h"
#include "core/FileUtil.h"
#include "core/Paths.h"
#include "core/Tr.h"
#include "engines/backport/GameMetadata.h"
#include "engines/fpkg/BackportUpdate.h"
#include "engines/general/Module.h"
#include "engines/gameinfo/Module.h"
#include "engines/gameinfo/Naming.h"
#include "engines/integration/BackportStage.h"
#include "engines/integration/OneShot.h"
#include "engines/tools/LanguageStripper.h"

#include <QApplication>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QJsonArray>
#include <QPointer>
#include <QtConcurrent/QtConcurrentRun>

#include <map>

namespace fw::pages {

using namespace ui;
using namespace theme;

namespace {

const QString kFormatFpkg = QStringLiteral("fpkg");
const QString kFormatPfsTile = QStringLiteral("pfs");
const QString kFormatZstdFolder = QStringLiteral("zstdfolder");

// The tile's name for the format (as the Build page names it).
QString formatTitle(const QString& f)
{
    if (f == u"ffpkg")
        return QStringLiteral("FFPKG");
    if (f == u"ffpfsc")
        return FW_TR("PFS (compressed)");
    if (f == u"ffpfs")
        return FW_TR("PFS (uncompressed)");
    if (f == u"fpkg")
        return QStringLiteral("FPKG");
    if (f == u"zstdfolder")
        return FW_TR("Packed folder");
    if (f == u"zstdimage")
        return FW_TR("ZSTD image");
    return QStringLiteral("exFAT");
}

// For %TYPE% in the output name (BuildImagePage's typeLabel()).
QString typeLabel(const QString& f)
{
    if (f == u"ffpkg")
        return QStringLiteral("ffpkg");
    if (f == u"ffpfsc" || f == u"ffpfs")
        return QStringLiteral("PFS");
    if (f == u"fpkg")
        return QStringLiteral("FPKG");
    if (f == u"zstdfolder")
        return QStringLiteral("zstd");
    if (f == u"zstdimage")
        return QStringLiteral("ZSTD");
    return QStringLiteral("exFAT");
}

QWidget* switchRow(const QString& text, const QString& desc, Switch*& sw, QWidget* parent)
{
    auto* row = new QWidget(parent);
    auto* h = hbox(row, space::md);
    auto* col = new QVBoxLayout;
    col->setSpacing(1);
    col->addWidget(label(text, TextStyle::Body, color::fg_1, row));
    auto* d = label(desc, TextStyle::Caption, color::fg_3, row);
    d->setWordWrap(true);
    keepWrappedHeight(d);
    col->addWidget(d);
    h->addLayout(col, 1);
    sw = new Switch(row);
    sw->setAccessibleName(text);
    h->addWidget(sw, 0, Qt::AlignVCenter);
    return row;
}

bool isScreenshotMode() { return qApp->property("fwScreenshotMode").toBool(); }

} // namespace

OneShotPage::OneShotPage(AppContext& ctx, JobQueueModel& queueModel, QWidget* parent)
    : JobFormPage(ctx, queueModel, QStringLiteral("oneshot"), FW_TR("One Shot"),
                  FW_TR("Backport a game for your console's firmware and build it in one go. The game folder is never changed."),
                  FW_TR("Backport and build"), FW_TR("One Shot"), parent)
{
    setNewJobText(FW_TR("New One Shot"));
    setRequiredKinds({integration::kOneShotJob, integration::kBackportExportJob});
    m_reader = new GameInfoReader(this);
    m_reader->setFindGameRoots(true);
    connect(m_reader, &GameInfoReader::ready, this, &OneShotPage::onSummary);

    buildExplainBar();
    buildGameCard();
    buildFirmwareCard();
    buildFormatCard();
    buildSaveCard();
    buildOptionsCard();

    connect(&ctx, &AppContext::dependenciesChecked, this, &OneShotPage::updateToolsRow);
    connect(&ctx.settings(), &SettingsStore::changed, this, [this](const QString& key, const QVariant&) {
        if (key == gameinfo::keys::kNamePreset || key == gameinfo::keys::kNameTemplate || key == gameinfo::keys::kFirmwareOverride)
            updateNameLine();
        if (key == general::keys::kDefaultOutputDir && !m_outputEdited && !m_demo)
            showGame();
        if (key == general::keys::kTempFolder)
            updateSpaceNote();
    });
    updateAll();
}

// ---- construction ---------------------------------------------------------------------

void OneShotPage::buildExplainBar()
{
    m_explain = new InfoBar(Tone::Info, this);
    m_explain->setObjectName(QStringLiteral("oneshot-explain"));
    m_explain->setTitle(FW_TR("What happens"));
    form()->addWidget(m_explain);
}

void OneShotPage::buildGameCard()
{
    auto* card = new Card(this);
    setSourceCard(card);
    m_gameBadge = new Badge(FW_TR("Step 1"), Tone::Neutral, card);
    m_gameBadge->setIconName(QString());
    card->setTitle(FW_TR("Game"), m_gameBadge);
    m_drop = new DropZone(QStringLiteral("folder_open"), FW_TR("Drop a game folder here"),
                          FW_TR("or click to browse — the unpacked folder that holds eboot.bin and sce_sys"), card);
    m_drop->setAccessibleName(FW_TR("Choose the game folder"));
    connect(m_drop, &DropZone::clicked, this, &OneShotPage::browseGame);
    card->body()->addWidget(m_drop);

    m_strip = new Card(card, Card::Variant::Inset);
    m_strip->body()->setContentsMargins(2, 4, 2, 4);
    auto* sh = new QHBoxLayout;
    sh->setSpacing(space::md);
    sh->addWidget(new IconTile(QStringLiteral("game"), 48, m_strip));
    auto* col = new QVBoxLayout;
    col->setSpacing(3);
    // Title, IDs and path come from the dump: shown literally.
    m_stripTitle = new ElideLabel({}, Qt::ElideRight, m_strip);
    m_stripTitle->setFont(font::subtitle());
    setTextColor(m_stripTitle, color::fg_0);
    m_stripMeta = new ElideLabel({}, Qt::ElideMiddle, m_strip);
    m_stripMeta->setFont(font::caption());
    setTextColor(m_stripMeta, color::fg_3);
    m_stripPath = new ElideLabel({}, Qt::ElideMiddle, m_strip);
    m_stripPath->setFont(font::monoSmall());
    keepLeftToRight(m_stripPath);
    setTextColor(m_stripPath, color::fg_4);
    col->addWidget(m_stripTitle);
    col->addWidget(m_stripMeta);
    col->addWidget(m_stripPath);
    sh->addLayout(col, 1);
    auto* change = button(FW_TR("Change\u2026"), ButtonVariant::Secondary, QStringLiteral("folder"), m_strip);
    connect(change, &QPushButton::clicked, this, &OneShotPage::browseGame);
    sh->addWidget(change);
    m_strip->body()->addLayout(sh);
    m_strip->hide();
    card->body()->addWidget(m_strip);
    m_gameMsg = new MessageRow(card);
    card->body()->addWidget(m_gameMsg);
    m_roots = new GameRootsBox(card);
    m_roots->onChosen = [this](const QString& root) { setGameFolder(root); };
    card->body()->addWidget(m_roots);
    form()->addWidget(card);
}

void OneShotPage::buildFirmwareCard()
{
    auto* card = new Card(this);
    auto* step = new Badge(FW_TR("Step 2"), Tone::Neutral, card);
    step->setIconName(QString());
    card->setTitle(FW_TR("Your console's firmware"), step);
    m_firmware = dropdown(card);
    for (int n = 4; n <= 13; ++n)
        m_firmware->addItem(QStringLiteral("%1.xx").arg(n), n);
    m_firmware->setAccessibleName(FW_TR("Your console's firmware"));
    m_firmware->setMinimumWidth(160);
    connect(m_firmware, &QComboBox::currentIndexChanged, this, [this](int) { updateAll(); });
    auto* row = new QWidget(card);
    auto* h = hbox(row, space::md);
    h->addWidget(m_firmware);
    h->addStretch(1);
    card->body()->addWidget(row);
    m_firmwareCaption = caption({}, card);
    m_firmwareCaption->setWordWrap(true);
    keepWrappedHeight(m_firmwareCaption);
    card->body()->addWidget(m_firmwareCaption);
    m_firmwareMsg = new MessageRow(card);
    card->body()->addWidget(m_firmwareMsg);
    form()->addWidget(card);
}

void OneShotPage::buildFormatCard()
{
    auto* card = new Card(this);
    auto* step = new Badge(FW_TR("Step 3"), Tone::Neutral, card);
    step->setIconName(QString());
    auto* titleRow = card->setTitle(FW_TR("Format"), step);
    m_formatHelp = new Link(FW_TR("Which format do I need?"), card);
    m_formatHelp->setObjectName(QStringLiteral("format-help"));
    titleRow->insertWidget(titleRow->count() - 1, m_formatHelp);
    connect(m_formatHelp, &Link::activated, this, &OneShotPage::openFormatHelper);
    m_tiles = new OptionTiles(card);
    // The Build page's tiles and texts.
    m_tiles->addTile(QStringLiteral("exFAT"), FW_TR("ShadowMount+, Kraken Mount and PCs. Fastest to build."),
                     QStringLiteral("drive"), jobs::kFormatExfat, FW_TR("Popular"));
    m_tiles->addTile(QStringLiteral("FFPKG"), FW_TR("ShadowMount+ and Kraken Mount. UFS2 image (.ffpkg)."),
                     QStringLiteral("package"), jobs::kFormatFfpkg);
    m_tiles->addTile(QStringLiteral("PFS"), FW_TR("ShadowMount+ and Kraken Mount. Compressed (.ffpfsc) or plain."), QStringLiteral("compress"), kFormatPfsTile);
    m_tiles->addTile(QStringLiteral("FPKG"), FW_TR("Installs like an app. Needs your own Sony Publishing Tools."),
                     QStringLiteral("package_check"), kFormatFpkg);
    m_tiles->addTile(FW_TR("Packed folder"), FW_TR("A smaller game folder (zstd packs) for USB or FTP."),
                     QStringLiteral("archive"), kFormatZstdFolder, QStringLiteral("zstd"));
    m_tiles->addTile(FW_TR("ZSTD image"), FW_TR("One .zstd file, for Kraken Mount MOD only."),
                     QStringLiteral("compress"), jobs::kFormatZstdImage, FW_TR("Experimental"));
    m_tiles->setAccessibleName(FW_TR("Output format"));
    m_tiles->setCurrentValue(jobs::kFormatExfat);
    m_tiles->onChanged = [this](int) { updateAll(); };
    card->body()->addWidget(m_tiles);

    m_pfsRow = new QWidget(card);
    auto* ph = hbox(m_pfsRow, space::md);
    m_pfsKind = new Segmented(m_pfsRow);
    m_pfsKind->addSegment(FW_TR("Compressed"), {}, jobs::kFormatFfpfsc);
    m_pfsKind->addSegment(FW_TR("Uncompressed"), {}, jobs::kFormatFfpfs);
    m_pfsKind->setAccessibleName(FW_TR("PFS image type"));
    connect(m_pfsKind, &Segmented::currentChanged, this, [this](int) { updateAll(); });
    ph->addWidget(m_pfsKind);
    ph->addStretch(1);
    card->body()->addWidget(m_pfsRow);

    // FPKG: the user's own Sony Publishing Tools.
    auto* tools = new QWidget(card);
    auto* th = hbox(tools, space::md);
    m_toolsMsg = new MessageRow(tools);
    th->addWidget(m_toolsMsg, 1);
    m_toolsLink = new Link(FW_TR("Set up\u2026"), tools);
    connect(m_toolsLink, &Link::activated, this, [this] {
        emit navigateRequested({QStringLiteral("settings"), {{QStringLiteral("section"), QStringLiteral("Tools")}}});
    });
    th->addWidget(m_toolsLink);
    card->body()->addWidget(tools);
    form()->addWidget(card);
}

void OneShotPage::buildSaveCard()
{
    auto* card = new Card(this);
    auto* step = new Badge(FW_TR("Step 4"), Tone::Neutral, card);
    step->setIconName(QString());
    card->setTitle(FW_TR("Save to"), step);
    m_output = new PathField(PathField::Mode::Directory, card);
    m_output->setDialogTitle(FW_TR("Choose the output folder"));
    m_output->edit()->setAccessibleName(FW_TR("Output folder"));
    connect(m_output, &PathField::pathChanged, this, [this](const QString&) {
        m_outputEdited = true;
        updateNameLine();
        updateSpaceNote();
    });
    card->body()->addWidget(field(FW_TR("Folder"), m_output, {}, card));
    m_nameLine = caption({}, card);
    m_nameLine->setWordWrap(true);
    keepWrappedHeight(m_nameLine);
    card->body()->addWidget(m_nameLine);
    m_free = new SpaceNote(card);
    card->body()->addWidget(m_free);
    m_spaceMsg = new MessageRow(card);
    m_spaceMsg->setObjectName(QStringLiteral("oneshot-space"));
    card->body()->addWidget(m_spaceMsg);
    form()->addWidget(card);
}

void OneShotPage::buildOptionsCard()
{
    auto* card = new Card(this);
    card->setTitle(FW_TR("Options"));
    auto* body = card->body();
    // The Backport tab's options, with its names.
    body->addWidget(switchRow(FW_TR("PS5 Pro GPU fix (Pro firmware below 12)"),
                              FW_TR("Only for a black screen or GPU hang on a PS5 Pro, when a higher firmware did not help. Proved on one game."),
                              m_proFix, card));
    body->addWidget(switchRow(FW_TR("PS5 Pro console (Pro FW 9.00+)"),
                              FW_TR("Turns on the game's own Pro mode on every Pro firmware from 9.00. Leave off for a base PS5."),
                              m_proConsole, card));
    m_offlineRow = switchRow(FW_TR("Offline mode (skip PSN sign-in)"),
                             FW_TR("For games that stop at a PSN sign-in or online screen. Online play is off."), m_offline, card);
    // 0.3.4, the one regular release without the option, does not show it.
    m_offlineRow->setVisible(QLatin1String(bp::kEngineVersion) != QLatin1String("0.3.4"));
    body->addWidget(m_offlineRow);
    m_bothRow = switchRow(FW_TR("Both backport packages (4.xx and 5.xx+)"),
                          FW_TR("Also the other firmware group's package, from a second engine run. Install only the one that "
                                "fits your console."),
                          m_bothGroups, card);
    body->addWidget(m_bothRow);
    body->addWidget(switchRow(FW_TR("Keep the backport ZIP"),
                              FW_TR("Next to the output, so a later firmware change can reuse it."), m_keepZip, card));
    m_keepZip->setChecked(true);
    body->addWidget(hairline(card));
    // Language removal: the owner's call (2 Dec 2026), only as an opt-in
    // beta, off at every start.
    body->addWidget(switchRow(FW_TR("Remove languages (beta)"),
                              FW_TR("Leave out the languages you do not keep. The game folder keeps them."), m_languages, card));
    m_betaNote = new MessageRow(card);
    m_betaNote->setObjectName(QStringLiteral("oneshot-beta"));
    body->addWidget(m_betaNote);
    m_langBox = new QWidget(card);
    m_langBox->setObjectName(QStringLiteral("oneshot-languages"));
    auto* lb = vbox(m_langBox, space::sm);
    lb->addWidget(label(FW_TR("Languages to keep"), TextStyle::BodyStrong, color::fg_0, m_langBox));
    m_langStatus = caption({}, m_langBox);
    m_langStatus->setWordWrap(true);
    lb->addWidget(m_langStatus);
    m_langGrid = new QWidget(m_langBox);
    m_langGrid->setAccessibleName(FW_TR("Languages to keep"));
    auto* grid = new QGridLayout(m_langGrid);
    grid->setContentsMargins(0, 0, 0, 0);
    grid->setHorizontalSpacing(space::md);
    grid->setVerticalSpacing(space::xs);
    lb->addWidget(m_langGrid);
    body->addWidget(m_langBox);
    m_langBox->hide();
    connect(m_languages, &QAbstractButton::toggled, this, [this](bool on) {
        m_betaNote->set(on ? FW_TR("Beta: removing languages is still being tested and has not been tried on every game and format. "
                                   "Check that the game starts before you delete anything, and please report problems on GitHub.")
                           : QString(),
                        Tone::Warn);
        m_langBox->setVisible(on);
        if (on && m_langChecks.isEmpty())
            scanLanguages();
        updateSpaceNote();
    });
    for (Switch* s : {m_proFix, m_proConsole, m_offline, m_bothGroups, m_keepZip})
        connect(s, &QAbstractButton::toggled, this, [this](bool) { updateExplain(); });
    form()->addWidget(card);
}

// ---- the game ----------------------------------------------------------------------------

void OneShotPage::browseGame()
{
    const QString start = m_ctx.settings().value(general::keys::kLastSourceDir).toString();
    const QString picked = QFileDialog::getExistingDirectory(window(), FW_TR("Choose the game folder"), start);
    if (!picked.isEmpty())
        setGameFolder(picked);
}

bool OneShotPage::acceptsDrop(const QList<QUrl>& urls) const
{
    return urls.size() == 1 && urls.first().isLocalFile() && QFileInfo(urls.first().toLocalFile()).isDir();
}

void OneShotPage::dropUrls(const QList<QUrl>& urls)
{
    if (acceptsDrop(urls))
        setGameFolder(urls.first().toLocalFile());
}

void OneShotPage::setDragHighlight(bool on)
{
    JobFormPage::setDragHighlight(on);
    m_drop->setHighlighted(on);
}

void OneShotPage::navigateWith(const QVariantMap& args)
{
    if (const QString f = args.value(QStringLiteral("folder")).toString(); !f.isEmpty())
        setGameFolder(f);
}

void OneShotPage::refresh()
{
    if (!m_summary.folder.isEmpty())
        setGameFolder(m_summary.folder);
}

void OneShotPage::setGameFolder(const QString& folder)
{
    m_summary = GameSummary{};
    m_summary.folder = QDir::cleanPath(folder);
    m_langChecks.clear();
    fillLanguages({});
    m_gameBadge->set(FW_TR("Reading\u2026"), Tone::Info);
    m_gameBadge->setIconName(QStringLiteral("loader"));
    m_reader->summarize(m_summary.folder, true);
    showGame();
}

void OneShotPage::onSummary(const GameSummary& s)
{
    if (s.cancelled)
        return;
    // A wrapper folder with one game below it: that game.
    if (s.exists && !s.isGame && s.gameRoots.size() == 1) {
        m_summary.folder = s.gameRoots.first();
        m_reader->summarize(m_summary.folder, true);
        return;
    }
    m_summary = s;
    if (m_summary.exists && m_summary.isGame && !isScreenshotMode())
        (void)m_ctx.settings().setValue(general::keys::kLastSourceDir, QFileInfo(m_summary.folder).absolutePath());
    if (m_languages->isChecked())
        scanLanguages();
    showGame();
}

void OneShotPage::showGame()
{
    const bool chosen = !m_summary.folder.isEmpty();
    m_drop->setVisible(!chosen);
    m_strip->setVisible(chosen);
    if (chosen) {
        const QString title = m_summary.title.isEmpty() ? QFileInfo(m_summary.folder).fileName() : m_summary.title;
        m_stripTitle->setFullText(title);
        m_stripMeta->setFullText(m_summary.exists ? m_summary.metaLine() : QString());
        m_stripPath->setFullText(QDir::toNativeSeparators(m_summary.folder));
    }
    QString problem, several;
    if (chosen && !m_reader->isBusy()) {
        if (!m_summary.exists)
            problem = FW_TR("This folder does not exist.");
        else if (!m_summary.isGame && m_summary.gameRoots.size() > 1)
            several = FW_TR("This folder holds %1 games. Choose one:").arg(m_summary.gameRoots.size());
        else if (!m_summary.isGame || !QFileInfo(QDir(m_summary.folder).filePath(QStringLiteral("sce_sys/param.json"))).isFile())
            problem = FW_TR("No PS5 game here: choose the folder that holds eboot.bin and sce_sys/param.json.");
    }
    m_gameMsg->set(several.isEmpty() ? problem : several, several.isEmpty() ? Tone::Err : Tone::Info);
    if (several.isEmpty())
        m_roots->hide();
    else
        m_roots->setGames(m_summary);
    if (chosen && !m_reader->isBusy()) {
        const Tone tone = !several.isEmpty() ? Tone::Warn : problem.isEmpty() ? Tone::Ok : Tone::Err;
        m_gameBadge->set(!several.isEmpty() ? FW_TR("Choose a game") : problem.isEmpty() ? FW_TR("Ready") : FW_TR("Not a game"), tone);
        m_gameBadge->setIconName(defaultBadgeIcon(tone));
    } else if (!chosen) {
        m_gameBadge->set(FW_TR("Step 1"), Tone::Neutral);
        m_gameBadge->setIconName(QString());
    }
    // The output folder follows the game until the user chose one.
    if (!m_outputEdited) {
        QString out = m_ctx.settings().value(general::keys::kDefaultOutputDir).toString().trimmed();
        if (out.isEmpty() && hasGame())
            out = QFileInfo(m_summary.folder).absolutePath();
        m_output->blockSignals(true);
        m_output->setPath(QDir::toNativeSeparators(out));
        m_output->blockSignals(false);
    }
    updateAll();
}

std::optional<int> OneShotPage::gameSdkMajor() const
{
    const QString sdk = m_summary.sdk.trimmed();
    if (sdk.isEmpty())
        return std::nullopt;
    if (const auto v = backport::parsePs5VersionField(QVariant(sdk)); v && v->first > 0)
        return v->first; // "0x07000000", "07.000.000"
    bool ok = false;
    const int major = sdk.section(u'.', 0, 0).toInt(&ok); // "7.00"
    return ok && major > 0 ? std::optional<int>(major) : std::nullopt;
}

// ---- the form's state ------------------------------------------------------------------

void OneShotPage::setTargetSdk(int sdk)
{
    const int i = m_firmware->findData(sdk);
    if (i >= 0)
        m_firmware->setCurrentIndex(i);
}

int OneShotPage::targetSdk() const { return m_firmware->currentData().toInt(); }

void OneShotPage::openFormatHelper()
{
    if (m_helperSheet)
        return;
    using formathelp::Format;
    const QString t = format();
    const Format now = t == jobs::kFormatFfpkg     ? Format::Ffpkg
                       : t == jobs::kFormatFfpfsc  ? Format::PfsCompressed
                       : t == kFormatFpkg          ? Format::Fpkg
                       : t == kFormatZstdFolder    ? Format::PackedFolder
                       : t == jobs::kFormatZstdImage ? Format::ZstdImage
                                                     : Format::Exfat;
    m_helperSheet = FormatHelperSheet::start(this, now, [this](const formathelp::Advice& a) {
        switch (a.format) {
        case Format::Exfat: setFormat(jobs::kFormatExfat); break;
        case Format::Ffpkg: setFormat(jobs::kFormatFfpkg); break;
        case Format::PfsCompressed: setFormat(jobs::kFormatFfpfsc); break;
        case Format::Fpkg: setFormat(kFormatFpkg); break;
        case Format::PackedFolder: setFormat(kFormatZstdFolder); break;
        case Format::ZstdImage: setFormat(jobs::kFormatZstdImage); break;
        }
    });
}

void OneShotPage::setFormat(const QString& f)
{
    if (f == jobs::kFormatFfpfsc || f == jobs::kFormatFfpfs) {
        m_tiles->setCurrentValue(kFormatPfsTile);
        m_pfsKind->setCurrentValue(f);
    } else {
        m_tiles->setCurrentValue(f);
    }
    updateAll();
}

QString OneShotPage::format() const
{
    const QString t = m_tiles->currentValue();
    return t == kFormatPfsTile ? m_pfsKind->currentValue().toString() : t;
}

void OneShotPage::setOutputFolder(const QString& dir)
{
    m_outputEdited = true;
    m_output->setPath(QDir::toNativeSeparators(dir));
    updateNameLine();
    updateSpaceNote();
}

QString OneShotPage::outputFolder() const { return QDir::fromNativeSeparators(m_output->path().trimmed()); }

bool OneShotPage::languagesOn() const { return m_languages->isChecked(); }

QString OneShotPage::betaNote() const { return m_betaNote->text(); }

QString OneShotPage::explanation() const { return m_explain->property("fwMessage").toString(); }

QString OneShotPage::spaceNote() const { return m_spaceText; }

QStringList OneShotPage::languageCodes() const
{
    QStringList out = m_langChecks.keys();
    out.sort();
    return out;
}

void OneShotPage::setLanguageKept(const QString& code, bool keep)
{
    if (QCheckBox* c = m_langChecks.value(code))
        c->setChecked(keep);
}

QString OneShotPage::nameStem() const
{
    const auto& st = m_ctx.settings();
    const auto preset = gameinfo::imageNamePresetFromKey(st.value(gameinfo::keys::kNamePreset).toString())
                            .value_or(gameinfo::ImageNamePreset::TitleIdTitleVersion);
    gameinfo::ImageNameFields f;
    f.titleId = m_summary.titleId;
    f.title = m_summary.title;
    f.version = m_summary.version;
    const QString fwOverride = st.value(gameinfo::keys::kFirmwareOverride).toString();
    f.firmware = fwOverride.isEmpty() || fwOverride == QLatin1String("auto") ? gameinfo::firmwareMajor(m_summary.requiredFw) : fwOverride;
    f.sdk = m_summary.sdk;
    f.type = typeLabel(format());
    f.folderName = QFileInfo(m_summary.folder).fileName();
    return gameinfo::renderImageName(preset, st.value(gameinfo::keys::kNameTemplate).toString(), f);
}

QString OneShotPage::tempParent() const
{
    const QString custom = m_ctx.settings().value(general::keys::kTempFolder).toString().trimmed();
    return !custom.isEmpty() && QFileInfo(custom).isDir() ? custom : Paths::tempRoot();
}

QJsonObject OneShotPage::jobParameters() const
{
    QJsonObject p{{QStringLiteral("game"), m_summary.folder},
                  {QStringLiteral("targetSdk"), targetSdk()},
                  {QStringLiteral("format"), format()},
                  {QStringLiteral("output"), outputFolder()},
                  {QStringLiteral("proFix"), m_proFix->isChecked()},
                  {QStringLiteral("pssr2"), m_proConsole->isChecked()},
                  {QStringLiteral("keepBackportZip"), m_keepZip->isChecked()}};
    if (m_offline->isChecked() && !m_offlineRow->isHidden())
        p.insert(QStringLiteral("offline"), true);
    if (format() == kFormatFpkg)
        p.insert(QStringLiteral("bothFpkgGroups"), m_bothGroups->isChecked());
    else if (hasGame())
        p.insert(QStringLiteral("name"), nameStem());
    if (m_languages->isChecked()) {
        QStringList keep;
        for (auto it = m_langChecks.cbegin(); it != m_langChecks.cend(); ++it)
            if (it.value()->isChecked())
                keep << it.key();
        keep.sort();
        p.insert(QStringLiteral("keepLanguages"), QJsonArray::fromStringList(keep));
    }
    return p;
}

void OneShotPage::updateAll()
{
    const QString f = format();
    m_pfsRow->setVisible(m_tiles->currentValue() == kFormatPfsTile);
    m_bothRow->setVisible(f == kFormatFpkg);
    updateExplain();
    updateFirmwareNote();
    updateToolsRow();
    updateNameLine();
    updateSpaceNote();
    QString hint;
    if (!hasGame())
        hint = FW_TR("Choose the game folder first.");
    else if (outputFolder().isEmpty())
        hint = FW_TR("Choose the folder to save into.");
    setStartHint(hint);
}

void OneShotPage::updateExplain()
{
    m_explain->setVisible(hasGame()); // what will be done with this game; the empty page starts with Step 1
    const QString fw = QStringLiteral("%1.xx").arg(targetSdk());
    QString text;
    if (format() == kFormatFpkg)
        text = FW_TR("One Shot backports the game for firmware %1 with the bundled engine, then makes a clean base package and a "
                     "small backport package. Install the base, then the backport package that fits your firmware; after a "
                     "firmware change you only need another backport package, never a new base.")
                   .arg(fw);
    else
        text = FW_TR("One Shot backports the game for firmware %1 with the bundled engine, lays the backport over a linked copy "
                     "of the game and builds %2 from it, then verifies it. The game folder is not changed.")
                   .arg(fw, formatTitle(format()));
    m_explain->setMessage(text);
    m_explain->setProperty("fwMessage", text);
}

void OneShotPage::updateFirmwareNote()
{
    const int n = targetSdk();
    m_firmwareCaption->setText(FW_TR("Choose the firmware your console has now. The backported game is set to SDK %1, so it "
                                     "loads on firmware %1.00 and later.")
                                   .arg(n));
    QString problem;
    if (const std::optional<int> own = gameSdkMajor(); own && n > 4 && n > *own)
        problem = FW_TR("This game's own SDK is %1: it already runs on firmware %2.xx and needs no backport. Choose %1.xx or "
                        "lower, or build it on the Build tab.")
                      .arg(*own)
                      .arg(n);
    m_firmwareMsg->set(problem, Tone::Warn);
}

void OneShotPage::updateToolsRow()
{
    const bool fpkg = format() == kFormatFpkg;
    m_toolsMsg->parentWidget()->setVisible(fpkg);
    if (!fpkg)
        return;
    const DependencyInfo info = m_ctx.dependencies().last(QStringLiteral("sony.pubcmd"));
    const bool ok = info.status == DependencyStatus::Ready;
    m_toolsMsg->set(ok ? FW_TR("Sony Publishing Tools found.") : FW_TR("FPKG needs your own Sony Publishing Tools (Settings › Tools)."),
                    ok ? Tone::Ok : Tone::Warn);
    m_toolsLink->setVisible(!ok);
}

void OneShotPage::updateNameLine()
{
    if (!hasGame()) {
        m_nameLine->setText({});
        return;
    }
    const int n = targetSdk();
    if (format() == kFormatFpkg) {
        const QString id = m_summary.titleId.isEmpty() ? QStringLiteral("PPSA00000") : m_summary.titleId;
        const QString group = integration::oneShotFpkgGroup(n);
        QString line = FW_TR("Saved as: the base package and %1").arg(fpkg::backportPackageName(id, group));
        if (m_bothGroups->isChecked())
            line += QStringLiteral(", ") + fpkg::backportPackageName(id, integration::oneShotFpkgGroup(integration::oneShotOtherGroupSdk(n)));
        m_nameLine->setText(line);
        return;
    }
    m_nameLine->setText(FW_TR("Saved as: %1").arg(integration::oneShotOutputName(nameStem(), m_summary.folder, format(), n)));
}

void OneShotPage::updateSpaceNote()
{
    const quint64 gen = ++m_spaceGen; // an answer still on its way is for the form as it was
    if (!hasGame() || outputFolder().isEmpty()) {
        m_spaceText.clear();
        m_spaceMsg->set({}, Tone::Info);
        m_free->forget();
        return;
    }
    const bool fpkg = format() == kFormatFpkg;
    const bool staged = !fpkg || m_languages->isChecked();
    const qint64 bytes = m_summary.bytes;
    const QString game = m_summary.folder, temp = tempParent(), out = outputFolder();
    // Compressed formats and a game without some of its languages end up
    // smaller; how much is only known on the way.
    const bool atMost = m_languages->isChecked() || format() == jobs::kFormatZstdImage || format() == kFormatZstdFolder;
    if (m_demo || isScreenshotMode())
        m_free->showExample(412LL << 30, QStringLiteral("D:"), bytes, atMost);
    else
        m_free->check(out, bytes, general::freeSpaceMarginBytes(m_ctx.settings().snapshot()), atMost);
    const QString time = FW_TR("It takes about as long as a backport on the Backport tab and a build on the Build tab together.");
    if (!staged) {
        m_spaceText = FW_TR("The game folder is read as it is. The base package is about the size of the game; the backport "
                            "packages are small.")
            + u' ' + time;
        m_spaceMsg->set(m_spaceText, Tone::Info);
        return;
    }
    if (m_demo || isScreenshotMode()) {
        m_spaceText = FW_TR("The game is not copied: the build reads it through hard links, with the backport's files laid over "
                            "them.")
            + u' ' + time;
        m_spaceMsg->set(m_spaceText, Tone::Info);
        return;
    }
    // A probe link on the drives: on a worker thread (a slow drive must not block).
    QPointer<OneShotPage> self(this);
    (void)QtConcurrent::run(&drivePool(), [self, gen, game, temp, out, bytes, fpkg, time] {
        const integration::StagePlan plan = integration::planStage(game, temp, out);
        QMetaObject::invokeMethod(qApp, [self, gen, plan, bytes, fpkg, time] {
            if (!self || gen != self->m_spaceGen)
                return;
            const QString need = fpkg ? FW_TR("The base package is about the size of the game; the backport packages are small.") + u' '
                                      : QString();
            Tone tone = Tone::Info;
            QString text;
            if (plan.mode == integration::StageMode::Linked) {
                text = FW_TR("The game is not copied: the build reads it through hard links, with the backport's files laid over "
                             "them.");
            } else {
                text = FW_TR("No hard link can be made from the game's drive to the temporary or the output folder, so the game is "
                             "copied to the temporary folder first (about %1 there). This takes longer.")
                           .arg(formatBytes(bytes));
                tone = Tone::Warn;
            }
            self->m_spaceText = text + u' ' + need + time;
            self->m_spaceMsg->set(self->m_spaceText, tone);
        }, Qt::QueuedConnection);
    });
}

// ---- languages (beta) ----------------------------------------------------------------------

void OneShotPage::scanLanguages()
{
    if (!hasGame()) {
        m_langStatus->setText(FW_TR("Choose the game first."));
        return;
    }
    m_langStatus->setText(FW_TR("Looking for language files\u2026"));
    const quint64 gen = ++m_langGen;
    const QString folder = m_summary.folder;
    QPointer<OneShotPage> self(this);
    (void)QtConcurrent::run([self, gen, folder] {
        std::map<QString, qint64> by;
        auto scan = tools::scanLanguages(folder, CancellationToken());
        if (scan.ok())
            for (const tools::LanguageItem& i : scan->items)
                by[i.code] += i.bytes;
        QList<QPair<QString, qint64>> list;
        for (const auto& [code, bytes] : by)
            list.append({code, bytes});
        QMetaObject::invokeMethod(qApp, [self, gen, list] {
            if (self && gen == self->m_langGen)
                self->fillLanguages(list);
        }, Qt::QueuedConnection);
    });
}

void OneShotPage::fillLanguages(const QList<QPair<QString, qint64>>& byCode)
{
    auto* grid = static_cast<QGridLayout*>(m_langGrid->layout());
    while (QLayoutItem* item = grid->takeAt(0)) {
        delete item->widget();
        delete item;
    }
    m_langChecks.clear();
    if (byCode.isEmpty()) {
        m_langStatus->setText(hasGame() && m_languages->isChecked() ? FW_TR("No separate language files in this game: nothing would be removed.")
                                                                     : QString());
        return;
    }
    m_langStatus->setText(FW_TR("Ticked languages stay; the others leave the build."));
    // English stays by default, else the first language.
    bool anyKept = false;
    for (const auto& [code, bytes] : byCode)
        anyKept = anyKept || code == u"en";
    int i = 0;
    for (const auto& [code, bytes] : byCode) {
        auto* c = new QCheckBox(QStringLiteral("%1 (%2)").arg(tools::languageName(code), formatBytes(bytes)), m_langGrid);
        c->setChecked(anyKept ? code == u"en" : i == 0);
        m_langChecks.insert(code, c);
        grid->addWidget(c, i / 3, i % 3);
        ++i;
    }
}

// ---- submit -------------------------------------------------------------------------------

QString OneShotPage::validateForm()
{
    if (m_summary.folder.isEmpty())
        return FW_TR("Choose the game folder first.");
    if (m_reader->isBusy())
        return FW_TR("The game is still being read. Try again in a moment.");
    if (!hasGame() || !QFileInfo(QDir(m_summary.folder).filePath(QStringLiteral("sce_sys/param.json"))).isFile())
        return !m_summary.isGame && m_summary.gameRoots.size() > 1
                   ? FW_TR("This folder holds several games. Choose one of them.")
                   : FW_TR("No PS5 game here: choose the folder that holds eboot.bin and sce_sys/param.json.");
    if (const std::optional<int> own = gameSdkMajor(); own && targetSdk() > 4 && targetSdk() > *own)
        return FW_TR("This game's own SDK is %1: it already runs on firmware %2.xx and needs no backport. Choose %1.xx or "
                     "lower, or build it on the Build tab.")
            .arg(*own)
            .arg(targetSdk());
    if (outputFolder().isEmpty())
        return FW_TR("Choose the folder to save into.");
    if (isSameOrInside(QFileInfo(outputFolder()).absoluteFilePath(), QFileInfo(m_summary.folder).absoluteFilePath()))
        return FW_TR("The output folder cannot be inside the game folder.");
    if (const QString full = m_free->problemNow(); !full.isEmpty())
        return full;
    if (m_languages->isChecked()) {
        if (m_langChecks.isEmpty())
            return FW_TR("This game has no separate language files to remove. Turn Remove languages off.");
        bool any = false;
        for (QCheckBox* c : std::as_const(m_langChecks))
            any = any || c->isChecked();
        if (!any)
            return FW_TR("Choose at least one language to keep.");
    }
    return {};
}

Result<QString> OneShotPage::submit(bool)
{
    return jobs::submitOneShot(m_ctx, jobParameters());
}

// ---- screenshots ----------------------------------------------------------------------------

QStringList OneShotPage::demoStates() const
{
    return {QStringLiteral("ready"), QStringLiteral("fpkg-beta")};
}

void OneShotPage::applyDemoState(const QString& name)
{
    JobFormPage::applyDemoState(name);
    if (name != QLatin1String("ready") && name != QLatin1String("fpkg-beta"))
        return;
    m_demo = true;
    GameSummary s;
    s.folder = QStringLiteral("D:/Games/PPSA01342 Demon's Souls");
    s.title = QStringLiteral("Demon's Souls");
    s.titleId = QStringLiteral("PPSA01342");
    s.version = QStringLiteral("01.000.004");
    s.sdk = QStringLiteral("7.00");
    s.requiredFw = QStringLiteral("7.00");
    s.bytes = 52LL * 1024 * 1024 * 1024;
    s.files = 18442;
    s.isGame = true;
    s.exists = true;
    m_summary = s;
    m_outputEdited = true;
    m_output->blockSignals(true);
    m_output->setPath(QStringLiteral("D:\\Images"));
    m_output->blockSignals(false);
    m_drop->hide();
    m_strip->show();
    m_stripTitle->setFullText(s.title);
    m_stripMeta->setFullText(s.metaLine());
    m_stripPath->setFullText(QDir::toNativeSeparators(s.folder));
    m_gameBadge->set(FW_TR("Ready"), Tone::Ok);
    m_gameBadge->setIconName(defaultBadgeIcon(Tone::Ok));
    m_gameMsg->set({}, Tone::Info);
    m_roots->hide();
    if (name == QLatin1String("fpkg-beta")) {
        m_tiles->setCurrentValue(kFormatFpkg);
        m_bothGroups->setChecked(true);
        m_languages->setChecked(true);
        fillLanguages({{QStringLiteral("en"), 812LL * 1024 * 1024},
                       {QStringLiteral("fr"), 790LL * 1024 * 1024},
                       {QStringLiteral("ja"), 801LL * 1024 * 1024}});
    } else {
        m_tiles->setCurrentValue(jobs::kFormatExfat);
    }
    updateAll();
}

void OneShotPage::clearDemoState()
{
    JobFormPage::clearDemoState();
    if (!m_demo)
        return;
    m_demo = false;
    m_summary = GameSummary{};
    m_outputEdited = false;
    m_languages->setChecked(false);
    m_bothGroups->setChecked(false);
    fillLanguages({});
    m_tiles->setCurrentValue(jobs::kFormatExfat);
    showGame();
}

} // namespace fw::pages
