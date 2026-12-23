#include "app/pages/BuildImagePage.h"

#include "app/pages/FormatHelperSheet.h"

#include "app/AppContext.h"
#include "app/services/JobSubmit.h"
#include "app/ui/Components.h"
#include "app/ui/Icons.h"
#include "app/ui/Motion.h"
#include "app/ui/Sheet.h"
#include "core/ArchiveSource.h"
#include "core/FileUtil.h"
#include "core/Tr.h"
#include "engines/ampr/Lz4Pack.h"
#include "engines/ampr/Module.h"
#include "engines/ampr/ZstdPack.h"
#include "engines/exfat/Module.h"
#include "engines/fpkg/BackportUpdate.h"
#include "engines/fpkg/ContentNaming.h"
#include "engines/fpkg/PackageInspect.h"
#include "engines/fpkg/FpkgBuilder.h"
#include "engines/fpkg/FpkgSettings.h"
#include "engines/fpkg/PubCmd.h"
#include "engines/gameinfo/Module.h"
#include "engines/gameinfo/Naming.h"
#include "engines/general/Module.h"
#include "engines/integration/Module.h"
#include "engines/pfs/Module.h"
#include "engines/ufs2/Module.h"

#include <QActionGroup>
#include <QApplication>
#include <QCursor>
#include <QDir>
#include <QDirIterator>
#include <QEventLoop>
#include <QFileDialog>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QHash>
#include <QJsonArray>
#include <QKeyEvent>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QRegularExpression>
#include <QScrollBar>
#include <QStorageInfo>
#include <QThread>
#include <QTimer>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

namespace fw::pages {

using namespace ui;
using namespace theme;

namespace {

const QString kShared = FW_TR_NOOP("Verification & after the build"); // a bucket key: translated where shown

// Settings every image/package job of that format reads, besides its own
// engine's keys (checked against the *Jobs.cpp / FpkgSettings readers).
const QString kVerify = general::keys::kVerifyAfterBuild;
const QString kVerifyMode = general::keys::kVerifyMode;
const QString kThreads = general::keys::kWorkerThreads;
const QString kSpeed = general::keys::kPerformanceMode;

// What each performance mode uses on this computer.
QString speedNote()
{
    const int cores = std::max(1, QThread::idealThreadCount());
    return FW_TR("This PC: %1 logical cores. Maximum uses %1, Balanced %2, Low impact %3.")
        .arg(cores)
        .arg(std::max(1, cores * 3 / 4))
        .arg(std::max(1, cores / 2));
}
const QString kKeepTemp = general::keys::kKeepJobTemp;
const QString kAutoUpload = integration::keys::kAutoUpload;

bool isSharedKey(const QString& key)
{
    static const QStringList shared = {kVerify, kVerifyMode, kThreads, kKeepTemp, kAutoUpload,
                                       exfat::keys::kDeleteSourceAfterVerify, ufs2::keys::kDeleteSourceAfterBuild,
                                       fpkg::keys::kComputeSha256, fpkg::keys::kPostVerify};
    return shared.contains(key);
}

QString bucketTitle(const SettingDef& d)
{
    if (isSharedKey(d.key))
        return kShared;
    if (d.section == QLatin1String("PlayGo"))
        return QStringLiteral("PlayGo");
    static const QHash<QString, QString> renamed = {
        {QStringLiteral("exFAT images"), FW_TR_NOOP("Image")},
        {QStringLiteral("exFAT contents"), FW_TR_NOOP("Contents")},
        {QStringLiteral("FFPKG images (UFS2)"), FW_TR_NOOP("Image")},
        {QStringLiteral("FFPKG contents"), FW_TR_NOOP("Contents")},
        {QStringLiteral("Folder images (.ffpfs)"), FW_TR_NOOP("Files inside .ffpfs images")},
    };
    const QString g = d.group.isEmpty() ? d.section : d.group;
    return renamed.value(g, g);
}

// Legacy %TYPE% labels (ui/tab_unibuild.py _TYPE_LABEL).
QString typeLabel(const QString& tile)
{
    if (tile == jobs::kFormatFfpkg)
        return QStringLiteral("ffpkg");
    if (tile == jobs::kFormatFfpfsc)
        return QStringLiteral("PFS");
    if (tile == kFormatFpkg)
        return QStringLiteral("FPKG");
    if (tile == kFormatZstdFolder)
        return QStringLiteral("zstd");
    if (tile == jobs::kFormatZstdImage)
        return QStringLiteral("ZSTD");
    return QStringLiteral("exFAT");
}

QString sourceKindOf(const QString& path)
{
    if (path.isEmpty())
        return {};
    const QFileInfo fi(path);
    if (fi.isDir())
        return QStringLiteral("folder");
    const QString ext = fi.suffix().toLower();
    if (ext == QLatin1String("exfat"))
        return QStringLiteral("exfat");
    if (ext == QLatin1String("ffpfsc") || ext == QLatin1String("ffpfs"))
        return QStringLiteral("ffpfsc");
    if (ext == QLatin1String("ffpkg"))
        return QStringLiteral("ffpkg");
    if (ext == QLatin1String("gp5"))
        return QStringLiteral("gp5");
    if (archive::archiveSourceSuffixes().contains(ext, Qt::CaseInsensitive))
        return QStringLiteral("zip"); // an archived dump (#67, #37): exFAT, FFPKG and PFS unpack it first
    return fi.exists() ? QStringLiteral("file") : QStringLiteral("folder");
}

// The name of an archived dump without its extension, and without the
// ".part1" of a multi-part RAR ("Game.part1.rar" -> "Game").
QString sourceStem(const QFileInfo& fi)
{
    QString stem = fi.completeBaseName();
    if (archive::isArchiveSource(fi.absoluteFilePath())) {
        static const QRegularExpression part(QStringLiteral("\\.part\\d+$"), QRegularExpression::CaseInsensitiveOption);
        stem.remove(part);
    }
    return stem;
}

// " · zstd-packed" for a game folder whose files are in zstd or LZ4 packs.
QString packedNote(const QString& folder, bool fpkg)
{
    if (folder.isEmpty() || !QFileInfo(folder).isDir())
        return {};
    const QDir d(folder);
    const QString kind = QFileInfo(d.filePath(ampr::kZstdIndexName)).isFile() ? QStringLiteral("zstd")
                         : QFileInfo(d.filePath(ampr::kLz4IndexName)).isFile() ? QStringLiteral("LZ4")
                                                                              : QString();
    if (kind.isEmpty())
        return {};
    return QStringLiteral(" \u00b7 ") + (fpkg ? FW_TR("%1-packed (unpacked for the package)") : FW_TR("%1-packed")).arg(kind);
}

QString sourceKindLabel(const QString& kind)
{
    if (kind == QLatin1String("exfat"))
        return FW_TR("exFAT image");
    if (kind == QLatin1String("ffpfsc"))
        return FW_TR("PFS image");
    if (kind == QLatin1String("ffpkg"))
        return FW_TR("FFPKG image");
    if (kind == QLatin1String("gp5"))
        return FW_TR(".gp5 project");
    if (kind == QLatin1String("zip"))
        return FW_TR("Archive (.zip, .7z, .rar)");
    return FW_TR("Game folder");
}

// ---- format tiles ------------------------------------------------------------------
// Six large choices (pages::OptionTiles): one row when it fits, otherwise
// three and three (the three images on the first row, the package, the
// packed folder and the ZSTD image below), two by two when narrow.
OptionTiles* tilesOf(QWidget* w) { return static_cast<OptionTiles*>(w); }

// One of several games found below the chosen folder: a 44 px row on the
// card (a plate that lifts on hover, like the strip above it), the game's
// folder, and "Use this game ›" at its end, so it reads as the choice it is.
// The folder is kept out of QAbstractButton::text(): a text there makes an
// '&' in a folder name ("Tom&Jerry") an Alt shortcut of the whole window that
// silently picks this game. The page names the row with setAccessibleName().
class GameRootRow : public QAbstractButton {
public:
    GameRootRow(const QString& folder, QWidget* parent) : QAbstractButton(parent), m_folder(folder)
    {
        setFocusPolicy(Qt::StrongFocus);
        setCursor(Qt::PointingHandCursor);
        setAttribute(Qt::WA_Hover);
        setFixedHeight(44);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        setProperty("fwRadius", radius::control);
        m_hover = new motion::Value(this, 0.0, motion::fast);
    }
    QSize sizeHint() const override { return {360, 44}; }
    QSize minimumSizeHint() const override { return {200, 44}; }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const qreal dpr = devicePixelRatioF();
        const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        const qreal active = isDown() ? 1.0 : m_hover->value();
        paintPlate(p, r, radius::control, active);
        // Worked out left to right and mirrored as it is drawn.
        const QRectF ir(r.left() + 8, r.center().y() - 14, 28, 28);
        p.setPen(Qt::NoPen);
        p.setBrush(color::bg_4);
        p.drawRoundedRect(mirrored(this, ir), 7, 7);
        p.drawPixmap(mirrored(this, QRectF(ir.center().x() - 8, ir.center().y() - 8, 16, 16)).toRect(),
                     iconPixmap(QStringLiteral("game"), 16, color::fg_2, dpr));
        // "Use this game ›" at the end, in the link colour.
        const QString use = FW_TR("Use this game");
        p.setFont(font::body());
        const int useW = QFontMetrics(font::body()).horizontalAdvance(use);
        const QRectF chevron(r.right() - 12 - 14, r.center().y() - 7, 14, 14);
        const QRectF useR(chevron.left() - 4 - useW, r.top(), useW, r.height());
        const QColor link = active > 0.0 ? color::fg_0 : color::accent_hi;
        p.setPen(link);
        p.drawText(mirrored(this, useR), Qt::AlignLeft | Qt::AlignVCenter, use);
        p.drawPixmap(mirrored(this, chevron).toRect(),
                     iconPixmap(isRightToLeft() ? QStringLiteral("chevron_left") : QStringLiteral("chevron_right"), 14, link, dpr));
        // The folder, cut in the middle when it is long (the whole path is the tooltip).
        const qreal tx = ir.right() + 12;
        const QRectF textR(tx, r.top(), std::max(0.0, useR.left() - 16 - tx), r.height());
        p.setFont(font::bodyStrong());
        p.setPen(color::fg_0);
        p.drawText(mirrored(this, textR), leftToRightText(this, Qt::AlignLeft | Qt::AlignVCenter),
                   QFontMetrics(font::bodyStrong()).elidedText(m_folder, Qt::ElideMiddle, int(textR.width())));
    }
    void enterEvent(QEnterEvent* e) override
    {
        m_hover->animateTo(1.0);
        QAbstractButton::enterEvent(e);
    }
    void leaveEvent(QEvent* e) override
    {
        m_hover->animateTo(0.0);
        QAbstractButton::leaveEvent(e);
    }
    void keyPressEvent(QKeyEvent* e) override
    {
        if (e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter) {
            click();
            return;
        }
        QAbstractButton::keyPressEvent(e);
    }

private:
    QString m_folder;       // a path below the chosen folder: shown literally, left to right
    motion::Value* m_hover; // the hover lift fades
};

// A label + caption on the left, a control on the right, a divider under it:
// the look of a SettingRow for controls that are not settings.
class DividerRow : public QWidget {
public:
    using QWidget::QWidget;

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.fillRect(QRect(0, height() - 1, width(), 1), color::border_1);
    }
};

// `more`: the longer explanation, behind an ⓘ next to the title (as a
// setting row shows its full description).
QWidget* plainRow(const QString& title, const QString& help, QWidget* control, QWidget* parent, QLabel** helpOut = nullptr,
                  const QString& more = {})
{
    auto* row = new DividerRow(parent);
    auto* h = hbox(row, space::lg, QMargins(0, 6, 0, 6));
    auto* left = new QWidget(row);
    auto* col = vbox(left, 2);
    auto* titleRow = new QHBoxLayout;
    titleRow->setSpacing(space::sm);
    auto* name = label(title, TextStyle::Body, color::fg_1, left);
    titleRow->addWidget(name);
    if (!more.isEmpty()) {
        auto* info = new QLabel(left);
        info->setPixmap(iconPixmap(QStringLiteral("info"), 14, color::fg_5, left->devicePixelRatioF()));
        info->setFixedSize(16, 16);
        info->setCursor(Qt::WhatsThisCursor);
        info->setToolTip(plainTip(more));
        name->setToolTip(plainTip(more));
        titleRow->addWidget(info, 0, Qt::AlignVCenter);
    }
    titleRow->addStretch(1);
    col->addLayout(titleRow);
    auto* cap = caption(help, left);
    cap->setWordWrap(true);
    cap->setVisible(!help.isEmpty());
    col->addWidget(cap);
    if (helpOut)
        *helpOut = cap;
    h->addWidget(left, 1);
    if (control)
        h->addWidget(control, 0, Qt::AlignRight | Qt::AlignVCenter);
    return row;
}

// Jobs that run the publisher and follow the live CPU limit.
bool isPackageBuildKind(const QString& kind)
{
    return kind == QLatin1String("fpkg.build") || kind == QLatin1String("fpkg.addon") || kind == QLatin1String("fpkg.backport")
        || kind == QLatin1String("fpkg.verify") || kind == QLatin1String("fpkg.extract");
}

// "D:" for a volume root like "D:/".
QString driveName(const QString& rootPath)
{
    if (rootPath.size() >= 2 && rootPath[1] == u':')
        return rootPath.left(2);
    return rootPath.isEmpty() ? FW_TR("this drive") : rootPath;
}

// What the drive of an output folder answers: its free space, whether it can
// hold a file of `largestFileBytes`, and whether the folder is there yet.
struct SpaceProbe {
    Result<DiskSpace> space;
    Result<QStringList> volume;
    bool exists;
};

// Tests: called on the worker before the drive is asked (blocks to play a
// drive that does not answer).
std::mutex g_spaceHookMutex;
std::function<void(const QString&)>& spaceProbeHook()
{
    static std::function<void(const QString&)> hook;
    return hook;
}

// The drive probes (A16) run on threads of their own, never on the global pool
// or the UI thread, one at a time per drive: a drive that does not answer
// (a NAS gone to sleep, a dead share) holds only its own probes, and a probe
// of another drive starts at once. While a drive's probe runs, only the
// newest request for that drive waits; an older one is dropped unasked.
QString driveRootOf(const QString& folder)
{
    const QString p = QDir::cleanPath(QDir::fromNativeSeparators(folder));
    if (p.startsWith(QLatin1String("//"))) { // \\server\share
        const QStringList parts = p.mid(2).split(u'/', Qt::SkipEmptyParts);
        return QStringLiteral("//") + parts.mid(0, 2).join(u'/').toLower();
    }
    if (p.size() >= 2 && p.at(1) == u':')
        return p.left(2).toUpper();
    return QStringLiteral("/");
}

struct ProbeLane {
    bool running = false;
    std::function<void()> next; // the newest request while one runs
};
std::mutex g_probeMutex;
QHash<QString, ProbeLane>& probeLanes()
{
    static QHash<QString, ProbeLane> lanes;
    return lanes;
}

void runDriveProbe(const QString& root, std::function<void()> work)
{
    {
        std::lock_guard lock(g_probeMutex);
        ProbeLane& lane = probeLanes()[root];
        if (lane.running) {
            lane.next = std::move(work);
            return;
        }
        lane.running = true;
    }
    std::thread([root, work = std::move(work)]() mutable {
        for (;;) {
            work();
            std::lock_guard lock(g_probeMutex);
            ProbeLane& lane = probeLanes()[root];
            if (!lane.next) {
                probeLanes().remove(root);
                return;
            }
            work = std::move(lane.next);
            lane.next = {};
        }
    }).detach();
}

// To the UI thread, unless the application is already gone (a probe that
// answers after the window closed).
void postToUi(std::function<void()> f)
{
    if (QCoreApplication* app = QCoreApplication::instance())
        QMetaObject::invokeMethod(app, std::move(f), Qt::QueuedConnection);
}

SpaceProbe probeOutputFolder(const QString& folder, qint64 largestFileBytes)
{
    std::function<void(const QString&)> hook;
    {
        std::lock_guard lock(g_spaceHookMutex);
        hook = spaceProbeHook();
    }
    if (hook)
        hook(folder);
    // A folder created by the build: measure the drive it will be on.
    QString probe = folder;
    while (!probe.isEmpty() && !QFileInfo::exists(probe))
        probe = QFileInfo(probe).absolutePath() == probe ? QString() : QFileInfo(probe).absolutePath();
    const QString at = probe.isEmpty() ? folder : probe;
    return {diskSpace(at), checkOutputVolume(at, largestFileBytes), QFileInfo::exists(folder)};
}

// A free-space answer older than this is asked again before a job starts.
constexpr qint64 kSpaceVerdictMs = 5000;

QWidget* sectionHeading(const QString& text, bool first, QWidget* parent)
{
    auto* w = new QWidget(parent);
    auto* l = vbox(w, 0, QMargins(0, first ? 2 : space::lg, 0, 4));
    auto* lab = label(i18n::translate(text).toUpper(), TextStyle::Overline, color::fg_3, w); // `text` is the bucket key
    l->addWidget(lab);
    return w;
}

} // namespace

// ---- construction ---------------------------------------------------------------------

BuildImagePage::BuildImagePage(AppContext& ctx, JobQueueModel& queueModel, QWidget* parent)
    : JobFormPage(ctx, queueModel, QStringLiteral("build"), FW_TR("Build image"),
                  FW_TR("Turn a game dump into an exFAT image that ShadowMount+, Kraken Mount and PCs can mount."),
                  FW_TR("Build image"), FW_TR("Image building"), parent)
{
    setNewJobText(FW_TR("New build"));
    m_reader = new GameInfoReader(this);
    m_reader->setFindGameRoots(true);
    connect(m_reader, &GameInfoReader::ready, this, &BuildImagePage::onSummary);
    connect(m_reader, &GameInfoReader::progress, this, [this](qint64 files, qint64 bytes) {
        m_sourceBadge->set(FW_TR("Scanning\u2026 %1 files \u00b7 %2").arg(formatCount(files), formatBytes(bytes)), Tone::Info);
        m_sourceBadge->setIconName(QStringLiteral("loader"));
    });

    buildSourceCard();
    buildFormatCard();
    buildPackageCard();
    buildSaveCard();
    buildAdvanced();
    buildSummaryCard();

    connect(&ctx.settings(), &SettingsStore::changed, this, [this](const QString& key, const QVariant&) {
        if (key == general::keys::kDefaultOutputDir)
            updateOutput();
        if (key == gameinfo::keys::kNamePreset || key == gameinfo::keys::kNameTemplate || key == gameinfo::keys::kFirmwareOverride) {
            m_nameEdited = false;
            renderFileName();
        }
        if (key == fpkg::keys::kPubToolsPath)
            m_ctx.checkDependenciesAsync();
        if (key == exfat::keys::kClusterSize)
            updateClusterNote();
        if (key == general::keys::kFreeSpaceMarginMiB || key == exfat::keys::kImageSizeGiB || key == exfat::keys::kSpareSpace
            || key == exfat::keys::kSpareSpaceMiB)
            checkSpace();
        if (key == ampr::keys::kZstdPack) {
            keepZstdPackOn();
            syncExfatKind();
        }
        if (key == kSpeed)
            updateSpeedNotes();
        if (key == fpkg::keys::kKeepDlcEmulator)
            updateDlcEmuNote();
    });
    connect(&ctx.settings(), &SettingsStore::resetDone, this, [this] {
        keepZstdPackOn();
        syncExfatKind();
        updateSpeedNotes();
        updateDlcEmuNote();
        checkSpace();
    });
    connect(&ctx, &AppContext::dependenciesChecked, this, &BuildImagePage::updateToolsStatus);
    connect(&m_ctx.queue(), &JobQueue::jobChanged, this, [this](const QString& id) {
        // Once per package build, when it starts (jobChanged also fires for every progress tick).
        if (m_liveLimitApplied.contains(id)) {
            if (auto rec = m_ctx.queue().record(id); !rec || rec->isTerminal())
                m_liveLimitApplied.remove(id);
            return;
        }
        auto rec = m_ctx.queue().record(id);
        if (rec && rec->state == JobState::Running && isPackageBuildKind(rec->kind)) {
            m_liveLimitApplied.insert(id);
            applyLiveCpuLimit();
        }
    });
    onFormatChanged();
    onPackageTypeChanged();
}

void BuildImagePage::buildSourceCard()
{
    auto* source = new Card(this);
    setSourceCard(source);
    m_sourceBadge = new Badge(FW_TR("Step 1"), Tone::Neutral, source);
    m_sourceBadge->setIconName(QString());
    source->setTitle(FW_TR("Game dump"), m_sourceBadge);
    m_drop = new DropZone(QStringLiteral("folder_open"), FW_TR("Drop a game dump folder or an archive (.zip, .7z, .rar) here"),
                          FW_TR("or click to browse \u2014 the folder that holds eboot.bin and sce_sys, or an archive of it"), source);
    m_drop->setAccessibleName(FW_TR("Choose the source"));
    connect(m_drop, &DropZone::clicked, this, &BuildImagePage::browseSource);
    source->body()->addWidget(m_drop);

    auto* strip = new Card(source, Card::Variant::Inset);
    m_strip = strip;
    strip->body()->setContentsMargins(2, 4, 2, 4);
    auto* sh = new QHBoxLayout;
    sh->setSpacing(space::md);
    m_stripTile = new IconTile(QStringLiteral("game"), 48, strip);
    sh->addWidget(m_stripTile);
    auto* scol = new QVBoxLayout;
    scol->setSpacing(3);
    // Title, IDs and path come from the dump (param.json, file names): shown literally.
    m_stripTitle = new ElideLabel({}, Qt::ElideRight, strip);
    m_stripTitle->setFont(font::subtitle());
    setTextColor(m_stripTitle, color::fg_0);
    m_stripMeta = new ElideLabel({}, Qt::ElideMiddle, strip);
    m_stripMeta->setFont(font::caption());
    setTextColor(m_stripMeta, color::fg_3);
    m_stripPath = new ElideLabel({}, Qt::ElideMiddle, strip);
    m_stripPath->setFont(font::monoSmall());
    keepLeftToRight(m_stripPath);
    setTextColor(m_stripPath, color::fg_4);
    scol->addWidget(m_stripTitle);
    scol->addWidget(m_stripMeta);
    scol->addWidget(m_stripPath);
    sh->addLayout(scol, 1);
    auto* rescan = new IconButton(QStringLiteral("refresh"), FW_TR("Read the source again"), IconButton::Size::Regular, strip);
    outlineIconButton(rescan); // beside "Change…": the same plate
    connect(rescan, &QToolButton::clicked, this, &BuildImagePage::refresh);
    sh->addWidget(rescan);
    auto* change = button(FW_TR("Change\u2026"), ButtonVariant::Secondary, QStringLiteral("folder"), strip);
    connect(change, &QPushButton::clicked, this, &BuildImagePage::browseSource);
    sh->addWidget(change);
    strip->body()->addLayout(sh);
    m_strip->hide();
    source->body()->addWidget(m_strip);

    m_sourceMsg = new MessageRow(source);
    source->body()->addWidget(m_sourceMsg);
    // Several games below the chosen folder: one row per game to choose from.
    m_rootsBox = new QWidget(source);
    auto* rl = vbox(m_rootsBox, space::xs);
    m_rootsList = new QVBoxLayout;
    m_rootsList->setSpacing(space::sm);
    rl->addLayout(m_rootsList);
    m_rootsBox->hide();
    source->body()->addWidget(m_rootsBox);
    form()->addWidget(source);
}

void BuildImagePage::buildFormatCard()
{
    auto* card = new Card(this);
    // Every card of the form says where it is in the order, as the first does.
    auto* step = new Badge(FW_TR("Step 2"), Tone::Neutral, card);
    step->setIconName(QString());
    auto* titleRow = card->setTitle(FW_TR("Format"), step);
    // For whoever does not know the six tiles yet: two questions, one suggestion.
    m_formatHelp = new Link(FW_TR("Which format do I need?"), card);
    m_formatHelp->setObjectName(QStringLiteral("format-help"));
    titleRow->insertWidget(titleRow->count() - 1, m_formatHelp);
    connect(m_formatHelp, &Link::activated, this, &BuildImagePage::openFormatHelper);
    auto* tiles = new OptionTiles(card);
    m_formatTiles = tiles;
    tiles->addTile(QStringLiteral("exFAT"), FW_TR("Fastest to build. Mounts with ShadowMount+ or Kraken Mount, and on a PC."),
                   QStringLiteral("drive"), jobs::kFormatExfat, FW_TR("Popular"));
    tiles->addTile(QStringLiteral("FFPKG"), FW_TR("UFS2 image (.ffpkg) that ShadowMount+ and Kraken Mount mount as it is."),
                   QStringLiteral("package"), jobs::kFormatFfpkg);
    tiles->addTile(QStringLiteral("PFS"), FW_TR("Compressed .ffpfsc or a plain .ffpfs."),
                   QStringLiteral("compress"), jobs::kFormatFfpfsc);
    tiles->addTile(QStringLiteral("FPKG"), FW_TR("Installable package. Needs your own Sony Publishing Tools."),
                   QStringLiteral("package_check"), kFormatFpkg);
    tiles->addTile(FW_TR("Packed folder"), FW_TR("No image: the game folder with its files in zstd packs, for a USB drive or FTP."),
                   QStringLiteral("archive"), kFormatZstdFolder, QStringLiteral("zstd"));
    // GitHub #98: one .zstd file, what Kraken Mount MOD mounts. Only the
    // reader's contract is proven (report 03), so the tile says Experimental.
    tiles->addTile(FW_TR("ZSTD image"), FW_TR("One .zstd file: an exFAT image with the game in zstd packs. For Kraken Mount MOD."),
                   QStringLiteral("compress"), jobs::kFormatZstdImage, FW_TR("Experimental"));
    tiles->setAccessibleName(FW_TR("Output format"));
    tiles->onChanged = [this](int) { onFormatChanged(); };
    card->body()->addWidget(tiles);

    m_essentialsHost = new QWidget(card);
    auto* eh = vbox(m_essentialsHost, 0);
    card->body()->addWidget(m_essentialsHost);
    form()->addWidget(card);

    // PFS: compressed container or uncompressed folder image (#36, #19).
    m_pfsKind = new Segmented(card);
    m_pfsKind->addSegment(FW_TR("Compressed"), {}, jobs::kFormatFfpfsc);
    m_pfsKind->addSegment(FW_TR("Uncompressed"), {}, jobs::kFormatFfpfs);
    m_pfsKind->setAccessibleName(FW_TR("PFS image type"));
    m_pfsKind->setToolTip(FW_TR("Compressed (.ffpfsc) saves space with zlib; how much depends on the game. Uncompressed "
                                         "(.ffpfs) is about the size of the dump and the fastest to read."));
    connect(m_pfsKind, &Segmented::currentChanged, this, [this](int) {
        applyRowVisibility();
        updatePfsRows();
        updateAdvancedSummary();
        if (!m_nameEdited)
            renderFileName();
        updateOutput();
        if (m_sourceMsg && sourceKind() == QLatin1String("zip"))
            refreshSourceState(); // an .ffpfsc from a 7z or RAR is unpacked first, an .ffpfs is not
    });

    // FPKG: the user's own Sony Publishing Tools, one compact row.
    auto* toolsRight = new QWidget(card);
    auto* trh = hbox(toolsRight, space::md);
    m_toolsBadge = new Badge(FW_TR("Checking\u2026"), Tone::Neutral, toolsRight);
    trh->addWidget(m_toolsBadge);
    m_toolsLink = new Link(FW_TR("Set up\u2026"), toolsRight);
    trh->addWidget(m_toolsLink);
    connect(m_toolsLink, &Link::activated, this, [this] {
        const DependencyInfo info = m_ctx.dependencies().last(QStringLiteral("sony.pubcmd"));
        // A Mac whose toolkit is found but no Wine: the link downloads it.
        if (info.status != DependencyStatus::Ready && info.fixJob == QLatin1String("tools.wine.download")) {
            auto r = jobs::submitWineDownload(m_ctx);
            if (!r.ok())
                emit toastRequested(Tone::Err, FW_TR("Download not started"), i18n::translate(r.error().message));
            else
                emit toastRequested(Tone::Info, FW_TR("Downloading Wine"),
                                    FW_TR("Once, from this project's GitHub release, and checked before use. FPKG builds can "
                                          "start when it is done; you can keep working."));
            return;
        }
        emit navigateRequested({QStringLiteral("settings"), {{QStringLiteral("section"), QStringLiteral("Tools")},
                                                             {QStringLiteral("key"), fpkg::keys::kPubToolsPath},
                                                             {QStringLiteral("howToFix"), info.howToFix}}});
    });
#ifdef Q_OS_WIN
    const QString toolsHint = FW_TR("FPKG builds run your own copy of prospero-pub-cmd.exe. Nothing from Sony is included or downloaded.");
#else
    const QString toolsHint = FW_TR("FPKG builds run your own copy of prospero-pub-cmd.exe through Wine. Nothing from Sony "
                                    "is included or downloaded.");
#endif
    m_toolsRow = plainRow(FW_TR("Sony Publishing Tools"), {}, toolsRight, card, &m_toolsDetail, toolsHint);
    m_toolsRow->setAccessibleName(FW_TR("Sony Publishing Tools"));
    m_toolsDetail->setToolTip(toolsHint);

    // One options panel per format: only that format's settings.
    const QStringList shared = {kVerify, kVerifyMode, kKeepTemp};
    m_formats.resize(6);
    m_formats[0].tile = jobs::kFormatExfat;
    // Every format shows the speed row (Performance mode) up front, and the
    // image formats the zstd packs switch; their details are under Advanced.
    // exFAT's cluster size and fixed image size are there too (5.3.1): the
    // automatic values are right for every mounter, so the card of the most
    // used format is the format, the image type and the speed.
    const QString zstd = QStringLiteral("ampr.");
    buildFormatOptions(m_formats[0],
                       {QStringLiteral("Build"), QStringLiteral("Verification"), QStringLiteral("Performance"), QStringLiteral("Advanced"),
                        QStringLiteral("PS5 connection")},
                       QStringList{QStringLiteral("exfat."), zstd, kThreads, kSpeed, kAutoUpload} + shared,
                       {exfat::keys::kEditStrategy, exfat::keys::kExtractParallel, exfat::keys::kExtractThreads},
                       {kSpeed});
    m_formats[1].tile = jobs::kFormatFfpkg;
    buildFormatOptions(m_formats[1],
                       {QStringLiteral("Build"), QStringLiteral("Verification"), QStringLiteral("Performance"), QStringLiteral("Advanced"),
                        QStringLiteral("PS5 connection")},
                       QStringList{QStringLiteral("ufs2."), zstd, kThreads, kSpeed, kAutoUpload} + shared, {},
                       {kSpeed, ampr::keys::kZstdPack});
    m_formats[2].tile = jobs::kFormatFfpfsc;
    buildFormatOptions(m_formats[2],
                       {QStringLiteral("PFS"), QStringLiteral("Build"), QStringLiteral("Verification"), QStringLiteral("Performance"),
                        QStringLiteral("Advanced"), QStringLiteral("PS5 connection")},
                       QStringList{QStringLiteral("pfs."), zstd, kThreads, kSpeed, kAutoUpload} + shared, {pfs::keys::kDeleteSourceAfterConvert},
                       {kSpeed, pfs::keys::kCompressionLevel, pfs::keys::kCompressFiles, ampr::keys::kZstdPack});
    m_formats[3].tile = kFormatFpkg;
    buildFormatOptions(m_formats[3],
                       {QStringLiteral("FPKG"), QStringLiteral("PlayGo"), QStringLiteral("Firmware and SDK"), QStringLiteral("Verification"),
                        QStringLiteral("Performance"), QStringLiteral("Advanced")},
                       {QStringLiteral("fpkg."), kVerify, kThreads, kSpeed, kKeepTemp}, {fpkg::keys::kPubToolsPath},
                       {kSpeed, fpkg::keys::kPlayGoChunkCount, fpkg::keys::kPostVerify});
    // Packed folder: the zstd pack settings (level and what to pack up front,
    // the check after packing under Advanced), speed, threads and temporary
    // files. No image verification and no PS5 upload: a folder is not uploaded
    // after the build. The "Compress game files" switch is what this output is,
    // so it is always on and never shown.
    m_formats[4].tile = kFormatZstdFolder;
    buildFormatOptions(m_formats[4], {QStringLiteral("Build"), QStringLiteral("Performance"), QStringLiteral("Advanced")},
                       {zstd, kThreads, kSpeed, kKeepTemp}, {}, {kSpeed, ampr::keys::kZstdLevel, ampr::keys::kPackStrategy});
    if (SettingRow* on = m_formats[4].panel->row(ampr::keys::kZstdPack))
        on->hide();
    // ZSTD image: an exFAT image with the game in zstd packs (image.build.zstd,
    // format exfat, named .zstd). The pack settings up front, the exFAT
    // settings that shape the image under Advanced; the "Compress game files"
    // switch is what this output is, so it is always on and never shown.
    m_formats[5].tile = jobs::kFormatZstdImage;
    buildFormatOptions(m_formats[5],
                       {QStringLiteral("Build"), QStringLiteral("Verification"), QStringLiteral("Performance"), QStringLiteral("Advanced"),
                        QStringLiteral("PS5 connection")},
                       QStringList{QStringLiteral("exfat."), zstd, kThreads, kSpeed, kAutoUpload} + shared,
                       // The packer writes the AMPR index, the source is never deleted and a .zstd always has
                       // 512-byte sectors (image.build.zstd; Kraken Mount MOD reads no other size).
                       {exfat::keys::kEditStrategy, exfat::keys::kExtractParallel, exfat::keys::kExtractThreads, exfat::keys::kAmprIndex,
                        exfat::keys::kDeleteSourceAfterVerify, exfat::keys::kSectorSize},
                       {kSpeed, ampr::keys::kZstdLevel, ampr::keys::kPackStrategy, exfat::keys::kClusterSize});
    if (SettingRow* on = m_formats[5].panel->row(ampr::keys::kZstdPack))
        on->hide();
    keepZstdPackOn();
    connect(m_formats[4].panel, &JobOptionsPanel::overridesChanged, this, &BuildImagePage::keepZstdPackOn);
    connect(m_formats[5].panel, &JobOptionsPanel::overridesChanged, this, &BuildImagePage::keepZstdPackOn);
    updateSpeedNotes();
    // The PFS type row leads the PFS essentials; the tools row leads FPKG's.
    // (layout items 0 and 1 are the hairline and the space under it)
    if (auto* l = qobject_cast<QVBoxLayout*>(m_formats[2].essentials->layout())) {
        m_pfsKindRow = plainRow(FW_TR("Image type"), FW_TR("Compressed (.ffpfsc) saves space; uncompressed (.ffpfs) is fastest to read."),
                                m_pfsKind, m_formats[2].essentials, nullptr,
                                FW_TR("Compressed (.ffpfsc) saves space with zlib; how much depends on the game. Uncompressed "
                                      "(.ffpfs) is about the size of the dump and the fastest to read."));
        l->insertWidget(2, m_pfsKindRow);
    }
    if (auto* l = qobject_cast<QVBoxLayout*>(m_formats[3].essentials->layout()))
        l->insertWidget(2, m_toolsRow);
    // exFAT leads with the choice that changes the image's size most: the
    // same .exfat, with the game's files in zstd packs or as they are.
    if (auto* l = qobject_cast<QVBoxLayout*>(m_formats[0].essentials->layout())) {
        const QString more = FW_TR("Compressed keeps the .exfat name and the way you mount it, and is smaller: the game's files go "
                                   "into zstd packs that the bundled ampr-emu-ng reads on the console. How much smaller depends on "
                                   "the game. Not every game works compressed yet: keep your original dump.");
        m_exfatKind = new Segmented(m_formats[0].essentials);
        m_exfatKind->addSegment(FW_TR("Standard"), {}, false);
        m_exfatKind->addSegment(FW_TR("Compressed"), {}, true);
        m_exfatKind->setAccessibleName(FW_TR("exFAT image type"));
        m_exfatKind->setToolTip(more);
        m_exfatKindRow = plainRow(FW_TR("Image type"),
                                  FW_TR("Compressed is a smaller .exfat: the game's files go into zstd packs."),
                                  m_exfatKind, m_formats[0].essentials, nullptr, more);
        m_exfatKindRow->setObjectName(QStringLiteral("exfat-kind-row"));
        l->insertWidget(2, m_exfatKindRow);
        connect(m_exfatKind, &Segmented::currentChanged, this, [this](int) {
            JobOptionsPanel* panel = m_formats[0].panel;
            const bool on = m_exfatKind->currentValue().toBool();
            if (panel->effectiveValue(ampr::keys::kZstdPack).toBool() != on)
                panel->setOverride(ampr::keys::kZstdPack, on);
        });
        connect(m_formats[0].panel, &JobOptionsPanel::overridesChanged, this, &BuildImagePage::syncExfatKind);
        syncExfatKind();
    }
    // The ZSTD image leads with what loads it (report 03, ZSTD-3): never more
    // than the investigation proved.
    if (auto* l = qobject_cast<QVBoxLayout*>(m_formats[5].essentials->layout())) {
        m_zstdImageNote = plainRow(FW_TR("Kraken Mount MOD only"),
                                   FW_TR("A .zstd file is an exFAT image with zstd packs inside. Kraken Mount MOD mounts it; "
                                         "ShadowMount+ does not: rename it to .exfat for ShadowMount+.")
                                       + u' '
                                       + FW_TR("Experimental: not yet confirmed against ModGames44's own tool or on a console."),
                                   nullptr, m_formats[5].essentials);
        m_zstdImageNote->setObjectName(QStringLiteral("zstd-image-note"));
        l->insertWidget(2, m_zstdImageNote);
    }
    for (auto& fo : m_formats)
        eh->addWidget(fo.essentials);
}

bool BuildImagePage::isZstdImage() const { return tile() == jobs::kFormatZstdImage; }

void BuildImagePage::buildFormatOptions(FormatOptions& fo, const QStringList& sections, const QStringList& keyFilter,
                                        const QStringList& exclude, const QStringList& essentials)
{
    fo.panel = new JobOptionsPanel(m_ctx, sections, exclude + QStringList{general::keys::kDefaultOutputDir}, this);
    fo.panel->setObjectName(QStringLiteral("options-%1").arg(fo.tile));
    fo.panel->setKeyFilter(keyFilter);
    fo.panel->setGroupCards(false);
    fo.panel->build();
    fo.panel->hide(); // its rows are placed below; the panel keeps their state
    QLayout* panelLayout = fo.panel->layout();
    const auto take = [panelLayout](SettingRow* row) {
        if (panelLayout)
            panelLayout->removeWidget(row);
    };

    // Essentials: a hairline under the tiles, then the rows.
    fo.essentials = new QWidget(m_essentialsHost);
    auto* el = vbox(fo.essentials, 0);
    auto* line = hairline(fo.essentials);
    el->addSpacing(space::md);
    el->insertWidget(0, line);
    for (const QString& key : essentials)
        if (SettingRow* row = fo.panel->row(key)) {
            take(row);
            el->addWidget(row);
            fo.essentialKeys << key;
        }
    fo.essentials->setVisible(false);

    // Advanced: the remaining rows by bucket, "Verification & after the build" last.
    QStringList order;
    QHash<QString, QStringList> byBucket;
    for (const QString& key : fo.panel->keys()) {
        if (fo.essentialKeys.contains(key))
            continue;
        const SettingDef* d = m_ctx.schema().find(key);
        if (!d)
            continue;
        const QString b = bucketTitle(*d);
        if (!order.contains(b) && b != kShared)
            order << b;
        byBucket[b] << key;
        fo.bucketOf.insert(key, b);
    }
    if (byBucket.contains(kShared))
        order << kShared;
    fo.advanced = new QWidget(this); // moved into the Advanced section by buildAdvanced()
    auto* al = vbox(fo.advanced, 0);
    for (const QString& b : order) {
        auto* head = sectionHeading(b, b == order.first(), fo.advanced);
        fo.headings.insert(b, head);
        al->addWidget(head);
        for (const QString& key : byBucket.value(b)) {
            SettingRow* row = fo.panel->row(key);
            take(row);
            al->addWidget(row);
            fo.advancedKeys << key;
        }
    }
    fo.advanced->setVisible(false);
    connect(fo.panel, &JobOptionsPanel::overridesChanged, this, [this, tile = fo.tile] {
        updateSpeedNotes();
        if (tile == kFormatFpkg)
            updateDlcEmuNote(); // "Keep the DLC emulator" for this job
        if (tile != this->tile())
            return;
        if (m_sourceMsg && sourceKind() == QLatin1String("zip"))
            refreshSourceState(); // the zstd packs switch decides whether an archive is unpacked first
        updateAdvancedSummary();
        updateClusterNote();
        updatePfsRows();
        if (m_output) // the image size and free-space rows change what the output needs
            checkSpace();
    });
}

// The panel clears a row's message whenever it refreshes the row (an edit, a
// change of the global value), so the note is put back each time.
void BuildImagePage::updateSpeedNotes()
{
    for (auto& fo : m_formats)
        if (fo.panel)
            if (SettingRow* row = fo.panel->row(kSpeed))
                row->setMessage(speedNote(), Tone::Neutral);
}

void BuildImagePage::buildPackageCard()
{
    auto* details = new Card(this);
    m_packageCard = details;
    auto* step = new Badge(FW_TR("Step 3"), Tone::Neutral, details); // FPKG only: Save to is step 4 then
    step->setIconName(QString());
    details->setTitle(FW_TR("Package"), step);
    m_packageType = new Segmented(details);
    m_packageType->addSegment(FW_TR("App"), {}, QStringLiteral("app"));
    m_packageType->addSegment(FW_TR("Add-on"), {}, QStringLiteral("addon"));
    m_packageType->addSegment(FW_TR("Update"), {}, QStringLiteral("update"));
    m_packageType->addSegment(FW_TR("Backport"), {}, QStringLiteral("backport"));
    m_packageType->setAccessibleName(FW_TR("Package type"));
    m_packageType->setToolTip(FW_TR("Backport: build backport files as their own update package that installs over "
                                             "the game's base package, so the game package stays original."));
    details->body()->addWidget(field(FW_TR("Package type"), m_packageType, {}, details));
    connect(m_packageType, &Segmented::currentChanged, this, [this](int) { onPackageTypeChanged(); });

    m_contentId = textInput(QStringLiteral("UPxxxx-PPSAxxxxx_00-xxxxxxxxxxxxxxxx"), true, details);
    m_contentId->setMaxLength(36);
    m_contentId->setAccessibleName(FW_TR("Content ID"));
    auto* grid = new QWidget(details);
    auto* gh = hbox(grid, space::md);
    gh->setAlignment(Qt::AlignTop);
    gh->addWidget(field(FW_TR("Content ID"), m_contentId, {}, grid), 3);
    m_version = textInput(QStringLiteral("01.000.000"), true, grid);
    m_version->setAccessibleName(FW_TR("Version"));
    gh->addWidget(field(FW_TR("Version"), m_version, {}, grid), 1);
    details->body()->addWidget(grid);
    m_title = textInput({}, false, details);
    m_title->setAccessibleName(FW_TR("Title"));
    // The name the console shows. "Title for all languages" (default on,
    // GitHub #94) writes it for every language of param.json; off, only the
    // default language (as the reference toolkit does) and a console in
    // another language shows that language's own name.
    m_titleRow = field(FW_TR("Title"), m_title, {}, details);
    details->body()->addWidget(m_titleRow);
    m_titleAll = new Switch(details);
    m_titleAll->setChecked(true);
    m_titleAll->setAccessibleName(FW_TR("Title for all languages"));
    m_titleAllRow = plainRow(FW_TR("Title for all languages"),
                             FW_TR("A changed title is written for every language of param.json. Off: only the default language, and a "
                                   "console set to another language shows that language's own name."),
                             m_titleAll, details);
    m_titleAllRow->setObjectName(QStringLiteral("title-all-languages"));
    details->body()->addWidget(m_titleAllRow);
    // App builds of a game with a DLC emulator: its DLC data goes into the
    // package, and the list is edited in Library › DLC emulator.
    m_dlcEmuRow = new QWidget(details);
    {
        auto* dh = hbox(m_dlcEmuRow, space::sm);
        auto* note = caption(FW_TR("This game has a DLC emulator (dlc_emu.ini): DLC data in its mount folders is packed with the game."), m_dlcEmuRow);
        note->setWordWrap(true);
        dh->addWidget(note, 1);
        auto* edit = new Link(FW_TR("Edit the DLC list"), m_dlcEmuRow);
        connect(edit, &Link::activated, this, [this] {
            emit navigateRequested({QStringLiteral("library"), {{QStringLiteral("tab"), QStringLiteral("dlc")}, {QStringLiteral("dlcFolder"), m_sourcePath}}});
        });
        dh->addWidget(edit, 0, Qt::AlignTop);
    }
    m_dlcEmuRow->hide();
    details->body()->addWidget(m_dlcEmuRow);
    // DLC to include (GitHub #95): DLC folders packed with the game. The
    // engine reads them in place as addcont<N> and adds their dlc_emu.ini
    // entries to the package; the game folder is not changed.
    {
        auto* box = new QWidget(details);
        auto* bl = vbox(box, space::sm);
        m_dlcRows = new QWidget(box);
        m_dlcRowsLayout = vbox(m_dlcRows, space::xs);
        m_dlcRows->hide();
        bl->addWidget(m_dlcRows);
        auto* row = new QWidget(box);
        auto* rh = hbox(row, space::sm);
        auto* add = button(FW_TR("Add DLC folder…"), ButtonVariant::Secondary, QStringLiteral("folder_plus"), row);
        add->setObjectName(QStringLiteral("add-dlc-folder"));
        connect(add, &QPushButton::clicked, this, &BuildImagePage::addDlcFolder);
        rh->addWidget(add);
        rh->addStretch(1);
        bl->addWidget(row);
        auto* note = caption(FW_TR("Optional. Each folder is one DLC's extracted content, with its own sce_sys/param.json. It is packed "
                                   "as the next free addcont folder with a dlc_emu.ini entry; your folders are not changed. The game "
                                   "needs the DLC emulator in fakelib."), box);
        note->setWordWrap(true);
        bl->addWidget(note);
        m_dlcField = field(FW_TR("DLC to include"), box, {}, details);
        m_dlcField->setObjectName(QStringLiteral("dlc-to-include"));
        details->body()->addWidget(m_dlcField);
    }
    connect(m_version, &QLineEdit::textEdited, this, [this] { m_autoVersion.clear(); });
    connect(m_contentId, &QLineEdit::textEdited, this, [this] { m_addonIdFor.clear(); });
    connect(m_contentId, &QLineEdit::textChanged, this, [this] { renderFileName(); });
    connect(m_version, &QLineEdit::textChanged, this, [this] { renderFileName(); });

    m_basePackage = new PathField(PathField::Mode::OpenFile, details);
    m_basePackage->setFilter(FW_TR("Packages") + QStringLiteral(" (*.pkg)"));
    m_basePackage->setDialogTitle(FW_TR("Choose the base package installed on the console"));
    m_baseField = new QWidget(details);
    {
        auto* bl = vbox(m_baseField, space::xs);
        bl->addWidget(field(FW_TR("Base package"), m_basePackage,
                            FW_TR("The .pkg the console already has; updates are built against it. With a game folder above you "
                                  "can leave it empty: the base package is then built from that folder too."), m_baseField));
        m_baseInfo = new MessageRow(m_baseField);
        m_baseInfo->hide();
        bl->addWidget(m_baseInfo);
    }
    m_baseField->hide();
    details->body()->addWidget(m_baseField);
    connect(m_basePackage, &PathField::pathChanged, this, [this](const QString&) { inspectBase(); });

    // Backport updates: 4.xx and/or 5.xx+ backport files (game-root layout), a folder or the Backport tab's ZIP.
    m_backportField = new QWidget(details);
    {
        auto* bl = vbox(m_backportField, space::md);
        // One under the other, each as wide as the card: these are long paths
        // ("…\FW 4xx PPSA01342 Demon's Souls (01.004.000) backport files.zip").
        auto* row = new QWidget(m_backportField);
        auto* rh = vbox(row, space::md);
        const auto picker = [this, row](const QString& label, const QString& hint, const QString& name) {
            auto* f = new PathField(PathField::Mode::Directory, row);
            f->setPlaceholder(FW_TR("Optional \u00b7 folder or archive"));
            f->edit()->setAccessibleName(name);
            f->setToolTip(FW_TR("Backport files in game-root layout (eboot.bin, sce_module/, fakelib/ \u2026): a folder, "
                                         "the ZIP the Backport tab made, or a .7z or .rar archive. Leave empty to omit this "
                                         "firmware group."));
            QObject::disconnect(f->browseButton(), &QPushButton::clicked, nullptr, nullptr);
            connect(f->browseButton(), &QPushButton::clicked, this, [this, f, label] { browseBackport(f, label); });
            connect(f, &PathField::pathChanged, this, [this](const QString&) {
                renderFileName();
                onPackageTypeChanged();
            });
            return std::pair<PathField*, QWidget*>(f, field(label, f, hint, row));
        };
        auto [p4, w4] = picker(FW_TR("Backport 4.xx"), FW_TR("Low firmware, optional."),
                               FW_TR("Backport 4.xx files"));
        auto [p5, w5] = picker(FW_TR("Backport 5.xx+"), FW_TR("All firmware, optional."),
                               FW_TR("Backport 5.xx+ files"));
        m_backport4 = p4;
        m_backport5 = p5;
        rh->addWidget(w4);
        rh->addWidget(w5);
        bl->addWidget(row);
        m_backportNote = caption(QString(), m_backportField);
        m_backportNote->setWordWrap(true);
        bl->addWidget(m_backportNote);
    }
    m_backportField->hide();
    details->body()->addWidget(m_backportField);

    m_addonField = new QWidget(details);
    auto* al = vbox(m_addonField, space::md);
    auto* arow = new QWidget(m_addonField);
    auto* ah = hbox(arow, space::md);
    ah->setAlignment(Qt::AlignTop);
    m_entitlementKey = textInput(FW_TR("32 hexadecimal characters"), true, arow);
    m_entitlementKey->setMaxLength(32);
    m_entitlementKey->setAccessibleName(FW_TR("Entitlement key"));
    ah->addWidget(field(FW_TR("Entitlement key"), m_entitlementKey, {}, arow), 2);
    m_volumeType = dropdown(arow);
    m_volumeType->addItem(FW_TR("prospero_ac \u00b7 add-on with data"), QStringLiteral("prospero_ac"));
    m_volumeType->setToolTip(FW_TR("prospero_al (licence only) is not supported."));
    ah->addWidget(field(FW_TR("Volume type"), m_volumeType, {}, arow), 1);
    al->addWidget(arow);
    auto* drow = new QWidget(m_addonField);
    auto* dh = hbox(drow, space::sm);
    dh->addWidget(caption(FW_TR("The source is the add-on's own folder (addcont0\u2026), not the game."), drow), 1);
    auto* fromIni = button(FW_TR("From dlc_emu.ini\u2026"), ButtonVariant::Secondary, QStringLiteral("database"), drow);
    connect(fromIni, &QPushButton::clicked, this, &BuildImagePage::pickFromDlcEmu);
    dh->addWidget(fromIni);
    al->addWidget(drow);
    m_addonField->hide();
    details->body()->addWidget(m_addonField);
    form()->addWidget(details);
}

void BuildImagePage::buildSaveCard()
{
    auto* dest = new Card(this);
    m_saveStep = new Badge(FW_TR("Step 3"), Tone::Neutral, dest);
    m_saveStep->setIconName(QString());
    dest->setTitle(FW_TR("Save to"), m_saveStep);
    auto* grid = new QWidget(dest);
    auto* gh = vbox(grid, space::md); // folder, then the file name: both get the full width
    m_output = new PathField(PathField::Mode::Directory, grid);
    m_output->setDialogTitle(FW_TR("Choose the output folder"));
    m_output->edit()->setAccessibleName(FW_TR("Output folder"));
    auto* outField = new QWidget(grid);
    auto* ol = vbox(outField, space::xs);
    ol->addWidget(label(FW_TR("Folder"), TextStyle::Body, color::fg_1, outField));
    ol->addWidget(m_output);
    m_spaceRow = new MessageRow(outField);
    ol->addWidget(m_spaceRow);
    gh->addWidget(outField, 1);

    auto* nameField = new QWidget(grid);
    auto* nl = vbox(nameField, space::xs);
    auto* labelRow = new QHBoxLayout;
    labelRow->setSpacing(space::sm);
    m_fileLabel = label(FW_TR("File name"), TextStyle::Body, color::fg_1, nameField);
    labelRow->addWidget(m_fileLabel);
    labelRow->addStretch(1);
    m_resetName = new Link(FW_TR("Reset"), nameField);
    m_resetName->setFont(font::caption());
    m_resetName->setToolTip(FW_TR("Use the name from Settings \u203a Build \u203a Output name again."));
    m_resetName->hide();
    connect(m_resetName, &Link::activated, this, [this] {
        m_nameEdited = false;
        renderFileName();
    });
    labelRow->addWidget(m_resetName);
    nl->addLayout(labelRow);
    auto* nameRow = new QHBoxLayout;
    nameRow->setSpacing(space::sm);
    m_fileName = textInput({}, false, nameField);
    m_fileName->setAccessibleName(FW_TR("File name"));
    m_fileName->setToolTip(FW_TR("Named by Settings \u203a Build \u203a Output name. Type to change it for this job."));
    m_fileLabel->setBuddy(m_fileName);
    nameRow->addWidget(m_fileName, 1);
    m_fileExt = monoLabel(QStringLiteral(".exfat"), nameField, color::fg_3);
    nameRow->addWidget(m_fileExt);
    m_nameMenuButton = new IconButton(QStringLiteral("tag"), FW_TR("Naming"), IconButton::Size::Regular, nameField);
    outlineIconButton(m_nameMenuButton); // a menu button beside a field, like Browse… beside the folder
    nameRow->addWidget(m_nameMenuButton);
    nl->addLayout(nameRow);
    gh->addWidget(nameField, 1);
    dest->body()->addWidget(grid);
    m_spaceBar = new InfoBar(Tone::Err, dest);
    m_spaceBar->hide();
    dest->body()->addWidget(m_spaceBar);
    form()->addWidget(dest);

    // Typing a folder asks the drive once the typing pauses, not once per
    // character (a half-typed network path can take seconds to answer). Until
    // then the check counts as pending, so a start asks the drive itself.
    m_spaceTimer = new QTimer(this);
    m_spaceTimer->setSingleShot(true);
    m_spaceTimer->setInterval(300);
    connect(m_spaceTimer, &QTimer::timeout, this, &BuildImagePage::checkSpace);
    connect(m_output, &PathField::pathChanged, this, [this](const QString&) {
        renderFileName();
        nextSpaceGen(); // answers about the folder before are dropped
        m_spaceState = SpaceCheck::Checking;
        m_spaceTimer->start();
    });
    connect(m_fileName, &QLineEdit::textEdited, this, [this](const QString& text) {
        m_nameEdited = true;
        m_userStem = text;
        m_resetName->show();
        const QString problem = text.trimmed().isEmpty() ? QString() : gameinfo::folderNameProblem(text.trimmed() + m_fileExt->text());
        setInputError(m_fileName, !problem.isEmpty());
        m_fileName->setToolTip(problem.isEmpty() ? FW_TR("Named by Settings \u203a Build \u203a Output name. Type to change it for this job.")
                                                 : plainTip(problem));
    });
    connect(m_nameMenuButton, &QToolButton::clicked, this, [this] {
        QMenu menu(this);
        menu.setToolTipsVisible(true); // each preset explains itself
        auto* group = new QActionGroup(&menu);
        const QString current = m_ctx.settings().value(gameinfo::keys::kNamePreset).toString();
        if (const SettingDef* d = m_ctx.schema().find(gameinfo::keys::kNamePreset))
            for (const auto& c : d->choices) {
                auto* a = menu.addAction(i18n::translate(c.label));
                a->setCheckable(true);
                a->setChecked(c.value == current);
                a->setToolTip(i18n::translate(c.description));
                group->addAction(a);
                const QString value = c.value;
                connect(a, &QAction::triggered, this, [this, value] {
                    (void)m_ctx.settings().setValue(gameinfo::keys::kNamePreset, value);
                    m_nameEdited = false;
                    renderFileName();
                });
            }
        menu.addSeparator();
        menu.addAction(FW_TR("Template and firmware\u2026"), this, [this] {
            emit navigateRequested({QStringLiteral("settings"), {{QStringLiteral("section"), QStringLiteral("Build")},
                                                                 {QStringLiteral("key"), gameinfo::keys::kNameTemplate}}});
        });
        menu.exec(menuAnchor(m_nameMenuButton));
    });
}

void BuildImagePage::buildAdvanced()
{
    m_advanced = new Disclosure(FW_TR("Advanced options"), {}, this);
    m_advanced->setAccessibleName(FW_TR("Advanced options"));
    m_advanced->body()->setSpacing(0);
    m_advancedHost = new QWidget(m_advanced);
    auto* hostLayout = vbox(m_advancedHost, 0);
    for (auto& fo : m_formats)
        hostLayout->addWidget(fo.advanced);
    m_advanced->body()->addWidget(m_advancedHost);
    m_advanced->body()->addSpacing(space::sm);
    m_advanced->body()->addWidget(hairline(m_advanced));
    auto* row = new QWidget(m_advanced);
    auto* h = hbox(row, space::lg, QMargins(0, 8, 0, 6));
    auto* lab = label(FW_TR("Open the output folder when done"), TextStyle::Body, color::fg_1, row);
    h->addWidget(lab, 1);
    m_openWhenDone = new Switch(row);
    m_openWhenDone->setAccessibleName(lab->text());
    h->addWidget(m_openWhenDone);
    m_advanced->body()->addWidget(row);
    auto* lrow = new QWidget(m_advanced);
    auto* lh = hbox(lrow, 6, QMargins(0, space::sm, 0, 0));
    lh->addStretch(1);
    m_settingsLink = new Link(FW_TR("All build settings"), lrow);
    connect(m_settingsLink, &Link::activated, this, [this] {
        const QString t = tile();
        const QString section = t == jobs::kFormatFfpfsc ? QStringLiteral("PFS") : t == kFormatFpkg ? QStringLiteral("FPKG") : QStringLiteral("Build");
        emit navigateRequested({QStringLiteral("settings"), {{QStringLiteral("section"), section}}});
    });
    lh->addWidget(m_settingsLink);
    m_advanced->body()->addWidget(lrow);
    form()->addWidget(m_advanced);
}

void BuildImagePage::buildSummaryCard()
{
    // FPKG only, above the Jobs dock: size, free space and the live CPU limit.
    auto* summary = new Card(this);
    m_summaryCard = summary;
    summary->setTitle(FW_TR("Package build"));
    summary->body()->setSpacing(space::sm);
    auto addStat = [summary](const QString& name, QLabel*& value) {
        auto* row = new QWidget(summary);
        auto* h = hbox(row, space::md);
        h->addWidget(label(name, TextStyle::Body, color::fg_1, row), 1);
        value = monoLabel(QStringLiteral("\u2014"), row, color::fg_0);
        h->addWidget(value);
        summary->body()->addWidget(row);
    };
    addStat(FW_TR("Source size"), m_estSize);
    addStat(FW_TR("Free on output drive"), m_freeSpace);
    auto* row = new QWidget(summary);
    auto* h = hbox(row, space::md);
    auto* col = new QVBoxLayout;
    col->setSpacing(2);
    col->addWidget(label(FW_TR("CPU cores while packing"), TextStyle::Body, color::fg_1, row));
    m_liveNote = caption(FW_TR("Lower it any time, even while packing."), row);
    col->addWidget(m_liveNote);
    h->addLayout(col, 1);
    m_liveCores = dropdown(row);
    const int cores = std::max(1, QThread::idealThreadCount());
    m_liveCores->addItem(FW_TR("All (%1)").arg(cores), 0);
    for (int c = cores - 1; c >= 1; --c)
        m_liveCores->addItem(FW_TR("%1 of %2").arg(c).arg(cores), c);
    m_liveCores->setAccessibleName(FW_TR("CPU cores while packing"));
    h->addWidget(m_liveCores);
    summary->body()->addWidget(row);
    connect(m_liveCores, &QComboBox::currentIndexChanged, this, [this](int) { applyLiveCpuLimit(); });
    aside()->insertWidget(0, summary);
}

// ---- format ---------------------------------------------------------------------------

QString BuildImagePage::tile() const { return tilesOf(m_formatTiles)->currentValue(); }

QString BuildImagePage::format() const
{
    const QString t = tile();
    if (t == jobs::kFormatFfpfsc && m_pfsKind && m_pfsKind->currentValue().toString() == jobs::kFormatFfpfs)
        return jobs::kFormatFfpfs;
    return t;
}

void BuildImagePage::openFormatHelper()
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

void BuildImagePage::setFormat(const QString& f)
{
    if (f == jobs::kFormatFfpfs || f == jobs::kFormatFfpfsc) {
        m_pfsKind->setCurrentValue(f);
        tilesOf(m_formatTiles)->setCurrentValue(jobs::kFormatFfpfsc);
    } else if (f == QLatin1String("pfs")) {
        tilesOf(m_formatTiles)->setCurrentValue(jobs::kFormatFfpfsc);
    } else {
        tilesOf(m_formatTiles)->setCurrentValue(f);
    }
}

BuildImagePage::FormatOptions* BuildImagePage::current()
{
    const QString t = tile();
    for (auto& fo : m_formats)
        if (fo.tile == t)
            return &fo;
    return nullptr;
}

const BuildImagePage::FormatOptions* BuildImagePage::current() const
{
    return const_cast<BuildImagePage*>(this)->current();
}

JobOptionsPanel* BuildImagePage::optionsPanel(const QString& f) const
{
    const QString t = f == jobs::kFormatFfpfs ? jobs::kFormatFfpfsc : f;
    for (const auto& fo : m_formats)
        if (fo.tile == t)
            return fo.panel;
    return nullptr;
}

QStringList BuildImagePage::visibleOptionKeys() const
{
    QStringList out;
    const FormatOptions* fo = current();
    if (!fo)
        return out;
    for (const QString& key : fo->panel->keys())
        if (SettingRow* row = fo->panel->row(key); row && !row->isHidden())
            out << key;
    return out;
}

QStringList BuildImagePage::essentialOptionKeys() const
{
    const FormatOptions* fo = current();
    return fo ? fo->essentialKeys : QStringList();
}

void BuildImagePage::onFormatChanged()
{
    const QString t = tile();
    const bool pkg = t == kFormatFpkg;
    const bool folder = t == kFormatZstdFolder;
    const bool zstdImage = t == jobs::kFormatZstdImage;
    for (auto& fo : m_formats) {
        const bool on = fo.tile == t;
        fo.essentials->setVisible(on && (!fo.essentialKeys.isEmpty() || fo.tile == jobs::kFormatFfpfsc || fo.tile == kFormatFpkg));
        fo.advanced->setVisible(on);
    }
    m_packageCard->setVisible(pkg);
    m_summaryCard->setVisible(pkg);
    m_saveStep->setText(pkg ? FW_TR("Step 4") : FW_TR("Step 3"));
    if (t == jobs::kFormatExfat)
        header()->setCaption(FW_TR("Turn a game dump into an exFAT image that ShadowMount+, Kraken Mount and PCs can mount."));
    else if (t == jobs::kFormatFfpkg)
        header()->setCaption(FW_TR("Turn a game dump into an FFPKG (UFS2) image that ShadowMount+ and Kraken Mount mount as it is."));
    else if (t == jobs::kFormatFfpfsc)
        header()->setCaption(FW_TR("Turn a game dump into a PFS image, compressed (.ffpfsc) or not (.ffpfs)."));
    else if (folder)
        header()->setCaption(FW_TR("Pack a game dump into a folder of zstd packs: smaller on the drive, read on the console by ampr-emu-ng, no image."));
    else if (zstdImage)
        header()->setCaption(FW_TR("Turn a game dump into one .zstd file: an exFAT image with the game in zstd packs, for Kraken Mount MOD (experimental)."));
    else
        header()->setCaption(FW_TR("Package a game folder, an image or a .gp5 project as an installable .pkg."));
    primaryButton()->setText(pkg ? FW_TR("Build package") : folder ? FW_TR("Pack game") : FW_TR("Build image"));
    // What the "not available in this build" state names follows the tile.
    setFeatureName(pkg ? FW_TR("Package building") : folder ? FW_TR("Packing a game folder") : FW_TR("Image building"));
    sourceCard()->setTitleText(pkg ? FW_TR("Source") : FW_TR("Game dump"));
    m_drop->setTitle(pkg ? FW_TR("Drop a game folder, an archive, an image or a .gp5 project here")
                         : FW_TR("Drop a game dump folder or an archive (.zip, .7z, .rar) here"));
    m_drop->setText(pkg ? FW_TR("or click to browse \u2014 a folder, an archive (.zip, .7z, .rar), an .exfat, .ffpfs, .ffpfsc or .ffpkg image, or a .gp5 project")
                        : FW_TR("or click to browse \u2014 the folder that holds eboot.bin and sce_sys, or an archive of it"));
    if (t == jobs::kFormatExfat)
        m_advanced->setCaption(FW_TR("Cluster and image size, free space, volume label, verification"));
    else if (t == jobs::kFormatFfpkg)
        m_advanced->setCaption(FW_TR("Block and fragment size, inodes, contents, verification"));
    else if (t == jobs::kFormatFfpfsc)
        m_advanced->setCaption(FW_TR("Threads, PFS format, source folder, verification"));
    else if (folder)
        m_advanced->setCaption(FW_TR("Check after packing, threads, temporary files"));
    else if (zstdImage)
        m_advanced->setCaption(FW_TR("Check after packing, free space, volume label, verification"));
    else
        m_advanced->setCaption(FW_TR("Packing, param.json, files, PlayGo, verification"));
    m_settingsLink->setText(t == jobs::kFormatExfat ? FW_TR("All exFAT settings")
                            : t == jobs::kFormatFfpkg ? FW_TR("All FFPKG settings")
                            : t == jobs::kFormatFfpfsc ? FW_TR("All PFS settings")
                            : folder || zstdImage ? FW_TR("All zstd settings")
                                     : FW_TR("All FPKG settings"));
    m_fileLabel->setText(pkg ? FW_TR("Package name") : folder ? FW_TR("Folder name") : FW_TR("File name"));
    m_fileName->setAccessibleName(m_fileLabel->text());
    m_fileName->setToolTip(pkg ? FW_TR("Named from the content ID and the version.")
                               : FW_TR("Named by Settings \u203a Build \u203a Output name. Type to change it for this job."));
    m_fileName->setReadOnly(pkg);
    m_fileExt->setVisible(!pkg && !folder);
    m_nameMenuButton->setVisible(!pkg);
    if (pkg)
        m_resetName->hide();
    else
        m_resetName->setVisible(m_nameEdited);
    if (folder || zstdImage)
        keepZstdPackOn();
    setRequiredKinds({pkg ? QStringLiteral("fpkg.build") : folder ? ampr::kPackJob : jobs::imageBuildKind(format())});
    updateStartHint();
    applyRowVisibility();
    updateAdvancedSummary();
    updateClusterNote();
    updatePfsRows();
    if (pkg) {
        updateToolsStatus();
        if (m_ctx.dependencies().last(QStringLiteral("sony.pubcmd")).id.isEmpty())
            m_ctx.checkDependenciesAsync();
    }
    // The source: images need a folder; FPKG also takes images and .gp5 projects.
    if (!m_sourcePath.isEmpty() && m_summary.exists)
        refreshSourceState();
    updateOutput();
}

void BuildImagePage::applyRowVisibility()
{
    const QString f = format();
    static const QStringList fileOnly = {pfs::keys::kCompressFiles, pfs::keys::kFileMinCompressMiB, pfs::keys::kFileBlockGain,
                                         pfs::keys::kFileMinGain, pfs::keys::kSkipExecutables};
    static const QStringList containerOnly = {pfs::keys::kContainerMinCompressMiB, pfs::keys::kContainerBlockGain};
    for (auto& fo : m_formats) {
        for (const QString& key : fo.panel->keys()) {
            SettingRow* row = fo.panel->row(key);
            if (!row)
                continue;
            bool hide = false;
            if (fo.tile == jobs::kFormatFfpfsc)
                hide = (f == jobs::kFormatFfpfsc && fileOnly.contains(key)) || (f == jobs::kFormatFfpfs && containerOnly.contains(key));
            if ((fo.tile == kFormatZstdFolder || fo.tile == jobs::kFormatZstdImage) && key == ampr::keys::kZstdPack)
                hide = true; // always on for this output
            if (fo.tile == jobs::kFormatExfat && key == ampr::keys::kZstdPack)
                hide = true; // the "Image type" row is this switch
            row->setHidden(hide);
        }
        // Dividers between visible rows; a heading only above a bucket with rows.
        const auto divide = [](const QList<SettingRow*>& rows) {
            for (int i = 0; i < rows.size(); ++i)
                rows[i]->setDivider(i + 1 < rows.size());
        };
        QList<SettingRow*> ess;
        for (const QString& key : fo.essentialKeys)
            if (SettingRow* row = fo.panel->row(key); row && !row->isHidden())
                ess << row;
        divide(ess);
        QHash<QString, QList<SettingRow*>> buckets;
        for (const QString& key : fo.advancedKeys)
            if (SettingRow* row = fo.panel->row(key); row && !row->isHidden())
                buckets[fo.bucketOf.value(key)] << row;
        for (auto it = fo.headings.begin(); it != fo.headings.end(); ++it) {
            it.value()->setVisible(buckets.contains(it.key()));
            divide(buckets.value(it.key()));
        }
    }
}

// Packed folder and ZSTD image: "Compress game files" is what these outputs
// are. Their hidden switch stays on whatever the global setting or the
// panel's overrides do, so the rows that depend on it never grey out.
void BuildImagePage::keepZstdPackOn()
{
    for (const QString& t : {kFormatZstdFolder, jobs::kFormatZstdImage}) {
        JobOptionsPanel* panel = optionsPanel(t);
        if (panel && !panel->effectiveValue(ampr::keys::kZstdPack).toBool())
            panel->setOverride(ampr::keys::kZstdPack, true);
    }
}

// The exFAT "Image type" row shows what the tile's zstd packs switch is,
// wherever the value came from (the row, the global setting, a restored job).
void BuildImagePage::syncExfatKind()
{
    if (!m_exfatKind)
        return;
    const bool on = m_formats[0].panel->effectiveValue(ampr::keys::kZstdPack).toBool();
    if (m_exfatKind->currentValue().toBool() != on)
        m_exfatKind->setCurrentValue(on);
}

void BuildImagePage::updateAdvancedSummary()
{
    const FormatOptions* fo = current();
    int n = 0;
    if (fo) {
        const QVariantMap ov = fo->panel->overrides();
        for (const QString& key : fo->advancedKeys)
            if (ov.contains(key))
                if (SettingRow* row = fo->panel->row(key); row && !row->isHidden())
                    ++n;
    }
    m_advanced->setSummary(n > 0 ? FW_TR("%1 changed").arg(n) : FW_TR("Defaults"), n > 0 ? Tone::Info : Tone::Neutral);
}

void BuildImagePage::updateClusterNote()
{
    // ShadowMount+ 1.7 and later mount exFAT only with 64 KiB clusters (and
    // Kraken Mount MOD attaches a .zstd as ShadowMount+ 1.7 does).
    for (const QString& t : {jobs::kFormatExfat, jobs::kFormatZstdImage}) {
        JobOptionsPanel* panel = optionsPanel(t);
        SettingRow* row = panel ? panel->row(exfat::keys::kClusterSize) : nullptr;
        if (!row)
            continue;
        const QString v = panel->effectiveValue(exfat::keys::kClusterSize).toString();
        if (v == QLatin1String("auto") || v == QLatin1String("65536") || v.isEmpty())
            row->setMessage({}, Tone::Neutral);
        else
            row->setMessage(FW_TR("ShadowMount+ 1.7 and later need 64 KB."), Tone::Warn);
    }
}

void BuildImagePage::updatePfsRows()
{
    JobOptionsPanel* panel = optionsPanel(jobs::kFormatFfpfsc);
    SettingRow* level = panel ? panel->row(pfs::keys::kCompressionLevel) : nullptr;
    if (!level)
        return;
    const bool folderImage = format() == jobs::kFormatFfpfs;
    const bool compressFiles = panel->effectiveValue(pfs::keys::kCompressFiles).toBool();
    level->setDisabledReason(folderImage && !compressFiles ? FW_TR("Only used when files inside the .ffpfs are compressed.") : QString());
}

void BuildImagePage::updateToolsStatus()
{
    if (!m_toolsBadge)
        return;
    const DependencyInfo info = m_ctx.dependencies().last(QStringLiteral("sony.pubcmd"));
    m_toolsDetail->show();
    if (info.id.isEmpty()) {
        m_toolsBadge->set(FW_TR("Checking\u2026"), Tone::Neutral);
        m_toolsBadge->setIconName(QStringLiteral("loader"));
        m_toolsDetail->setText(FW_TR("Your own prospero-pub-cmd.exe builds the package."));
        m_toolsLink->setText(FW_TR("Set up\u2026"));
    } else if (info.status == DependencyStatus::Ready) {
        m_toolsBadge->set(info.version.isEmpty() ? FW_TR("Found") : FW_TR("Found \u00b7 %1").arg(info.version), Tone::Ok);
        m_toolsBadge->setIconName(defaultBadgeIcon(Tone::Ok));
        m_toolsDetail->setText(info.path.isEmpty() ? FW_TR("Your own prospero-pub-cmd.exe builds the package.") : nativePath(info.path));
        m_toolsLink->setText(FW_TR("Change\u2026"));
    } else if (info.fixJob == QLatin1String("tools.wine.download")) {
        // macOS: the toolkit is there and Wine is one download away.
        m_toolsBadge->set(FW_TR("Wine needed"), Tone::Warn);
        m_toolsBadge->setIconName(defaultBadgeIcon(Tone::Warn));
        m_toolsDetail->setText(FW_TR("Sony's tools run through Wine. The app downloads it once from this project's GitHub "
                                     "release and checks it before use."));
        m_toolsLink->setText(i18n::translate(info.fixJobLabel));
    } else {
        const bool notSet = info.status == DependencyStatus::Missing;
        m_toolsBadge->set(notSet ? FW_TR("Not set") : i18n::translate(dependencyStatusName(info.status)), Tone::Warn);
        m_toolsBadge->setIconName(defaultBadgeIcon(Tone::Warn));
        m_toolsDetail->setText(notSet ? FW_TR("Needed to build packages. Nothing from Sony is included.")
                                      : (info.detail.isEmpty() ? info.howToFix : info.detail));
        m_toolsLink->setText(FW_TR("Set up\u2026"));
    }
}

// ---- source -----------------------------------------------------------------------

QString BuildImagePage::source() const { return m_sourcePath; }

QString BuildImagePage::sourceKind() const { return m_sourceKind; }

void BuildImagePage::setDragHighlight(bool on)
{
    JobFormPage::setDragHighlight(on);
    m_drop->setHighlighted(on);
}

bool BuildImagePage::acceptsDrop(const QList<QUrl>& urls) const
{
    // Not while the job monitor is up: the drop would change the form hidden behind it.
    if (urls.isEmpty() || isMonitorShown())
        return false;
    const QFileInfo fi(urls.first().toLocalFile());
    if (fi.isDir())
        return true;
    static const QStringList exts = {QStringLiteral("exfat"), QStringLiteral("ffpfsc"), QStringLiteral("ffpfs"),
                                     QStringLiteral("ffpkg"), QStringLiteral("gp5")};
    if (fi.isFile() && archive::isArchiveSource(fi.absoluteFilePath()))
        return true; // an archived dump (every tile unpacks it first, FPKG too: #37)
    return tile() == kFormatFpkg && fi.isFile() && exts.contains(fi.suffix().toLower());
}

void BuildImagePage::dropUrls(const QList<QUrl>& urls)
{
    if (acceptsDrop(urls))
        setSource(urls.first().toLocalFile());
}

void BuildImagePage::navigateWith(const QVariantMap& args)
{
    // Asked to set the form up (a source, a format): show it, not the monitor of an earlier job.
    if (!args.isEmpty())
        showForm();
    if (args.contains(QStringLiteral("format")))
        setFormat(args.value(QStringLiteral("format")).toString());
    if (args.contains(QStringLiteral("packageType")))
        m_packageType->setCurrentValue(args.value(QStringLiteral("packageType")).toString());
    if (args.contains(QStringLiteral("backport4xx")))
        m_backport4->setPath(args.value(QStringLiteral("backport4xx")).toString());
    if (args.contains(QStringLiteral("backport5xx")))
        m_backport5->setPath(args.value(QStringLiteral("backport5xx")).toString());
    if (args.contains(QStringLiteral("basePackage")))
        m_basePackage->setPath(args.value(QStringLiteral("basePackage")).toString());
    if (args.contains(QStringLiteral("source"))) {
        const QString src = args.value(QStringLiteral("source")).toString();
        // Images and .gp5 projects can only be packaged; a zipped dump is built like a folder.
        if (!src.isEmpty() && QFileInfo(src).isFile() && sourceKindOf(src) != QLatin1String("zip"))
            setFormat(kFormatFpkg);
        setSource(src);
    }
}

void BuildImagePage::onShown()
{
    if (isFpkg())
        updateToolsStatus();
    // The drive may have changed while the user was elsewhere (files deleted, a drive plugged in).
    checkSpace();
}

void BuildImagePage::refresh()
{
    if (!m_sourcePath.isEmpty())
        setSource(m_sourcePath);
    if (isFpkg())
        m_ctx.checkDependenciesAsync();
}

void BuildImagePage::browseSource()
{
    const QString start = m_ctx.settings().value(general::keys::kLastSourceDir).toString();
    // At the pointer for a click; under the control when it was the keyboard
    // (the pointer may be anywhere then).
    QPoint at = QCursor::pos();
    if (auto* from = qobject_cast<QWidget*>(sender()); from && !from->rect().contains(from->mapFromGlobal(at)))
        at = from->mapToGlobal(QPoint(0, from->height()));
    QString picked;
    if (!isFpkg()) {
        QMenu menu(this);
        auto* folder = menu.addAction(iconPixmap(QStringLiteral("folder"), 16, color::fg_2, devicePixelRatioF()), FW_TR("Game folder\u2026"));
        auto* zip = menu.addAction(iconPixmap(QStringLiteral("archive"), 16, color::fg_2, devicePixelRatioF()), FW_TR("Archived dump (.zip, .7z, .rar)\u2026"));
        QAction* chosen = menu.exec(at);
        if (chosen == folder)
            picked = QFileDialog::getExistingDirectory(window(), FW_TR("Choose the game dump folder"), start);
        else if (chosen == zip)
            picked = QFileDialog::getOpenFileName(window(), FW_TR("Choose the archived dump"), start,
                                                  FW_TR("Archives") + QStringLiteral(" (*.") + archive::archiveSourceSuffixes().join(QStringLiteral(" *.")) + u')');
    } else {
        QMenu menu(this);
        auto* folder = menu.addAction(iconPixmap(QStringLiteral("folder"), 16, color::fg_2, devicePixelRatioF()), FW_TR("Game folder\u2026"));
        auto* file = menu.addAction(iconPixmap(QStringLiteral("file"), 16, color::fg_2, devicePixelRatioF()), FW_TR("Image or .gp5 project\u2026"));
        auto* zip = menu.addAction(iconPixmap(QStringLiteral("archive"), 16, color::fg_2, devicePixelRatioF()), FW_TR("Archived dump (.zip, .7z, .rar)\u2026"));
        QAction* chosen = menu.exec(at);
        if (chosen == folder)
            picked = QFileDialog::getExistingDirectory(window(), FW_TR("Choose the game folder"), start);
        else if (chosen == file)
            picked = QFileDialog::getOpenFileName(window(), FW_TR("Choose the image or project"), start,
                                                  FW_TR("Images and projects") + QStringLiteral(" (*.exfat *.ffpfsc *.ffpfs *.ffpkg *.gp5)"));
        else if (chosen == zip)
            picked = QFileDialog::getOpenFileName(window(), FW_TR("Choose the archived dump"), start,
                                                  FW_TR("Archives") + QStringLiteral(" (*.") + archive::archiveSourceSuffixes().join(QStringLiteral(" *.")) + u')');
    }
    if (!picked.isEmpty())
        setSource(picked);
}

void BuildImagePage::setSource(const QString& path)
{
    // Reading the same source again (F5) is not a new source.
    const bool sameSource = !path.isEmpty() && QDir::fromNativeSeparators(path) == m_sourcePath;
    m_sourcePath = QDir::fromNativeSeparators(path);
    if (m_sourcePath != m_addonIdFor)
        m_addonIdFor.clear();
    m_sourceKind = sourceKindOf(m_sourcePath); // one stat here, not one per status-bar refresh
    updateStartHint();
    clearFormError();
    m_sourceMsg->clear();
    m_rootsBox->hide();
    m_rootChoices.clear();
    if (!sameSource)
        m_pendingRootNote.clear();
    if (path.isEmpty()) {
        m_reader->cancel();
        m_strip->hide();
        m_drop->show();
        m_sourceBadge->set(FW_TR("Step 1"), Tone::Neutral);
        m_sourceBadge->setIconName(QString());
        m_summary = {};
        updateDlcEmuNote();
        m_nameEdited = false;
        // The Package card described the source that is gone.
        m_detailsFor.clear();
        if (m_contentId) {
            m_contentId->clear();
            m_title->clear();
            if (m_autoVersion.isEmpty() || m_version->text().trimmed() != m_autoVersion)
                m_version->clear();
        }
        updateOutput();
        renderFileName();
        emit statusContextChanged();
        return;
    }
    // A new source gets its own name again (#16); the same one keeps the name the user typed.
    if (!sameSource)
        m_nameEdited = false;
    const QFileInfo fi(path);
    if (fi.isDir() || m_sourceKind == QLatin1String("zip")) {
        m_sourceBadge->set(FW_TR("Scanning\u2026"), Tone::Info);
        m_sourceBadge->setIconName(QStringLiteral("loader"));
        m_summary = {}; // nothing stale while the new folder is read
        updateDlcEmuNote();
        // …nor in the strip (when it shows the source before) and the status bar.
        m_stripTitle->setFullText(fi.fileName());
        m_stripMeta->setFullText({});
        m_stripPath->setFullText(QDir::toNativeSeparators(m_sourcePath));
        emit statusContextChanged();
        renderFileName();
        m_reader->summarize(m_sourcePath, true);
        (void)m_ctx.settings().setValue(general::keys::kLastSourceDir, fi.absolutePath());
        return;
    }
    m_reader->cancel();
    GameSummary s;
    s.folder = m_sourcePath;
    s.exists = fi.exists();
    s.isGame = fi.exists();
    s.bytes = fi.size();
    s.title = sourceStem(fi);
    static const QRegularExpression re(QStringLiteral("(CUSA|PPSA|PPLH)[-_ ]?(\\d{5})"), QRegularExpression::CaseInsensitiveOption);
    if (const auto m = re.match(fi.fileName()); m.hasMatch())
        s.titleId = (m.captured(1) + m.captured(2)).toUpper();
    if (fi.exists())
        (void)m_ctx.settings().setValue(general::keys::kLastSourceDir, fi.absolutePath());
    onSummary(s);
}

void BuildImagePage::onSummary(const GameSummary& s)
{
    // A wrapper folder holding exactly one game: use that game (#84, #53).
    if (s.exists && !s.isGame && s.gameRoots.size() == 1 && !m_demo) {
        const QString root = s.gameRoots.first();
        const QString note = QDir::toNativeSeparators(QDir(s.folder).relativeFilePath(root));
        const QString addonId = m_sourcePath == m_addonIdFor ? m_addonId : QString();
        setSource(root);
        m_pendingRootNote = note; // shown once the game folder is read
        if (!addonId.isEmpty()) { // the add-on chosen from dlc_emu.ini keeps its ID
            m_addonIdFor = m_sourcePath;
            m_addonId = addonId;
        }
        return;
    }
    m_summary = s;
    refreshSourceState();
    // Package details come from param.json. A new source replaces all of them:
    // one without its own (an image, a .gp5 project) must not be packaged with
    // the previous game's content ID and version. Reading the same source
    // again keeps what the user typed where param.json has nothing.
    if (s.exists && m_contentId) {
        const bool newSource = m_detailsFor != m_sourcePath;
        m_detailsFor = m_sourcePath;
        // For a file the summary's title is the file's name, not a title; an
        // archived dump's is the game's only when its param.json was read
        // (it has the content ID then).
        const bool titleRead = sourceKind() == QLatin1String("folder") || (sourceKind() == QLatin1String("zip") && !s.contentId.isEmpty());
        const QString title = titleRead ? s.title : QString();
        if (newSource || !s.contentId.isEmpty())
            m_contentId->setText(s.contentId);
        if (newSource || !title.isEmpty())
            m_title->setText(title);
        if ((newSource || !s.version.isEmpty()) && !(packageTypeKind() == PackageType::Backport && !m_autoVersion.isEmpty()))
            m_version->setText(s.version);
        // An add-on chosen from dlc_emu.ini: the entry's ID, not the payload folder's.
        if (!m_addonIdFor.isEmpty() && m_addonIdFor == m_sourcePath)
            m_contentId->setText(m_addonId);
    }
    if (m_estSize)
        m_estSize->setText(s.bytes > 0 ? formatBytes(s.bytes) : QStringLiteral("—"));
    updateDlcEmuNote();
    renderFileName();
    updateOutput();
    emit statusContextChanged();
}

// What the build does with an archived dump (#37), for the note under the
// source. It streams wherever the job does: exFAT and FFPKG, an uncompressed
// .ffpfs (files stored raw) from any archive, an .ffpfsc from a ZIP; with zstd
// packs the game is packed in one pass and only the packs (and the loose
// files) are written, plus, from a 7z or RAR, the packs' data in the
// temporary folder until the packs are laid out. FPKG, an .ffpfsc from a 7z
// or RAR and per-file PFS compression unpack it first.
QString BuildImagePage::archiveNote() const
{
    const GameSummary& s = m_summary;
    const QString f = format();
    const QString t = tile();
    const FormatOptions* fo = current();
    const bool zip = archive::isZipFormatArchive(m_sourcePath);
    const QString unpacks = FW_TR("The archive is unpacked to a temporary folder when the build starts (it needs %1 of free space there).")
                                .arg(formatBytes(s.bytes));
    if (t == kFormatFpkg)
        return unpacks;
    if (t == kFormatZstdFolder)
        return zip ? FW_TR("The packed folder is made straight from the archive: nothing is unpacked to disk.")
                   : FW_TR("The packed folder is made straight from the archive: nothing is unpacked, but up to %1 of packed "
                           "data waits in the temporary folder while it is made.")
                         .arg(formatBytes(s.bytes));
    const bool zstd = f == jobs::kFormatZstdImage || (fo && fo->panel->effectiveValue(ampr::keys::kZstdPack).toBool());
    if (zstd)
        return zip ? FW_TR("Nothing is unpacked: the game is packed straight from the archive. Its zstd packs need up to %1 "
                           "of temporary space before the image is built from them.")
                         .arg(formatBytes(s.bytes))
                   : FW_TR("Nothing is unpacked: the game is packed straight from the archive. Its zstd packs need up to %1 "
                           "of temporary space before the image is built from them, and as much again while they are made.")
                         .arg(formatBytes(s.bytes));
    const bool streams = f == jobs::kFormatExfat || f == jobs::kFormatFfpkg
                         || (f == jobs::kFormatFfpfs && !(fo && fo->panel->effectiveValue(pfs::keys::kCompressFiles).toBool()))
                         || (f == jobs::kFormatFfpfsc && zip);
    return streams ? FW_TR("The image is built straight from the archive: nothing is unpacked to disk.") : unpacks;
}

void BuildImagePage::refreshSourceState()
{
    const GameSummary& s = m_summary;
    if (m_sourcePath.isEmpty())
        return;
    const QString kind = sourceKind();
    const bool file = kind != QLatin1String("folder") && !kind.isEmpty();
    m_stripPath->setFullText(QDir::toNativeSeparators(s.folder.isEmpty() ? m_sourcePath : s.folder));
    m_rootsBox->hide();
    m_rootChoices.clear();
    if (!s.exists) {
        m_strip->hide();
        m_drop->show();
        m_sourceMsg->set(file ? FW_TR("This file does not exist. Choose another or check the drive.")
                              : FW_TR("This folder does not exist. Choose another or check the drive."), Tone::Err);
        m_sourceBadge->set(FW_TR("Not found"), Tone::Err);
        m_sourceBadge->setIconName(defaultBadgeIcon(Tone::Err));
    } else {
        m_drop->hide();
        m_strip->show();
        // An archive that could not be read has no title: its file name then.
        m_stripTitle->setFullText(s.title.isEmpty() ? QFileInfo(m_sourcePath).fileName() : s.title);
        if (file) {
            m_stripTile->setIconName(kind == QLatin1String("zip") ? QStringLiteral("archive")
                                     : kind == QLatin1String("gp5") ? QStringLiteral("file_cog")
                                     : kind == QLatin1String("ffpfsc") ? QStringLiteral("compress")
                                     : kind == QLatin1String("ffpkg") ? QStringLiteral("package") : QStringLiteral("drive"));
            QStringList meta{sourceKindLabel(kind)};
            if (!s.titleId.isEmpty())
                meta << s.titleId;
            if (s.bytes > 0)
                meta << formatBytes(s.bytes);
            m_stripMeta->setFullText(meta.join(QStringLiteral(" \u00b7 ")));
        } else {
            const QString line = s.metaLine();
            if (s.isGame) {
                m_stripTile->setIconName(QStringLiteral("game"));
                m_stripMeta->setFullText((line.isEmpty() ? sourceKindLabel(kind) : sourceKindLabel(kind) + QStringLiteral(" \u00b7 ") + line)
                                         + packedNote(s.folder, isFpkg()));
            } else {
                m_stripTile->setIconName(QStringLiteral("folder"));
                m_stripMeta->setFullText(s.gameRoots.size() > 1 ? FW_TR("Folder \u00b7 %1 games inside").arg(s.gameRoots.size())
                                                                : FW_TR("Folder without a game"));
            }
        }
        // An archived dump: every tile takes it, FPKG included (#37).
        if (kind == QLatin1String("zip") && (!s.isGame || !s.error.isEmpty())) {
            m_stripTile->setTone(Tone::Warn);
            m_sourceMsg->set(s.error.isEmpty() ? FW_TR("This archive holds no game (no eboot.bin or sce_sys/param.json).") : s.error, Tone::Warn);
            m_sourceBadge->set(FW_TR("Not a game"), Tone::Warn);
            m_sourceBadge->setIconName(defaultBadgeIcon(Tone::Warn));
        } else if (kind == QLatin1String("zip")) {
            m_stripTile->setTone(Tone::Ok);
            m_sourceMsg->set(archiveNote(), Tone::Neutral);
            m_sourceBadge->set(FW_TR("Ready"), Tone::Ok);
            m_sourceBadge->setIconName(defaultBadgeIcon(Tone::Ok));
        } else if (file && !isFpkg()) {
            m_stripTile->setTone(Tone::Warn);
            m_sourceMsg->set(FW_TR("Only FPKG can use an image or a .gp5 project. Choose the game folder for this format."), Tone::Warn);
            m_sourceBadge->set(FW_TR("Needs a folder"), Tone::Warn);
            m_sourceBadge->setIconName(defaultBadgeIcon(Tone::Warn));
        } else if (!s.isGame) {
            m_stripTile->setTone(Tone::Warn);
            showGameRoots(s);
        } else {
            m_stripTile->setTone(Tone::Ok);
            if (!m_pendingRootNote.isEmpty())
                m_sourceMsg->set(FW_TR("Found the game in %1.").arg(m_pendingRootNote), Tone::Info);
            else
                m_sourceMsg->clear();
            m_sourceBadge->set(FW_TR("Ready"), Tone::Ok);
            m_sourceBadge->setIconName(defaultBadgeIcon(Tone::Ok));
        }
    }
}

void BuildImagePage::showGameRoots(const GameSummary& s)
{
    while (QLayoutItem* it = m_rootsList->takeAt(0)) {
        delete it->widget();
        delete it;
    }
    m_rootChoices = s.gameRoots;
    if (s.gameRoots.isEmpty()) {
        QString text = FW_TR("No game here. Choose the folder that holds eboot.bin and sce_sys.");
        if (s.rootsTruncated)
            text = FW_TR("No game found in the first 4,000 folders. Choose the folder that holds eboot.bin and sce_sys.");
        m_sourceMsg->set(text, Tone::Warn);
        m_sourceBadge->set(FW_TR("Not a game dump"), Tone::Warn);
        m_sourceBadge->setIconName(defaultBadgeIcon(Tone::Warn));
        return;
    }
    m_sourceMsg->set(FW_TR("This folder holds %1 games. Choose one:").arg(s.gameRoots.size()), Tone::Info);
    m_sourceBadge->set(FW_TR("Choose a game"), Tone::Warn);
    m_sourceBadge->setIconName(defaultBadgeIcon(Tone::Warn));
    const int shown = std::min<int>(int(s.gameRoots.size()), 8);
    for (int i = 0; i < shown; ++i) {
        const QString root = s.gameRoots[i];
        auto* pick = new GameRootRow(QDir::toNativeSeparators(QDir(s.folder).relativeFilePath(root)), m_rootsBox);
        pick->setAccessibleName(FW_TR("Use %1").arg(QFileInfo(root).fileName()));
        pick->setToolTip(plainTip(nativePath(root)));
        connect(pick, &QAbstractButton::clicked, this, [this, root] { setSource(root); });
        m_rootsList->addWidget(pick);
    }
    QStringList rest;
    if (s.gameRoots.size() > shown)
        rest << FW_TR("and %1 more.").arg(s.gameRoots.size() - shown);
    if (s.rootsTruncated)
        rest << FW_TR("The search stopped after 4,000 folders.");
    if (!rest.isEmpty())
        m_rootsList->addWidget(caption(rest.join(u' '), m_rootsBox));
    m_rootsBox->show();
}

QString BuildImagePage::sourceMessage() const { return m_sourceMsg->text(); }

// ---- package (FPKG) ---------------------------------------------------------------

QString BuildImagePage::packageType() const { return m_packageType->currentValue().toString(); }

BuildImagePage::PackageType BuildImagePage::packageTypeKind() const
{
    const QString t = packageType();
    if (t == QLatin1String("addon"))
        return PackageType::Addon;
    if (t == QLatin1String("update"))
        return PackageType::Update;
    if (t == QLatin1String("backport"))
        return PackageType::Backport;
    return PackageType::App;
}

bool BuildImagePage::hasBackports() const
{
    return m_backport4 && (!m_backport4->path().trimmed().isEmpty() || !m_backport5->path().trimmed().isEmpty());
}

void BuildImagePage::onPackageTypeChanged()
{
    const QString t = packageType();
    const bool backport = t == QLatin1String("backport");
    m_baseField->setVisible(t == QLatin1String("update") || backport);
    m_addonField->setVisible(t == QLatin1String("addon"));
    m_backportField->setVisible(t == QLatin1String("app") || backport);
    // A backport update takes its identity from the base package.
    m_contentId->parentWidget()->setVisible(!backport);
    // An app or update package carries the game's own content ID (the engine
    // refuses any other), so the field only shows it; an add-on has its own.
    const bool ownId = t == QLatin1String("addon");
    m_contentId->setReadOnly(!ownId);
    m_contentId->setToolTip(ownId ? FW_TR("36 characters: the add-on's own content ID.")
                                  : FW_TR("Read from the game's sce_sys/param.json. A package must carry the game's own content ID, so it "
                                                   "cannot be changed here."));
    m_titleRow->setVisible(!backport);
    m_titleAllRow->setVisible(!backport && t != QLatin1String("addon"));
    m_dlcField->setVisible(t == QLatin1String("app"));
    if (backport) {
        m_backportNote->setText(FW_TR("Each backport becomes its own small update that installs over the base package, so the base stays the "
                                      "original game. Choosing both makes two alternative updates. Give the base package, the game folder "
                                      "above, or both: without a base package it is built from the folder first, without a folder the base is "
                                      "unpacked. Needs a verified SDK Fix toolchain."));
    } else {
        m_backportNote->setText(hasBackports()
                                    ? FW_TR("This game's package is built first, then a separate update for each "
                                                     "backport against it. Install the package, then the update for your firmware.")
                                    : FW_TR("Optional: add backport files to also get them as separate updates for "
                                                     "this package (the package itself stays the original game)."));
    }
    if (backport) {
        if (m_inspectedBase != m_basePackage->path().trimmed())
            inspectBase();
    } else {
        // An inspection still running belongs to the Backport type: its late
        // answer must not fill in a version or a base line for another type.
        ++m_baseGen;
        if (m_baseCancel)
            m_baseCancel->cancel();
        m_baseInfo->hide();
        m_inspectedBase.clear();
        m_baseTitleId.clear();
        if (!m_autoVersion.isEmpty()) {
            if (m_version->text().trimmed() == m_autoVersion)
                m_version->setText(m_summary.exists ? m_summary.version : QString());
            m_autoVersion.clear();
        }
    }
    updateDlcEmuNote();
    updateStartHint();
    renderFileName();
    updateOutput();
    checkSpace();
}

void BuildImagePage::updateDlcEmuNote()
{
    if (!m_dlcEmuRow)
        return;
    const bool app = m_packageType && packageTypeKind() == PackageType::App;
    const bool folder = m_summary.exists && m_summary.isGame && sourceKind() == QLatin1String("folder");
    // "Keep the DLC emulator" off, for this job or in Settings: the package
    // leaves dlc_emu.ini out and declares none of its mount folders, so the
    // note and the way to the list would describe another package.
    const JobOptionsPanel* fpkgOptions = optionsPanel(kFormatFpkg);
    const bool kept = !fpkgOptions || fpkgOptions->effectiveValue(fpkg::keys::kKeepDlcEmulator).toBool();
    m_dlcEmuRow->setVisible(app && folder && kept && QFileInfo(QDir(m_sourcePath).filePath(QStringLiteral("dlc_emu.ini"))).isFile());
}

bool BuildImagePage::includesDlc() const
{
    return isFpkg() && m_packageType && packageTypeKind() == PackageType::App && !m_dlcFolders.isEmpty();
}

void BuildImagePage::setDlcFolders(const QStringList& folders)
{
    QStringList list;
    for (const QString& f : folders) {
        const QString clean = QDir::cleanPath(QDir::fromNativeSeparators(f.trimmed()));
        if (clean.isEmpty() || clean == QLatin1String("."))
            continue;
        const bool seen = std::any_of(list.begin(), list.end(), [&](const QString& o) {
            return isSameOrInside(o, clean) && isSameOrInside(clean, o);
        });
        if (!seen)
            list << clean;
    }
    if (list == m_dlcFolders)
        return;
    m_dlcFolders = list;
    renderDlcFolders();
    measureDlcFolders();
}

void BuildImagePage::addDlcFolder()
{
    const QString start = m_dlcFolders.isEmpty() ? QString() : QFileInfo(m_dlcFolders.last()).absolutePath();
    const QString d = QFileDialog::getExistingDirectory(window(), FW_TR("Choose a DLC's folder (it holds sce_sys/param.json)"), start);
    if (d.isEmpty())
        return;
    setDlcFolders(m_dlcFolders + QStringList{d});
}

void BuildImagePage::renderDlcFolders()
{
    while (QLayoutItem* item = m_dlcRowsLayout->takeAt(0)) {
        if (QWidget* w = item->widget())
            w->deleteLater();
        delete item;
    }
    for (const QString& f : std::as_const(m_dlcFolders)) {
        auto* row = new QWidget(m_dlcRows);
        auto* h = hbox(row, space::sm);
        auto* path = new ElideLabel(nativePath(f), Qt::ElideMiddle, row);
        path->setFont(font::monoSmall());
        keepLeftToRight(path);
        setTextColor(path, color::fg_1);
        h->addWidget(path, 1);
        auto* remove = new IconButton(QStringLiteral("close"), FW_TR("Remove this DLC folder"), IconButton::Size::Small, row);
        connect(remove, &QToolButton::clicked, this, [this, f] {
            QStringList rest = m_dlcFolders;
            rest.removeAll(f);
            setDlcFolders(rest);
        });
        h->addWidget(remove);
        m_dlcRowsLayout->addWidget(row);
    }
    m_dlcRows->setVisible(!m_dlcFolders.isEmpty());
}

void BuildImagePage::measureDlcFolders()
{
    const quint64 gen = ++m_dlcGen;
    m_dlcBytes = 0;
    if (m_dlcFolders.isEmpty()) {
        checkSpace();
        return;
    }
    QPointer<BuildImagePage> self(this);
    const QStringList folders = m_dlcFolders;
    (void)QtConcurrent::run([self, folders, gen] {
        qint64 total = 0;
        for (const QString& f : folders) {
            QDirIterator it(f, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
            while (it.hasNext()) {
                it.next();
                total += it.fileInfo().size();
            }
        }
        QMetaObject::invokeMethod(qApp, [self, gen, total] {
            if (!self || gen != self->m_dlcGen)
                return; // the list changed meanwhile
            self->m_dlcBytes = total;
            self->checkSpace();
        }, Qt::QueuedConnection);
    });
}

// What the form knows to be missing without reading anything, in the words
// validateForm() uses: the tooltip of the two start buttons.
void BuildImagePage::updateStartHint()
{
    // A backport update needs no game folder (the base package is unpacked).
    const bool backportType = m_packageType && isFpkg() && packageTypeKind() == PackageType::Backport;
    if (!m_sourcePath.isEmpty() || backportType)
        setStartHint({});
    else
        setStartHint(isFpkg() ? FW_TR("Choose the source first.") : FW_TR("Choose the game dump first."));
}

void BuildImagePage::browseBackport(PathField* f, const QString& label)
{
    QMenu menu(this);
    menu.addAction(icon(QStringLiteral("folder"), color::fg_2), FW_TR("Choose a folder\u2026"), this, [this, f, label] {
        const QString d = QFileDialog::getExistingDirectory(window(), FW_TR("%1 backport files (game-root layout)").arg(label),
                                                            f->path());
        if (!d.isEmpty())
            f->setPath(QDir::toNativeSeparators(d));
    });
    // GitHub #102: backports are shared as 7z or RAR as well as ZIP.
    menu.addAction(icon(QStringLiteral("archive"), color::fg_2), FW_TR("Choose a backport archive (.zip, .7z, .rar)\u2026"), this,
                   [this, f, label] {
        const QString z = QFileDialog::getOpenFileName(window(), FW_TR("%1 backport archive").arg(label), f->path(),
                                                       FW_TR("Backport archive") + QStringLiteral(" (*.zip *.7z *.rar)"));
        if (!z.isEmpty())
            f->setPath(QDir::toNativeSeparators(z));
    });
    menu.exec(menuAnchor(f->browseButton()));
}

void BuildImagePage::inspectBase()
{
    if (packageTypeKind() != PackageType::Backport) {
        m_baseInfo->hide();
        return;
    }
    const QString base = m_basePackage->path().trimmed();
    const quint64 gen = ++m_baseGen;
    m_inspectedBase = base;
    m_baseTitleId.clear();
    if (m_baseCancel)
        m_baseCancel->cancel();
    m_baseCancel = std::make_shared<CancellationSource>();
    if (base.isEmpty() || !QFileInfo(base).isFile()) {
        m_baseInfo->hide();
        // The version counted up from a base package goes with that package.
        if (!m_autoVersion.isEmpty() && m_version->text().trimmed() == m_autoVersion)
            m_version->setText(m_summary.exists ? m_summary.version : QString());
        m_autoVersion.clear();
        renderFileName();
        return;
    }
    m_baseInfo->set(FW_TR("Reading the base package\u2026"), Tone::Neutral);
    m_baseInfo->show();
    auto* watcher = new QFutureWatcher<Result<fpkg::PackageIdentity>>(this);
    connect(watcher, &QFutureWatcher<Result<fpkg::PackageIdentity>>::finished, this, [this, watcher, gen] {
        watcher->deleteLater();
        if (gen != m_baseGen)
            return;
        const auto r = watcher->result();
        if (!r.ok()) {
            m_baseInfo->set(r.error().message, Tone::Err);
        } else if (r->kind != fpkg::PackageKind::Ps5) {
            m_baseInfo->set(FW_TR("Not a full PS5 package (kind %1).").arg(fpkg::packageKindName(r->kind)), Tone::Err);
        } else if (!r->hasParam) {
            m_baseInfo->set(FW_TR("The base package has no readable param.json; it may be a retail (encrypted) package."), Tone::Err);
        } else {
            m_baseTitleId = r->titleId;
            m_baseInfo->set(QStringLiteral("%1 [%2] %3").arg(r->title, r->titleId, r->version), Tone::Ok);
            const QString current = m_version->text().trimmed();
            if (current.isEmpty() || current == m_autoVersion || current == r->version || current == m_summary.version) {
                m_autoVersion = fpkg::nextBackportVersion(r->version);
                m_version->setText(m_autoVersion);
            }
        }
        renderFileName();
    });
    const CancellationToken token = m_baseCancel->token();
    watcher->setFuture(QtConcurrent::run([base, token] { return fpkg::inspectPackage(base, token); }));
}

void BuildImagePage::pickFromDlcEmu()
{
    QString game = m_summary.exists && QFileInfo(m_summary.folder).isDir() ? m_summary.folder : QString();
    if (game.isEmpty() || !QFile::exists(QDir(game).filePath(QStringLiteral("dlc_emu.ini"))))
        game = QFileDialog::getExistingDirectory(window(), FW_TR("Choose the game folder that holds dlc_emu.ini"));
    if (game.isEmpty())
        return;
    const auto candidates = fpkg::addonsFromDlcEmu(game);
    if (candidates.empty()) {
        Sheet::message(window(), FW_TR("No add-ons found"),
                       FW_TR("%1 has no dlc_emu.ini entries with a content ID.").arg(Sheet::monoSpan(nativePath(game))), Sheet::Icon::Info);
        return;
    }
    auto* s = new Sheet(window(), FW_TR("Add-ons in dlc_emu.ini"), Sheet::Icon::None, size::dialogWide);
    auto* combo = dropdown(s);
    for (const auto& c : candidates)
        combo->addItem(QStringLiteral("%1 \u00b7 %2%3")
                           .arg(c.contentId, c.payloadFolder.isEmpty() ? FW_TR("no local payload folder") : nativePath(c.payloadFolder),
                                c.supported ? QString() : QStringLiteral(" \u00b7 ") + c.reason),
                       int(&c - &candidates[0]));
    combo->setMinimumWidth(520);
    s->body()->addWidget(field(FW_TR("Add-on"), combo, FW_TR("Only entries with a payload folder and a supported volume type can be packaged."), s));
    s->addButton(FW_TR("Cancel"), Sheet::Role::Safe);
    s->addButton(FW_TR("Use this add-on"), Sheet::Role::Primary);
    if (s->exec() != 1)
        return;
    const auto& c = candidates[size_t(combo->currentData().toInt())];
    m_entitlementKey->setText(c.entitlementKey);
    if (!c.payloadFolder.isEmpty()) {
        setSource(c.payloadFolder);
        // The payload folder's own summary arrives later; the chosen entry's ID stays.
        m_addonIdFor = m_sourcePath;
        m_addonId = c.contentId;
    }
    m_contentId->setText(c.contentId);
    if (!c.supported)
        showFormError(FW_TR("This add-on cannot be packaged"), c.reason);
}

QString BuildImagePage::expectedPackagePath() const
{
    if (packageTypeKind() == PackageType::Backport) {
        if (m_baseTitleId.isEmpty() || !hasBackports())
            return {};
        const QString tag = m_backport4->path().trimmed().isEmpty() ? QStringLiteral("5xxplus") : QStringLiteral("4xx");
        const QString name = fpkg::backportPackageName(m_baseTitleId, tag);
        const QString dir = outputFolder();
        return dir.isEmpty() ? name : QDir(dir).filePath(name);
    }
    const QString cid = m_contentId->text().trimmed();
    const auto ver = fpkg::ContentVersion::parse(m_version->text().trimmed().isEmpty() ? QStringLiteral("01.000.000") : m_version->text().trimmed());
    if (!fpkg::isValidContentId(cid) || !ver)
        return {};
    const QString stem = fpkg::packageStem(cid, *ver);
    const QString name = m_packageType->currentValue().toString() == QLatin1String("update") ? fpkg::updatePackageName(stem) : fpkg::fullPackageName(stem);
    const QString dir = outputFolder();
    return dir.isEmpty() ? name : QDir(dir).filePath(name);
}

void BuildImagePage::applyLiveCpuLimit()
{
    const int cores = m_liveCores->currentData().toInt();
    int applied = 0;
    for (const auto& rec : m_ctx.queue().records())
        if (rec.state == JobState::Running && isPackageBuildKind(rec.kind)) {
            fpkg::setLiveCpuLimit(rec.id, cores);
            ++applied;
        }
    m_liveNote->setText(applied > 0 ? (applied == 1 ? FW_TR("Applied to %1 running package job.") : FW_TR("Applied to %1 running package jobs.")).arg(applied)
                                    : FW_TR("Lower it any time, even while packing."));
}

// ---- output -----------------------------------------------------------------------

QString BuildImagePage::outputFolder() const
{
    if (!m_output->path().isEmpty())
        return m_output->path();
    const QString def = m_ctx.settings().value(general::keys::kDefaultOutputDir).toString();
    if (isFpkg() && packageTypeKind() == PackageType::Backport && QFileInfo(m_basePackage->path().trimmed()).isFile())
        return QFileInfo(m_basePackage->path().trimmed()).absolutePath();
    if (isFpkg())
        return m_summary.exists ? fpkg::defaultOutputFolder(m_summary.folder, def) : def;
    if (!def.isEmpty())
        return def;
    return m_summary.exists ? QFileInfo(m_summary.folder).absolutePath() : QString();
}

void BuildImagePage::setOutputFolder(const QString& dir) { m_output->setPath(dir); }

void BuildImagePage::setFileStem(const QString& stem)
{
    m_fileName->setText(stem);
    emit m_fileName->textEdited(stem);
}

QString BuildImagePage::fileName() const
{
    if (isFpkg())
        return QFileInfo(expectedPackagePath()).fileName();
    const QString stem = m_fileName->text().trimmed();
    if (stem.isEmpty())
        return {};
    return isZstdFolder() ? stem : stem + jobs::outputExtension(format());
}

void BuildImagePage::renderFileName()
{
    const QString ext = isZstdFolder() ? QString() : jobs::outputExtension(format());
    m_fileExt->setText(ext);
    if (isFpkg()) {
        QString name = QFileInfo(expectedPackagePath()).fileName();
        if (packageTypeKind() == PackageType::Backport && !m_backport4->path().trimmed().isEmpty()
            && !m_backport5->path().trimmed().isEmpty() && !name.isEmpty())
            name += QStringLiteral(" + %1").arg(fpkg::backportPackageName(m_baseTitleId, QStringLiteral("5xxplus")));
        m_fileName->setText(name);
        m_fileName->setPlaceholderText(packageTypeKind() == PackageType::Backport
                                           ? QStringLiteral("<TITLEID>-backport-4xx.pkg / -5xxplus.pkg")
                                           : FW_TR("Named from the content ID"));
        m_fileName->setCursorPosition(0);
        setInputError(m_fileName, false);
        return;
    }
    m_fileName->setPlaceholderText(m_summary.exists ? QString() : FW_TR("From the game's title and version"));
    if (m_nameEdited) {
        // The FPKG tile shows its package name in this field; back on another
        // tile the name the user typed returns.
        if (m_fileName->text() != m_userStem) {
            m_fileName->setText(m_userStem);
            const QString stem = m_userStem.trimmed();
            setInputError(m_fileName, !stem.isEmpty() && !gameinfo::folderNameProblem(stem + ext).isEmpty());
        }
        m_resetName->show();
        return;
    }
    m_resetName->hide();
    setInputError(m_fileName, false);
    if (!m_summary.exists || (sourceKind() != QLatin1String("folder") && sourceKind() != QLatin1String("zip"))) {
        m_fileName->clear();
        return;
    }
    const auto& st = m_ctx.settings();
    const auto preset = gameinfo::imageNamePresetFromKey(st.value(gameinfo::keys::kNamePreset).toString())
                            .value_or(gameinfo::ImageNamePreset::TitleIdTitleVersion);
    gameinfo::ImageNameFields f;
    f.titleId = m_summary.titleId;
    f.title = m_summary.title == QFileInfo(m_summary.folder).fileName() && !m_summary.isGame ? QString() : m_summary.title;
    f.version = m_summary.version;
    const QString fwOverride = st.value(gameinfo::keys::kFirmwareOverride).toString();
    f.firmware = fwOverride.isEmpty() || fwOverride == QLatin1String("auto") ? gameinfo::firmwareMajor(m_summary.requiredFw) : fwOverride;
    f.sdk = m_summary.sdk;
    f.type = typeLabel(tile());
    f.folderName = sourceKind() == QLatin1String("zip") ? sourceStem(QFileInfo(m_summary.folder)) : QFileInfo(m_summary.folder).fileName();
    QString name = gameinfo::renderImageName(preset, st.value(gameinfo::keys::kNameTemplate).toString(), f);
    // A packed folder next to the dump under the dump's own name would be the dump itself.
    if (isZstdFolder() && sourceKind() == QLatin1String("folder") && !name.isEmpty()
        && QString::compare(QDir::cleanPath(QDir(outputFolder()).filePath(name)),
                            QDir::cleanPath(QFileInfo(m_summary.folder).absoluteFilePath()), Qt::CaseInsensitive) == 0)
        name += QStringLiteral(" (zstd)");
    m_fileName->setText(name);
    m_fileName->setCursorPosition(0);
}

qint64 BuildImagePage::neededBytes() const
{
    if (m_summary.bytes <= 0)
        return 0;
    // Backport updates hold only the backport files; the job checks its own space.
    if (isFpkg() && packageTypeKind() == PackageType::Backport)
        return 0;
    const QString f = format();
    if (f == kFormatFpkg && includesDlc())
        return m_summary.bytes + m_dlcBytes; // the DLC folders go into the package too (#95)
    if (f == jobs::kFormatFfpfsc || f == kFormatFpkg || f == kFormatZstdFolder)
        return m_summary.bytes; // compressed: never more than the source
    qint64 need = qint64(double(m_summary.bytes) * 1.006) + 64LL * 1024 * 1024;
    if (f == jobs::kFormatExfat || f == jobs::kFormatZstdImage) {
        // The two exFAT settings that set the size: a fixed image size, or
        // fixed free space on top of an automatically sized image. (A ZSTD
        // image is usually smaller; its packs are only known once made.)
        if (const JobOptionsPanel* panel = optionsPanel(f)) {
            const double fixedGiB = panel->effectiveValue(exfat::keys::kImageSizeGiB).toDouble();
            if (fixedGiB > 0)
                return qint64(fixedGiB * 1024.0 * 1024.0 * 1024.0);
            if (panel->effectiveValue(exfat::keys::kSpareSpace).toString() == QLatin1String("fixed"))
                need += std::max<qint64>(0, panel->effectiveValue(exfat::keys::kSpareSpaceMiB).toLongLong()) * 1024 * 1024;
        }
    }
    return need;
}

qint64 BuildImagePage::largestOutputFileBytes() const
{
    // An image or a package is one file. A packed folder's pack volumes stay
    // below 4 GiB by design and which files stay loose is only known once the
    // job has scanned the game, so the page holds no single-file limit against
    // the drive (it would refuse FAT32 drives the job itself accepts).
    return isZstdFolder() ? 0 : neededBytes();
}

void BuildImagePage::updateOutput()
{
    renderFileName(); // a name the user typed stays; only the extension follows the format
    QString placeholder;
    const QString def = m_ctx.settings().value(general::keys::kDefaultOutputDir).toString();
    if (isFpkg())
        placeholder = m_summary.exists ? nativePath(fpkg::defaultOutputFolder(m_summary.folder, def))
                                       : (def.isEmpty() ? FW_TR("Next to the source, in a \u2026-pkg folder") : nativePath(def));
    else
        placeholder = def.isEmpty() ? FW_TR("Next to the source folder") : nativePath(def);
    m_output->setPlaceholder(placeholder);
    checkSpace();
}

void BuildImagePage::checkSpace()
{
    QString folder = outputFolder();
    m_spaceBar->hide();
    m_spaceOk = true;
    m_spaceProblem.clear();
    m_spaceState = SpaceCheck::Checking;
    if (m_demo) {
        nextSpaceGen(); // drop results of checks still running
        m_spaceState = SpaceCheck::Ok;
        m_spaceRow->set(isFpkg() && packageTypeKind() == PackageType::Backport ? QStringLiteral("412 GB free on D:.")
                        : isFpkg() ? QStringLiteral("412 GB free on D:. The package needs up to 31.6 GB.")
                        : isZstdFolder() ? QStringLiteral("412 GB free on D:. The packed folder needs up to 31.6 GB.")
                                         : QStringLiteral("412 GB free on D:. This image needs about 31.8 GB."), Tone::Ok);
        if (m_freeSpace)
            m_freeSpace->setText(QStringLiteral("412 GB"));
        return;
    }
    if (folder.isEmpty()) {
        m_spaceState = SpaceCheck::Unknown;
        m_spaceRow->clear();
        if (m_freeSpace)
            m_freeSpace->setText(QStringLiteral("\u2014"));
        return;
    }
    startSpaceProbe(folder, nextSpaceGen());
}

quint64 BuildImagePage::nextSpaceGen()
{
    m_spaceLatest->store(++m_spaceGen);
    return m_spaceGen;
}

// Asks the drive of `folder` on a probe thread; the answer is applied when it
// is still the newest (gen), and a probe superseded before it started never
// touches the drive.
void BuildImagePage::startSpaceProbe(const QString& folder, quint64 gen)
{
    const qint64 needed = neededBytes();
    const qint64 largest = largestOutputFileBytes();
    const bool pkg = isFpkg();
    QPointer<BuildImagePage> self(this);
    runDriveProbe(driveRootOf(folder), [self, latest = m_spaceLatest, folder, needed, largest, gen, pkg] {
        if (latest->load() != gen)
            return;
        const SpaceProbe p = probeOutputFolder(folder, largest);
        // The page is only touched on the UI thread, where the pointer is tested.
        postToUi([self, p, folder, needed, gen, pkg] {
            if (self && gen == self->m_spaceGen)
                self->applySpaceCheck(p.space, p.volume, folder, needed, pkg, p.exists);
        });
    });
}

void BuildImagePage::setSpaceProbeHookForTests(std::function<void(const QString&)> hook)
{
    std::lock_guard lock(g_spaceHookMutex);
    spaceProbeHook() = std::move(hook);
}

// The same check as checkSpace(), waited for (A16): the drive is asked on a
// worker and the page waits at most m_spaceWaitMs for the answer in a local
// event loop that takes no user input, so a NAS that went to sleep or a USB
// drive that spins up never freezes the window. Without an answer the state
// is NoAnswer; a late answer still updates the row, as checkSpace()'s does.
// The verdict is the page's state after the wait, not whether this probe
// answered: a check that began meanwhile (a settings change) supersedes it,
// and then only that check's answer counts.
void BuildImagePage::checkSpaceNow()
{
    const QString folder = outputFolder();
    m_spaceTimer->stop(); // this check is the one the typing pause would start
    const quint64 gen = nextSpaceGen(); // an answer still on its way is superseded by this one
    m_spaceBar->hide();
    m_spaceOk = true;
    m_spaceProblem.clear();
    m_spaceState = SpaceCheck::Checking;
    QEventLoop loop;
    QPointer<BuildImagePage> self(this);
    m_spaceWait = &loop;
    startSpaceProbe(folder, gen);
    QTimer::singleShot(std::max(0, m_spaceWaitMs), &loop, &QEventLoop::quit);
    loop.exec(QEventLoop::ExcludeUserInputEvents);
    if (!self)
        return;
    m_spaceWait = nullptr;
    if (m_spaceState != SpaceCheck::Checking)
        return;
    m_spaceState = SpaceCheck::NoAnswer;
    m_spaceRow->set(FW_TR("The output drive does not answer."), Tone::Warn);
}

void BuildImagePage::applySpaceCheck(const Result<DiskSpace>& ds, const Result<QStringList>& vol, const QString& folder, qint64 needed, bool pkg, bool exists)
{
    Q_UNUSED(folder);
    if (m_spaceWait) // checkSpaceNow() waits for the newest answer: this is it
        m_spaceWait->quit();
    m_spaceChecked.start();
    m_output->setError({});
    if (!ds.ok()) {
        m_spaceState = SpaceCheck::Unavailable;
        m_spaceRow->set(FW_TR("The output drive is not available."), Tone::Warn);
        if (m_freeSpace)
            m_freeSpace->setText(QStringLiteral("\u2014"));
        return;
    }
    if (m_freeSpace)
        m_freeSpace->setText(formatBytes(ds->available));
    // From the answer itself: the folder may not exist yet, and this is the UI thread.
    const QString drive = driveName(ds->rootPath);
    if (!vol.ok()) {
        m_spaceState = SpaceCheck::Insufficient;
        m_spaceOk = false;
        m_spaceProblem = vol.error().message;
        m_output->setError(vol.error().message);
        m_spaceRow->clear();
        return;
    }
    const qint64 reserve = general::freeSpaceMarginBytes(m_ctx.settings().snapshot());
    if (needed > 0 && ds->available < needed + reserve) {
        showSpaceError(needed, ds->available, drive, reserve);
        return;
    }
    QString text = FW_TR("%1 free on %2.").arg(formatBytes(ds->available), drive);
    if (needed > 0)
        text += u' ' + (pkg ? FW_TR("The package needs up to %1.") : isZstdFolder() ? FW_TR("The packed folder needs up to %1.")
                                                                                   : FW_TR("This image needs about %1."))
                           .arg(formatBytes(needed));
    if (!exists)
        text += u' ' + FW_TR("The folder is created when the build starts.");
    Tone tone = Tone::Ok;
    if (!vol->isEmpty()) {
        text += u' ' + vol->join(u' ');
        tone = Tone::Warn;
    }
    m_spaceState = tone == Tone::Warn ? SpaceCheck::Warn : SpaceCheck::Ok;
    m_spaceRow->set(text, tone);
}

void BuildImagePage::showSpaceError(qint64 needed, qint64 freeBytes, const QString& drive, qint64 reserve)
{
    reserve = std::max<qint64>(0, reserve);
    const bool pkg = isFpkg(), packedFolder = !pkg && isZstdFolder();
    const QString toFree = formatBytes(std::max<qint64>(0, needed + reserve - freeBytes));
    m_spaceState = SpaceCheck::Insufficient;
    m_spaceOk = false;
    m_spaceProblem = FW_TR("Not enough space on %1.").arg(drive);
    m_spaceRow->clear();
    m_output->setError(FW_TR("Not enough space"));
    m_spaceBar->setTone(Tone::Err);
    m_spaceBar->setTitle(FW_TR("Not enough space on %1").arg(drive));
    // The refusal counts the free-space reserve, so the message does too.
    m_spaceBar->setMessage(reserve > 0
                               ? (pkg ? FW_TR("This package needs %1 plus the %2 free-space reserve; %3 is free. Free %4 or choose another output folder.")
                                  : packedFolder ? FW_TR("This packed folder needs %1 plus the %2 free-space reserve; %3 is free. Free %4 or choose another output folder.")
                                                 : FW_TR("This image needs %1 plus the %2 free-space reserve; %3 is free. Free %4 or choose another output folder."))
                                     .arg(formatBytes(needed), formatBytes(reserve), formatBytes(freeBytes), toFree)
                               : (pkg ? FW_TR("This package needs %1; %2 is free. Free %3 or choose another output folder.")
                                  : packedFolder ? FW_TR("This packed folder needs %1; %2 is free. Free %3 or choose another output folder.")
                                                 : FW_TR("This image needs %1; %2 is free. Free %3 or choose another output folder."))
                                     .arg(formatBytes(needed), formatBytes(freeBytes), toFree));
    m_spaceBar->clearLinks();
    // Suggest the volume with the most free space.
    QStorageInfo best;
    for (const QStorageInfo& si : QStorageInfo::mountedVolumes()) {
        if (!si.isValid() || !si.isReady() || si.isReadOnly() || si.bytesAvailable() < needed + reserve)
            continue;
        if (!best.isValid() || si.bytesAvailable() > best.bytesAvailable())
            best = si;
    }
    if (best.isValid()) {
        const QString root = best.rootPath();
        auto* l = m_spaceBar->addLink(FW_TR("Choose %1 (%2 free)").arg(driveLabel(root), formatBytes(best.bytesAvailable())));
        connect(l, &Link::activated, this, [this, root] { m_output->setPath(QDir(root).filePath(QStringLiteral("Images"))); });
    }
    auto* s = m_spaceBar->addLink(FW_TR("Open Storage settings"));
    connect(s, &Link::activated, this, [this] {
        emit navigateRequested({QStringLiteral("settings"), {{QStringLiteral("section"), QStringLiteral("Storage")}}});
    });
    m_spaceBar->show();
}

bool BuildImagePage::buildsBasePackage() const
{
    if (!isFpkg() || !hasBackports())
        return false;
    const PackageType t = packageTypeKind();
    return t == PackageType::App
        || (t == PackageType::Backport && !m_sourcePath.isEmpty() && m_basePackage->path().trimmed().isEmpty());
}

// ---- validation and submit ----------------------------------------------------------------

QString BuildImagePage::validateForm()
{
    const FormatOptions* fo = current();
    const bool backportType = isFpkg() && packageTypeKind() == PackageType::Backport;
    if (backportType && m_sourcePath.isEmpty()) {
        // The game folder is optional: without it the base package is unpacked.
        if (m_basePackage->path().trimmed().isEmpty() || !QFileInfo(m_basePackage->path().trimmed()).isFile())
            return FW_TR("Choose the base package (.pkg).");
        if (!hasBackports())
            return FW_TR("Choose at least one backport (a folder or a ZIP): 4.xx or 5.xx+.");
        static const QRegularExpression ver(QStringLiteral("^\\d{2}\\.\\d{3}\\.\\d{3}$"));
        const QString v = m_version->text().trimmed();
        if (!v.isEmpty() && !ver.match(v).hasMatch())
            return FW_TR("The version must be NN.NNN.NNN, for example 01.000.001.");
        return fo && fo->panel->hasErrors() ? fo->panel->errorMessages().join(u' ') : QString();
    }
    if (m_sourcePath.isEmpty())
        return isFpkg() ? FW_TR("Choose the source first.") : FW_TR("Choose the game dump first.");
    if (m_reader->isBusy())
        return FW_TR("The source is still being read. Try again in a moment.");
    if (!m_summary.exists)
        return FW_TR("The source does not exist.");
    const QString kind = sourceKind();
    if (!isFpkg()) {
        if (kind == QLatin1String("zip")) {
            if (!m_summary.error.isEmpty())
                return m_summary.error;
            if (!m_summary.isGame)
                return FW_TR("This archive holds no game (no eboot.bin or sce_sys/param.json).");
        } else if (kind != QLatin1String("folder"))
            return isZstdFolder() ? FW_TR("A packed folder is made from a game folder or an archived dump. Choose the dump, or choose FPKG to package this file.")
                                  : FW_TR("exFAT, FFPKG and PFS images are built from a game folder or an archived dump. Choose the dump, or choose FPKG to package this file.");
        if (kind == QLatin1String("folder") && !m_summary.isGame)
            return m_summary.gameRoots.size() > 1 ? FW_TR("This folder holds several games. Choose one of them.")
                                                  : FW_TR("The source folder is not a game dump: it has neither sce_sys\\param.json nor eboot.bin.");
        const QString stem = m_fileName->text().trimmed();
        if (stem.isEmpty())
            return isZstdFolder() ? FW_TR("Enter a folder name.") : FW_TR("Enter a file name.");
        if (const QString why = gameinfo::folderNameProblem(fileName()); !why.isEmpty()) {
            setInputError(m_fileName, true);
            return (isZstdFolder() ? FW_TR("The folder name cannot be used: %1") : FW_TR("The file name cannot be used: %1")).arg(why);
        }
        if (isZstdFolder()) {
            // The job refuses these too; here the message comes before anything is queued.
            const QString out = QDir::cleanPath(QFileInfo(QDir(outputFolder()).filePath(stem)).absoluteFilePath());
            const QString src = QDir::cleanPath(QFileInfo(m_summary.folder).absoluteFilePath());
            if (kind == QLatin1String("folder") && (isSameOrInside(out, src) || isSameOrInside(src, out)))
                return FW_TR("The packed folder cannot be the game folder itself, inside it or above it. Change the folder name or the output folder.");
            if (QFileInfo::exists(out)
                && (!QFileInfo(out).isDir() || !QDir(out).isEmpty(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System)))
                return FW_TR("%1 already exists. Choose another folder name.").arg(nativePath(out));
        }
    } else {
        // An archived dump is unpacked into the job's temporary folder first (#37).
        if (kind == QLatin1String("zip")) {
            if (!m_summary.error.isEmpty())
                return m_summary.error;
            if (!m_summary.isGame)
                return FW_TR("This archive holds no game (no eboot.bin or sce_sys/param.json).");
            if (packageTypeKind() == PackageType::Addon)
                return FW_TR("An add-on is made from its own folder (addcont0…). Unpack the archive first.");
        }
        if (kind == QLatin1String("folder") && !m_summary.isGame)
            return m_summary.gameRoots.size() > 1 ? FW_TR("This folder holds several games. Choose one of them.")
                                                  : FW_TR("The folder is not a game dump: it has neither sce_sys\\param.json nor eboot.bin.");
        const PackageType ptype = packageTypeKind();
        // The engine's own rule (what the package name is made with). A backport
        // update takes its ID from the base package: the field is hidden then.
        const QString c = m_contentId->text().trimmed();
        const bool badId = ptype != PackageType::Backport && !c.isEmpty() && !fpkg::isValidContentId(c);
        setInputError(m_contentId, badId);
        if (badId)
            return m_contentId->isReadOnly()
                       ? FW_TR("The Content ID in the game's sce_sys/param.json must look like UP9000-PPSA01325_00-GHOSTOFYOTEI0000 "
                                        "(36 characters). Correct it there.")
                       : FW_TR("The Content ID must look like UP9000-PPSA01325_00-GHOSTOFYOTEI0000 (36 characters).");
        static const QRegularExpression ver(QStringLiteral("^\\d{2}\\.\\d{3}\\.\\d{3}$"));
        const QString v = m_version->text().trimmed();
        setInputError(m_version, !v.isEmpty() && !ver.match(v).hasMatch());
        if (!v.isEmpty() && !ver.match(v).hasMatch())
            return FW_TR("The version must be NN.NNN.NNN, for example 01.000.000.");
        if (ptype == PackageType::Update) {
            const QString base = m_basePackage->path().trimmed();
            if (base.isEmpty())
                return FW_TR("An update needs the base package that is installed on the console.");
            if (!QFileInfo(base).isFile())
                return FW_TR("The base package does not exist. Choose the .pkg that is installed on the console.");
        }
        if (ptype == PackageType::Backport) {
            if (kind != QLatin1String("folder"))
                return FW_TR("The game for a backport update is a game folder (or leave it empty to unpack the base package).");
            const QString base = m_basePackage->path().trimmed();
            if (!base.isEmpty() && !QFileInfo(base).isFile())
                return FW_TR("Choose the base package (.pkg).");
            if (!hasBackports())
                return FW_TR("Choose at least one backport (a folder or a ZIP): 4.xx or 5.xx+.");
            // No base package (GitHub #102: the game is a dump, there is none
            // yet): the job builds it from the game folder first, so the
            // game's own version is the one both packages are made for.
            if (base.isEmpty() && !v.isEmpty() && v != m_summary.version)
                return FW_TR("The base package is built from the game folder, so its version cannot be changed here. Clear the "
                             "version, or choose the base package (.pkg) you have.");
        }
        if (ptype == PackageType::App && !m_dlcFolders.isEmpty()) {
            if (kind == QLatin1String("gp5"))
                return FW_TR("DLC folders cannot be added to a .gp5 project, which is built as it is. Build from the game folder instead.");
            if (hasBackports())
                return FW_TR("DLC folders cannot be combined with backport updates yet. Build the package with its DLC first, then "
                             "the backports with the Backport type against it.");
        }
        if (ptype == PackageType::App && hasBackports()) {
            if (kind != QLatin1String("folder"))
                return FW_TR("Backport updates require a game folder source. GP5 sources and images cannot be combined "
                                      "with backport inputs.");
            // The fields are filled from the game's param.json; only a change is refused.
            if ((!c.isEmpty() && c != m_summary.contentId) || (!v.isEmpty() && v != m_summary.version)
                || (!m_title->text().trimmed().isEmpty() && m_title->text().trimmed() != m_summary.title))
                return FW_TR("Content ID, version and title changes cannot be combined with backport updates (the "
                                      "updates must match the game exactly). Clear them, or build the backports separately.");
        }
        if (ptype == PackageType::Addon) {
            static const QRegularExpression hex32(QStringLiteral("^[0-9A-Fa-f]{32}$"));
            setInputError(m_entitlementKey, !hex32.match(m_entitlementKey->text().trimmed()).hasMatch());
            if (!hex32.match(m_entitlementKey->text().trimmed()).hasMatch())
                return FW_TR("The entitlement key must be 32 hexadecimal characters.");
            if (c.isEmpty())
                return FW_TR("An add-on needs its Content ID.");
        }
    }
    // Never refuse, or start, on an old answer: ask the drive now when the last
    // answer was negative, is still on its way or is more than a few seconds old
    // (the user may have freed space or plugged the drive in since).
    const bool positive = m_spaceState == SpaceCheck::Ok || m_spaceState == SpaceCheck::Warn;
    if (!m_demo && !outputFolder().isEmpty()
        && (!positive || !m_spaceChecked.isValid() || m_spaceChecked.elapsed() > kSpaceVerdictMs))
        checkSpaceNow();
    if (m_spaceState == SpaceCheck::NoAnswer)
        return FW_TR("The output drive does not answer. Try again when it is ready, or choose another output folder.");
    if (m_spaceState == SpaceCheck::Unavailable)
        return FW_TR("The output drive is not available. Choose another output folder.");
    if (!m_spaceOk)
        return m_spaceProblem;
    if (fo && fo->panel->hasErrors())
        return fo->panel->errorMessages().join(u' ');
    return {};
}

Result<QString> BuildImagePage::submit(bool)
{
    const FormatOptions* fo = current();
    QVariantMap overrides = fo ? fo->panel->overrides() : QVariantMap();
    Result<QString> r = Error(ErrorCode::Internal, QStringLiteral("Nothing to build."));
    if (!isFpkg()) {
        QString out = m_output->path();
        if (out.isEmpty())
            out = outputFolder();
        QJsonObject extra{{QStringLiteral("title"), m_summary.title}, {QStringLiteral("titleId"), m_summary.titleId},
                          {QStringLiteral("version"), m_summary.version}, {QStringLiteral("sourceBytes"), m_summary.bytes}};
        if (isZstdFolder())
            r = jobs::submitPackFolder(m_ctx, m_summary.folder, QDir(out).filePath(fileName()), overrides, extra);
        else
            r = jobs::submitImageBuild(m_ctx, format(), m_summary.folder, out, fileName(), overrides, extra);
    } else {
        QJsonObject details;
        if (!m_contentId->text().trimmed().isEmpty())
            details.insert(QStringLiteral("contentId"), m_contentId->text().trimmed());
        if (!m_title->text().trimmed().isEmpty())
            details.insert(QStringLiteral("title"), m_title->text().trimmed());
        details.insert(QStringLiteral("titleAllLanguages"), m_titleAll->isChecked());
        if (!m_version->text().trimmed().isEmpty())
            details.insert(QStringLiteral("contentVersion"), m_version->text().trimmed());
        const QString type = m_packageType->currentValue().toString();
        const PackageType ptype = packageTypeKind();
        if (ptype == PackageType::Backport || (ptype == PackageType::App && hasBackports())) {
            QJsonObject p;
            const bool buildBase = buildsBasePackage();
            if (!buildBase)
                p.insert(QStringLiteral("package"), m_basePackage->path().trimmed());
            if (!m_sourcePath.isEmpty() && sourceKind() == QLatin1String("folder"))
                p.insert(QStringLiteral("game"), m_summary.folder);
            p.insert(QStringLiteral("backport4xx"), m_backport4->path().trimmed());
            p.insert(QStringLiteral("backport5xx"), m_backport5->path().trimmed());
            if (!buildBase)
                if (m_version->text().trimmed() != m_summary.version)
                    p.insert(QStringLiteral("version"), m_version->text().trimmed());
            if (!m_output->path().isEmpty())
                p.insert(QStringLiteral("output"), m_output->path());
            p.insert(QStringLiteral("buildBase"), buildBase);
            return jobs::submitFpkgBackport(m_ctx, p, overrides);
        }
        details.insert(QStringLiteral("packageType"), type);
        if (ptype == PackageType::App && !m_dlcFolders.isEmpty())
            details.insert(QStringLiteral("dlcFolders"), QJsonArray::fromStringList(m_dlcFolders));
        if (ptype == PackageType::Update)
            details.insert(QStringLiteral("basePackage"), m_basePackage->path().trimmed());
        if (ptype == PackageType::Addon) {
            details.insert(QStringLiteral("entitlementKey"), m_entitlementKey->text().trimmed());
            details.insert(QStringLiteral("volumeType"), m_volumeType->currentData().toString());
        }
        details.insert(QStringLiteral("sourceBytes"), m_summary.bytes);
        // An existing package with the expected name: ask now, since a queued job cannot.
        const QString expected = expectedPackagePath();
        if (!expected.isEmpty() && QFileInfo::exists(expected) && m_ctx.schema().contains(fpkg::keys::kOutputConflict)) {
            auto* s = new Sheet(window(), FW_TR("A package with this name exists"), Sheet::Icon::Warning);
            s->addText(FW_TR("%1 is already in the output folder. Keep both renames the existing file to \"name (1).pkg\"; overwrite sets it aside and restores it if the build fails.")
                           .arg(Sheet::monoSpan(nativePath(expected))));
            s->addButton(FW_TR("Cancel"), Sheet::Role::Safe);
            s->addButton(FW_TR("Keep both"), Sheet::Role::Primary);
            s->addButton(FW_TR("Overwrite"), Sheet::Role::Destructive);
            const int res = s->exec();
            if (res != 1 && res != 2)
                return Error(ErrorCode::Cancelled, QStringLiteral("Not started."));
            overrides.insert(fpkg::keys::kOutputConflict, res == 1 ? QStringLiteral("keepBoth") : QStringLiteral("overwrite"));
        }
        r = jobs::submitFpkgBuild(m_ctx, sourceKind(), m_summary.folder, m_output->path(), details, overrides);
    }
    return r;
}

// This page has its own switch in the Advanced section.
bool BuildImagePage::openOutputWhenDone() const { return m_openWhenDone && m_openWhenDone->isChecked(); }

QString BuildImagePage::statusContext() const
{
    // A game or a file to package; a folder or a ZIP without a game is nothing to report.
    if (!m_summary.exists || !m_summary.isGame)
        return {};
    const QString title = m_summary.title.isEmpty() ? QFileInfo(m_sourcePath).fileName() : m_summary.title;
    return QStringLiteral("%1 \u00b7 %2").arg(title, formatBytes(m_summary.bytes));
}

// ---- screenshots ------------------------------------------------------------------------

QStringList BuildImagePage::demoStates() const
{
    return {QStringLiteral("space-error"), QStringLiteral("format-exfat"), QStringLiteral("format-exfat-compressed"), QStringLiteral("format-ffpkg"), QStringLiteral("format-pfs"),
            QStringLiteral("format-fpkg"), QStringLiteral("format-zstd"), QStringLiteral("format-zstdimage"), QStringLiteral("advanced-exfat"), QStringLiteral("advanced-zstd"), QStringLiteral("advanced-zstdimage"), QStringLiteral("advanced-fpkg"), QStringLiteral("several-games"),
            QStringLiteral("fpkg-backport"), QStringLiteral("fpkg-dlc"), QStringLiteral("format-helper"), QStringLiteral("building"), QStringLiteral("built"), QStringLiteral("build-failed")};
}

namespace {

// The job monitor with a made-up FPKG build (screenshots): running at 63 %,
// finished and verified, or failed in the publisher. The Jobs dock counts it
// as the real one would be counted.
void applyMonitorDemo(JobFormPage& page, const QString& name)
{
    QStringList lines;
    const JobRecord rec = JobMonitor::demoRecord(name == QLatin1String("building") ? QStringLiteral("running")
                                                 : name == QLatin1String("built") ? QStringLiteral("done") : QStringLiteral("failed"),
                                                 &lines);
    page.showMonitor(rec.id);
    page.monitor()->setDemoRecord(rec, lines);
    page.dock()->setDemoRunning(rec);
}

} // namespace

void BuildImagePage::applyDemoState(const QString& name)
{
    if (name == QLatin1String("space-error")) {
        showSpaceError(48500000000LL, 34100000000LL, QStringLiteral("C:"));
        return;
    }
    if (name == QLatin1String("format-helper")) {
        openFormatHelper();
        return;
    }
    if (name == QLatin1String("building") || name == QLatin1String("built") || name == QLatin1String("build-failed")) {
        // The demo job is an FPKG build: the header says what the page builds.
        m_demo = true;
        setFormat(kFormatFpkg);
        applyMonitorDemo(*this, name);
        return;
    }
    m_demo = true;
    GameSummary s;
    s.folder = QStringLiteral("D:/PS5/Dumps/PPSA01342 Demon's Souls");
    s.title = QStringLiteral("Demon's Souls");
    s.titleId = QStringLiteral("PPSA01342");
    s.contentId = QStringLiteral("UP9000-PPSA01342_00-DEMONSSOULS00000");
    s.version = QStringLiteral("01.004.000");
    s.sdk = QStringLiteral("2.00");
    s.requiredFw = QStringLiteral("2.00");
    s.bytes = 31600000000LL;
    s.files = 18442;
    s.isGame = true;
    s.exists = true;
    QString fmt = jobs::kFormatExfat;
    if (name.endsWith(QLatin1String("zstdimage")))
        fmt = jobs::kFormatZstdImage;
    else if (name.endsWith(QLatin1String("ffpkg")))
        fmt = jobs::kFormatFfpkg;
    else if (name.endsWith(QLatin1String("pfs")))
        fmt = jobs::kFormatFfpfsc;
    else if (name.endsWith(QLatin1String("fpkg")))
        fmt = kFormatFpkg;
    else if (name.endsWith(QLatin1String("zstd")))
        fmt = kFormatZstdFolder;
    setFormat(fmt);
    if (name == QLatin1String("format-exfat-compressed")) {
        m_formats[0].panel->setOverride(ampr::keys::kZstdPack, true);
        m_demoCompressed = true;
    }
    if (name == QLatin1String("several-games")) {
        s.folder = QStringLiteral("D:/PS5/Dumps");
        s.title = QStringLiteral("Dumps");
        s.titleId.clear();
        s.version.clear();
        s.sdk.clear();
        s.isGame = false;
        s.bytes = 0;
        s.files = 0;
        s.gameRoots = {QStringLiteral("D:/PS5/Dumps/PPSA01342 Demon's Souls"), QStringLiteral("D:/PS5/Dumps/PPSA03016 Returnal"),
                       QStringLiteral("D:/PS5/Dumps/Spider-Man 2/PPSA03420-app")};
    }
    if (name == QLatin1String("fpkg-backport") || name == QLatin1String("fpkg-dlc"))
        fmt = kFormatFpkg;
    setFormat(fmt);
    m_sourcePath = s.folder;
    m_sourceKind = QStringLiteral("folder");
    onSummary(s);
    if (name == QLatin1String("fpkg-backport")) {
        m_packageType->setCurrentValue(QStringLiteral("backport"));
        m_basePackage->setPath(QStringLiteral("D:/PS5/Packages/UP9000-PPSA01342_00-DEMONSSOULS00000-A0104-V0104.pkg"));
        m_backport4->setPath(QStringLiteral("D:/Backports/FW 4xx PPSA01342 Demon's Souls (01.004.000) backport files.zip"));
        m_backport5->setPath(QStringLiteral("D:/Backports/FW 5xx+ PPSA01342 Demon's Souls (01.004.000) backport files.zip"));
        ++m_baseGen; // drop the inspection of the (missing) demo file
        m_baseTitleId = QStringLiteral("PPSA01342");
        m_baseInfo->set(QStringLiteral("Demon's Souls [PPSA01342] 01.004.000"), Tone::Ok);
        m_baseInfo->show();
        m_version->setText(QStringLiteral("01.004.001"));
        renderFileName();
        QTimer::singleShot(0, this, [this] {
            scrollArea()->verticalScrollBar()->setValue(m_packageCard->mapTo(scrollArea()->widget(), QPoint(0, 0)).y() - space::sm); // as far under the pinned header as the first card
        });
    }
    if (name == QLatin1String("fpkg-dlc")) {
        // "DLC to include" (GitHub #95) with two DLC folders.
        setDlcFolders({QStringLiteral("D:/PS5/DLC/PPSA01342 Demon's Souls - Digital Art Book"),
                       QStringLiteral("D:/PS5/DLC/PPSA01342 Demon's Souls - Soundtrack")});
        QTimer::singleShot(0, this, [this] {
            scrollArea()->verticalScrollBar()->setValue(m_packageCard->mapTo(scrollArea()->widget(), QPoint(0, 0)).y() - space::sm); // as far under the pinned header as the first card
        });
    }
    if (name.startsWith(QLatin1String("advanced-"))) {
        m_advanced->setExpanded(true);
        QTimer::singleShot(0, this, [this] {
            scrollArea()->verticalScrollBar()->setValue(m_advanced->mapTo(scrollArea()->widget(), QPoint(0, 0)).y() - space::sm); // as far under the pinned header as the first card
        });
    }
}

void BuildImagePage::clearDemoState()
{
    if (auto* s = qobject_cast<Sheet*>(m_helperSheet.data()))
        s->close(0);
    m_spaceBar->hide();
    m_output->setError({});
    m_spaceOk = true;
    m_spaceState = SpaceCheck::Unknown;
    if (m_demo) {
        m_demo = false;
        if (m_demoCompressed) {
            m_demoCompressed = false;
            m_formats[0].panel->clearOverrides();
        }
        m_advanced->setExpanded(false);
        setFormat(jobs::kFormatExfat);
        m_pfsKind->setCurrentValue(jobs::kFormatFfpfsc);
        m_backport4->setPath({});
        m_backport5->setPath({});
        m_basePackage->setPath({});
        m_version->clear();
        m_autoVersion.clear();
        m_baseTitleId.clear();
        m_packageType->setCurrentValue(QStringLiteral("app"));
        setDlcFolders({});
        setSource({});
        scrollArea()->verticalScrollBar()->setValue(0);
    }
    JobFormPage::clearDemoState();
}

} // namespace fw::pages
