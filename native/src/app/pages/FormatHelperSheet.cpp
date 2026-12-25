#include "app/pages/FormatHelperSheet.h"

#include "app/ui/Components.h"
#include "core/Tr.h"

#include <QPointer>
#include <QVBoxLayout>

using namespace fw::ui;
using namespace fw::theme;

namespace fw::pages {

namespace formathelp {

Advice advise(Use use, Wish wish)
{
    Advice a;
    switch (use) {
    case Use::InstallPackage:
        a.format = Format::Fpkg;
        a.name = QStringLiteral("FPKG");
        a.why = FW_TR("FPKG is an installable package (.pkg). Building one needs your own Sony Publishing Tools: nothing from "
                      "Sony is included or downloaded.");
        return a;
    case Use::Folder:
        a.format = Format::PackedFolder;
        a.name = FW_TR("Packed folder");
        a.why = FW_TR("A packed folder is no image: it is the game folder with its files in zstd packs, smaller on the drive, "
                      "for a USB drive or FTP. The console reads the packs with ampr-emu-ng.");
        a.note = FW_TR("Not every game works compressed yet: keep your original dump.");
        return a;
    case Use::KrakenMod:
        a.format = Format::ZstdImage;
        a.name = FW_TR("ZSTD image");
        a.why = FW_TR("A ZSTD image is one .zstd file: an exFAT image with the game in zstd packs, for Kraken Mount MOD.");
        a.note = FW_TR("This format is experimental. Not every game works compressed yet: keep your original dump.");
        return a;
    case Use::MountImage:
        break;
    }
    if (wish == Wish::SmallestFile) {
        a.format = Format::PfsCompressed;
        a.name = FW_TR("PFS, compressed (.ffpfsc)");
        a.why = FW_TR("A compressed PFS image (.ffpfsc) saves space with zlib; how much depends on the game.");
        a.note = FW_TR("exFAT has a smaller kind too (Image type: Compressed), which does not work with every game yet.");
        return a;
    }
    a.format = Format::Exfat;
    a.name = QStringLiteral("exFAT");
    a.why = FW_TR("exFAT is the fastest to build. ShadowMount+ and Kraken Mount mount it, and a PC can open it.");
    a.note = FW_TR("exFAT cannot hold two names that differ only in upper/lower case. For a game that has such names, "
                   "choose FFPKG.");
    return a;
}

Use useOf(Format format)
{
    switch (format) {
    case Format::Fpkg: return Use::InstallPackage;
    case Format::PackedFolder: return Use::Folder;
    case Format::ZstdImage: return Use::KrakenMod;
    case Format::Exfat:
    case Format::Ffpkg:
    case Format::PfsCompressed: break;
    }
    return Use::MountImage;
}

} // namespace formathelp

using namespace formathelp;

FormatHelperSheet::FormatHelperSheet(QWidget* host) : Sheet(host, FW_TR("Which format do I need?"), Icon::None, size::dialogWide)
{
    setObjectName(QStringLiteral("format-helper"));

    auto* q1 = label(FW_TR("How will the game be used on the console?"), TextStyle::BodyStrong, color::fg_0, this);
    q1->setWordWrap(true);
    body()->addWidget(q1);
    m_use = new ChoiceTiles(this);
    m_use->addChoice(FW_TR("Mount an image"), FW_TR("With ShadowMount+ or Kraken Mount."), QStringLiteral("drive"), int(Use::MountImage));
    m_use->addChoice(FW_TR("Install a package"), FW_TR("An installable .pkg. Needs your own Sony Publishing Tools."), QStringLiteral("package_check"),
                     int(Use::InstallPackage));
    m_use->addChoice(FW_TR("Copy a folder"), FW_TR("The game as a folder, on a USB drive or by FTP."), QStringLiteral("archive"),
                     int(Use::Folder));
    m_use->addChoice(QStringLiteral("Kraken Mount MOD"), FW_TR("One .zstd file."), QStringLiteral("compress"), int(Use::KrakenMod));
    m_use->setAccessibleName(FW_TR("How will the game be used on the console?"));
    m_use->setObjectName(QStringLiteral("format-helper-use"));
    m_use->setCurrentValue(int(Use::MountImage));
    body()->addWidget(m_use);

    m_wish = new Segmented(this);
    m_wish->addSegment(FW_TR("Quickest build"), {}, int(Wish::QuickestBuild));
    m_wish->addSegment(FW_TR("Smallest file"), {}, int(Wish::SmallestFile));
    m_wish->addSegment(FW_TR("Opens on a PC too"), {}, int(Wish::OpensOnPc));
    m_wish->setAccessibleName(FW_TR("What matters most?"));
    m_wish->setObjectName(QStringLiteral("format-helper-wish"));
    m_wish->setCurrentValue(int(Wish::QuickestBuild));
    m_wishRow = field(FW_TR("What matters most?"), m_wish, {}, this);
    body()->addWidget(m_wishRow);

    body()->addWidget(hairline(this));
    m_name = label({}, TextStyle::Subtitle, color::fg_0, this);
    m_name->setObjectName(QStringLiteral("format-helper-name"));
    m_name->setWordWrap(true);
    body()->addWidget(m_name);
    m_why = label({}, TextStyle::Body, color::fg_1, this);
    m_why->setObjectName(QStringLiteral("format-helper-why"));
    m_why->setWordWrap(true);
    body()->addWidget(m_why);
    m_note = caption({}, this);
    m_note->setObjectName(QStringLiteral("format-helper-note"));
    m_note->setWordWrap(true);
    body()->addWidget(m_note);

    addButton(FW_TR("Cancel"), Role::Safe);
    addButton(FW_TR("Use this format"), Role::Primary);

    connect(m_use, &ChoiceTiles::currentChanged, this, [this](int) { showAdvice(); });
    connect(m_wish, &Segmented::currentChanged, this, [this](int) { showAdvice(); });
    showAdvice();
}

Use FormatHelperSheet::use() const { return Use(m_use->currentValue().toInt()); }
void FormatHelperSheet::setUse(Use use) { m_use->setCurrentValue(int(use)); }
Wish FormatHelperSheet::wish() const { return Wish(m_wish->currentValue().toInt()); }
void FormatHelperSheet::setWish(Wish wish) { m_wish->setCurrentValue(int(wish)); }

QString FormatHelperSheet::shownName() const { return m_name->text(); }
QString FormatHelperSheet::shownWhy() const { return m_why->text(); }
QString FormatHelperSheet::shownNote() const { return m_note->isHidden() ? QString() : m_note->text(); }

void FormatHelperSheet::showAdvice()
{
    const Advice a = advice();
    m_wishRow->setVisible(use() == Use::MountImage);
    m_name->setText(FW_TR("Suggested: %1").arg(a.name));
    m_why->setText(a.why);
    m_note->setText(a.note);
    m_note->setVisible(!a.note.isEmpty());
    refit(); // a row came or went, the texts wrap anew
}

FormatHelperSheet* FormatHelperSheet::start(QWidget* host, Format current, std::function<void(const Advice&)> chosen)
{
    auto* s = new FormatHelperSheet(host->window());
    s->setUse(useOf(current));
    if (current == Format::PfsCompressed)
        s->setWish(Wish::SmallestFile);
    connect(s, &Sheet::finished, s, [s, chosen = std::move(chosen)](int result) {
        if (result == kUseButton && chosen)
            chosen(s->advice());
    });
    s->open();
    return s;
}

} // namespace fw::pages
