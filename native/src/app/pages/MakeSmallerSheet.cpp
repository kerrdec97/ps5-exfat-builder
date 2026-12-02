#include "app/pages/MakeSmallerSheet.h"

#include "app/AppContext.h"
#include "app/services/JobSubmit.h"
#include "app/ui/Widgets.h"
#include "core/Cancellation.h"
#include "core/FileUtil.h"
#include "core/Paths.h"
#include "core/Tr.h"
#include "engines/general/Module.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QGridLayout>
#include <QJsonArray>
#include <QLabel>
#include <QPointer>
#include <QPushButton>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>

namespace fw::pages {

using namespace ui;
using namespace theme;

namespace {

QString formatLabel(const QString& format)
{
    if (format == u"exfat")
        return FW_TR("exFAT image (.exfat)");
    if (format == u"ffpkg")
        return FW_TR("FFPKG image (.ffpkg)");
    if (format == u"ffpfs")
        return FW_TR("FFPFS image (.ffpfs)");
    if (format == u"ffpfsc")
        return FW_TR("Compressed FFPFSC image (.ffpfsc)");
    return FW_TR("FPKG package (.pkg)");
}

// "D:" for "D:/", "/" stays.
QString driveName(const QString& root)
{
    QString d = QDir::toNativeSeparators(root);
    if (d.size() > 1 && (d.endsWith(u'\\') || d.endsWith(u'/')))
        d.chop(1);
    return d;
}

} // namespace

MakeSmallerSheet::MakeSmallerSheet(AppContext& ctx, QWidget* host, const QStringList& sources,
                                   const std::vector<integration::SmallerScan>& scans)
    : Sheet(host, FW_TR("Make smaller"), Icon::None, size::dialogWide), m_ctx(ctx), m_sources(sources),
      m_cancel(std::make_shared<CancellationSource>())
{
    setObjectName(QStringLiteral("make-smaller-sheet"));
    if (sources.size() == 1)
        setTitle(FW_TR("Make %1 smaller").arg(QFileInfo(sources.first()).fileName()));
    addText(FW_TR("The game is extracted, the languages you do not keep are removed, and the same kind of file is built again. "
                  "The source is not changed."));
    // The owner's call (2 Dec 2026): language removal is a beta, tested on a
    // few games only, so the sheet says so before anything else.
    m_betaNote = new MessageRow(this);
    m_betaNote->setObjectName(QStringLiteral("make-smaller-beta"));
    m_betaNote->set(FW_TR("Beta: removing languages is still being tested and has not been tried on every game and format. "
                          "Check that the smaller copy starts before you delete the original, and please report problems on GitHub."),
                    Tone::Warn);
    body()->addWidget(m_betaNote);
    if (sources.size() > 1)
        addPlainText(FW_TR("%1 items, each made smaller by itself.").arg(sources.size()));

    m_status = caption(FW_TR("Looking inside…"), this);
    m_status->setWordWrap(true);
    body()->addWidget(m_status);

    // Languages to keep.
    body()->addWidget(label(FW_TR("Languages to keep"), TextStyle::BodyStrong, color::fg_0, this));
    m_languages = new QWidget(this);
    m_languages->setAccessibleName(FW_TR("Languages to keep"));
    // Three columns: the sheet's height follows the rows exactly.
    auto* grid = new QGridLayout(m_languages);
    grid->setContentsMargins(0, 0, 0, 0);
    grid->setHorizontalSpacing(space::md);
    grid->setVerticalSpacing(space::xs);
    body()->addWidget(m_languages);
    m_languageNote = caption({}, this);
    m_languageNote->setWordWrap(true);
    body()->addWidget(m_languageNote);

    // A game folder's format.
    m_format = new QComboBox(this);
    for (const QString& f : {QStringLiteral("ffpfsc"), QStringLiteral("ffpkg"), QStringLiteral("exfat"), QStringLiteral("ffpfs"),
                             QStringLiteral("pkg")})
        m_format->addItem(formatLabel(f), f);
    m_format->setAccessibleName(FW_TR("Build game folders as"));
    m_formatRow = field(FW_TR("Build game folders as"), m_format, {}, this);
    body()->addWidget(m_formatRow);

    // Compression.
    m_level = new QComboBox(this);
    for (int l = 9; l >= 1; --l)
        m_level->addItem(l == 9 ? FW_TR("9 (maximum)") : QString::number(l), l);
    m_level->setAccessibleName(FW_TR("Compression level"));
    m_levelRow = field(FW_TR("Compression level"), m_level,
                       FW_TR("FFPFSC images and FPKG packages. 9 makes the smallest file and takes the longest."), this);
    body()->addWidget(m_levelRow);
    m_levelNote = caption({}, this);
    m_levelNote->setWordWrap(true);
    body()->addWidget(m_levelNote);

    // Where it goes.
    m_output = new PathField(PathField::Mode::Directory, this);
    m_output->setDialogTitle(FW_TR("Save the smaller copies in"));
    QString out = m_ctx.settings().value(general::keys::kDefaultOutputDir).toString();
    if (out.isEmpty() && !sources.isEmpty())
        out = QFileInfo(sources.first()).absolutePath();
    m_output->setPath(QDir::toNativeSeparators(out));
    body()->addWidget(field(FW_TR("Output folder"), m_output,
                            FW_TR("Each smaller copy keeps the name of its source; a package is named by the publishing tool."), this));

    auto* backupRow = new QWidget(this);
    auto* bh = hbox(backupRow, space::md);
    auto* bl = label(FW_TR("Keep a ZIP of the removed files next to it"), TextStyle::Body, color::fg_1, backupRow);
    bl->setWordWrap(true);
    m_backup = new Switch(backupRow);
    m_backup->setChecked(true);
    m_backup->setAccessibleName(FW_TR("Keep a ZIP of the removed files next to it"));
    m_backup->setToolTip(plainTip(FW_TR("Library › Languages › Restore puts them back into an extracted game.")));
    bh->addWidget(bl, 1);
    bh->addWidget(m_backup, 0, Qt::AlignVCenter);
    body()->addWidget(backupRow);

    m_estimate = label({}, TextStyle::Body, color::fg_1, this);
    m_estimate->setObjectName(QStringLiteral("make-smaller-estimate"));
    m_estimate->setWordWrap(true);
    body()->addWidget(m_estimate);
    m_packageNote = label({}, TextStyle::Body, color::warn_hi, this);
    m_packageNote->setWordWrap(true);
    m_packageNote->hide();
    body()->addWidget(m_packageNote);

    addButton(FW_TR("Cancel"), Role::Safe);
    m_start = addButton(FW_TR("Make smaller"), Role::Primary);
    m_start->setObjectName(QStringLiteral("make-smaller-start"));

    connect(m_level, &QComboBox::currentIndexChanged, this, [this](int) { refresh(); });
    connect(m_format, &QComboBox::currentIndexChanged, this, [this](int) { refresh(); });
    connect(m_output, &PathField::pathChanged, this, [this](const QString&) { refresh(); });
    connect(m_backup, &QAbstractButton::toggled, this, [this](bool) { refresh(); });

    if (!scans.empty() || sources.isEmpty()) {
        for (const auto& s : scans)
            onScanned(s.source, s);
        if (scans.empty())
            refresh();
        return;
    }
    // Looked into one after the other on a worker thread; no file is read.
    m_pending = int(sources.size());
    refresh();
    QPointer<MakeSmallerSheet> self(this);
    const CancellationToken token = m_cancel->token();
    for (const QString& source : sources)
        (void)QtConcurrent::run([self, source, token] {
            auto r = integration::scanForSmaller(source, token);
            QMetaObject::invokeMethod(qApp, [self, source, r] {
                if (self)
                    self->onScanned(source, r);
            });
        });
}

MakeSmallerSheet::~MakeSmallerSheet() { m_cancel->cancel(); }

void MakeSmallerSheet::showEvent(QShowEvent* e)
{
    Sheet::showEvent(e);
    // The sheet took its height before its labels were polished; measured
    // again once they are, it has no empty band around the title.
    QPointer<MakeSmallerSheet> self(this);
    QMetaObject::invokeMethod(this, [self] {
        if (self)
            self->refit();
    }, Qt::QueuedConnection);
}

void MakeSmallerSheet::onScanned(const QString& source, const Result<integration::SmallerScan>& result)
{
    if (m_pending > 0)
        --m_pending;
    if (result.ok()) {
        m_scans.push_back(result.value());
        // In the order the sources were given.
        std::stable_sort(m_scans.begin(), m_scans.end(), [this](const integration::SmallerScan& a, const integration::SmallerScan& b) {
            return m_sources.indexOf(a.source) < m_sources.indexOf(b.source);
        });
    } else if (!result.error().isCancelled()) {
        m_problems << FW_TR("%1: %2").arg(QFileInfo(source).fileName(), result.error().message);
    }
    rebuildLanguages();
    refresh();
    if (m_pending == 0)
        emit scanned();
}

void MakeSmallerSheet::rebuildLanguages()
{
    bool anyPackage = false;
    QMap<QString, qint64> bytes; // code -> bytes in every source
    for (const auto& s : m_scans) {
        anyPackage |= !s.contentKnown;
        for (const auto& [code, n] : s.bytesByCode())
            bytes[code] += n;
    }
    QStringList codes = bytes.keys();
    if (anyPackage)
        for (const QString& c : tools::knownLanguageCodes())
            if (!codes.contains(c))
                codes << c;
    // Sorted by name in the app's language.
    std::sort(codes.begin(), codes.end(), [](const QString& a, const QString& b) {
        return tools::languageName(a).localeAwareCompare(tools::languageName(b)) < 0;
    });
    // A new code starts ticked when it is English or the app's language;
    // when the games hold neither, every language starts ticked.
    const QString appCode = i18n::currentCode().section(u'-', 0, 0).toLower();
    const bool hasDefault = codes.contains(QStringLiteral("en")) || codes.contains(appCode);
    for (const QString& c : codes)
        if (!m_keep.contains(c))
            m_keep.insert(c, hasDefault ? (c == u"en" || c == appCode) : true);

    auto* lay = qobject_cast<QGridLayout*>(m_languages->layout());
    for (QCheckBox* b : m_boxes)
        b->deleteLater();
    m_boxes.clear();
    while (QLayoutItem* item = lay->takeAt(0))
        delete item;
    for (const QString& c : codes) {
        const QString name = tools::languageName(c);
        auto* box = new QCheckBox(bytes.contains(c) ? FW_TR("%1 · %2").arg(name, formatBytes(bytes.value(c))) : name, m_languages);
        box->setProperty("code", c);
        box->setChecked(m_keep.value(c));
        connect(box, &QCheckBox::toggled, this, [this, c](bool on) {
            m_keep[c] = on;
            refresh();
        });
        constexpr int kColumns = 3;
        // Equal columns of the sheet's width: a box never widens the sheet
        // (its whole text is in the tooltip when a long translation is cut).
        box->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        box->setToolTip(plainTip(box->text()));
        lay->setColumnStretch(int(m_boxes.size()) % kColumns, 1);
        const int i = int(m_boxes.size());
        lay->addWidget(box, i / kColumns, i % kColumns);
        m_boxes.push_back(box);
    }
    QStringList notes;
    if (anyPackage)
        notes << FW_TR("What a package holds is known once it is extracted: tick every language to keep.");
    if (!m_scans.empty() && bytes.isEmpty() && !anyPackage)
        notes << FW_TR("No separate language files were found. This game may keep all its languages in its main data files.");
    if (std::any_of(m_scans.begin(), m_scans.end(), [](const auto& s) { return s.packed; }))
        notes << FW_TR("Files in zstd or LZ4 packs stay as they are: their languages cannot be removed.");
    m_languageNote->setText(notes.join(u' '));
    m_languageNote->setVisible(!notes.isEmpty());
    refit();
}

QString MakeSmallerSheet::targetOf(const integration::SmallerScan& s) const
{
    return integration::smallerTargetFormat(s.source, s.format == u"folder" ? folderFormat() : QString());
}

void MakeSmallerSheet::refresh()
{
    QStringList status;
    if (m_pending > 0)
        status << FW_TR("Looking inside…");
    status << m_problems;
    m_status->setText(status.join(u'\n'));
    m_status->setVisible(!status.isEmpty());

    bool anyFolder = false, anyCompressed = false, anyPlain = false;
    for (const auto& s : m_scans) {
        anyFolder |= s.format == u"folder";
        (integration::smallerFormatCompresses(targetOf(s)) ? anyCompressed : anyPlain) = true;
    }
    m_formatRow->setVisible(anyFolder);
    m_levelRow->setVisible(anyCompressed);
    m_levelNote->setText(anyPlain ? FW_TR(".exfat, .ffpkg and .ffpfs images have no compression: only the removed languages make "
                                          "them smaller.")
                                  : QString());
    m_levelNote->setVisible(anyPlain);

    // The room it needs, per drive, all jobs together (they may run one after the other).
    QString temp = general::tempParentDir(m_ctx.settings().snapshot());
    if (temp.isEmpty())
        temp = Paths::tempRoot();
    const QStringList keep = keepCodes();
    QMap<QString, qint64> drives; // drive -> bytes (the largest single job: the queue runs them one by one)
    qint64 removed = 0;
    bool unknown = false, mayFail = false;
    qint64 packageBytes = 0;
    for (const auto& s : m_scans) {
        const QString to = targetOf(s);
        const auto e = integration::estimateSmaller(s, keep, to, outputFolder(), temp, keepBackup());
        for (const auto& d : e.drives)
            drives[d.drive.isEmpty() ? d.path : d.drive] = std::max(drives.value(d.drive.isEmpty() ? d.path : d.drive), d.bytes);
        removed += e.removed;
        unknown |= !s.contentKnown;
        if (e.packageMayFail) {
            mayFail = true;
            packageBytes = std::max(packageBytes, e.packageBytes);
        }
    }
    QStringList lines;
    if (!m_scans.empty()) {
        QStringList parts;
        for (auto it = drives.cbegin(); it != drives.cend(); ++it)
            parts << FW_TR("%1 on %2").arg(formatBytes(it.value()), driveName(it.key()));
        if (!parts.isEmpty())
            lines << FW_TR("Needs about %1 free while it works (the extracted copy, the new file and the ZIP).")
                         .arg(parts.join(QStringLiteral(", ")));
        if (removed > 0)
            lines << FW_TR("The languages you do not keep hold %1.").arg(formatBytes(removed));
        if (unknown)
            lines << FW_TR("For a package, twice its size is set aside for the extracted copy.");
    }
    m_estimate->setText(lines.join(u' '));
    m_estimate->setVisible(!lines.isEmpty());
    m_packageNote->setText(mayFail ? FW_TR("The package will be about %1. Sony's publishing tool may fail on packages above about "
                                           "%2: users have seen it, it is not confirmed.")
                                         .arg(formatBytes(packageBytes), formatBytes(integration::packageMayFailBytes()))
                                   : QString());
    m_packageNote->setVisible(mayFail);

    m_start->setEnabled(m_pending == 0 && !m_scans.empty() && !keep.isEmpty() && !outputFolder().isEmpty());
    refit();
}

QStringList MakeSmallerSheet::keepCodes() const
{
    QStringList out;
    for (QCheckBox* b : m_boxes)
        if (b->isChecked())
            out << b->property("code").toString();
    return out;
}

void MakeSmallerSheet::setKeep(const QStringList& codes)
{
    for (QCheckBox* b : m_boxes)
        b->setChecked(codes.contains(b->property("code").toString()));
}

QStringList MakeSmallerSheet::shownCodes() const
{
    QStringList out;
    for (QCheckBox* b : m_boxes)
        out << b->property("code").toString();
    return out;
}

int MakeSmallerSheet::level() const { return m_level->currentData().toInt(); }

void MakeSmallerSheet::setLevel(int level) { m_level->setCurrentIndex(std::max(0, m_level->findData(level))); }

QString MakeSmallerSheet::folderFormat() const { return m_format->currentData().toString(); }

void MakeSmallerSheet::setFolderFormat(const QString& format) { m_format->setCurrentIndex(std::max(0, m_format->findData(format))); }

QString MakeSmallerSheet::outputFolder() const { return QDir::fromNativeSeparators(m_output->path().trimmed()); }

void MakeSmallerSheet::setOutputFolder(const QString& folder) { m_output->setPath(QDir::toNativeSeparators(folder)); }

bool MakeSmallerSheet::keepBackup() const { return m_backup->isChecked(); }

void MakeSmallerSheet::setKeepBackup(bool on) { m_backup->setChecked(on); }

QString MakeSmallerSheet::betaNote() const
{
    return m_betaNote ? m_betaNote->text() : QString();
}

bool MakeSmallerSheet::packageWarningShown() const { return !m_packageNote->isHidden(); }

QString MakeSmallerSheet::estimateText() const { return m_estimate->text(); }

QList<QJsonObject> MakeSmallerSheet::jobParams() const
{
    QList<QJsonObject> out;
    for (const auto& s : m_scans) {
        const QString to = targetOf(s);
        QJsonObject p{{QStringLiteral("source"), s.source},
                      {QStringLiteral("output"), integration::smallerDefaultOutput(s.source, outputFolder(), to)},
                      {QStringLiteral("keep"), QJsonArray::fromStringList(keepCodes())},
                      {QStringLiteral("keepBackup"), keepBackup()}};
        if (integration::smallerFormatCompresses(to))
            p.insert(QStringLiteral("level"), level());
        if (s.format == u"folder")
            p.insert(QStringLiteral("format"), to);
        out << p;
    }
    return out;
}

Result<QStringList> MakeSmallerSheet::submit() { return submitParams(m_ctx, parentWidget(), jobParams()); }

integration::SmallerScan MakeSmallerSheet::demoScan(const QString& image)
{
    integration::SmallerScan s;
    s.source = image;
    s.format = QStringLiteral("exfat");
    s.sourceBytes = 48500000000LL;
    s.contentBytes = 48200000000LL;
    s.contentFiles = 18442;
    s.contentKnown = true;
    const struct {
        const char* path;
        const char* code;
        qint64 bytes;
    } items[] = {{"Content/Audio/de", "de", 2000000000LL}, {"Content/Audio/en", "en", 1200000000LL},
                 {"Content/Audio/es", "es", 1900000000LL}, {"Content/Audio/fr", "fr", 2100000000LL},
                 {"Content/Audio/it", "it", 1800000000LL}, {"Content/Audio/ja", "ja", 6800000000LL}};
    for (const auto& i : items) {
        tools::LanguageItem it;
        it.relativePath = QString::fromLatin1(i.path);
        it.isFolder = true;
        it.code = QString::fromLatin1(i.code);
        it.language = tools::languageName(it.code);
        it.bytes = i.bytes;
        it.files = 400;
        s.languages.items.push_back(it);
        s.languages.totalBytes += it.bytes;
    }
    return s;
}

MakeSmallerSheet* MakeSmallerSheet::start(AppContext& ctx, QWidget* host, const QStringList& sources, Toast toast)
{
    auto* s = new MakeSmallerSheet(ctx, host->window(), sources);
    QPointer<QWidget> where(host->window());
    connect(s, &Sheet::finished, s, [&ctx, s, where, toast](int result) {
        if (result != 1 || !where)
            return;
        // Taken now: the sheet goes away after its answer.
        const QList<QJsonObject> params = s->jobParams();
        auto ids = submitParams(ctx, where, params);
        if (!toast)
            return;
        if (!ids.ok())
            toast(Tone::Err, FW_TR("Make smaller was not queued"), ids.error().message);
        else if (!ids->isEmpty())
            toast(Tone::Info,
                  ids->size() == 1 ? FW_TR("Make smaller queued") : FW_TR("%1 Make smaller jobs queued").arg(ids->size()),
                  FW_TR("Follow it in the queue. The source is not changed."));
    });
    s->open();
    return s;
}

Result<QStringList> MakeSmallerSheet::submitParams(AppContext& ctx, QWidget* host, const QList<QJsonObject>& params)
{
    QStringList ids;
    for (QJsonObject p : params) {
        const QString out = p.value(QStringLiteral("output")).toString();
        if (QFileInfo(out).isFile()) {
            if (!Sheet::confirm(host, FW_TR("Replace %1?").arg(QFileInfo(out).fileName()),
                                FW_TR("A file of that name is in the output folder. It is replaced only once the smaller copy is "
                                      "finished and verified."),
                                FW_TR("Skip it"), FW_TR("Replace")))
                continue;
            p.insert(QStringLiteral("replaceExisting"), true);
        }
        auto id = jobs::submitMakeSmaller(ctx, p);
        if (!id.ok())
            return id.takeError();
        ids << id.value();
    }
    return ids;
}

} // namespace fw::pages
