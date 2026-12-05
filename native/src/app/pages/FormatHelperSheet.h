#pragma once

// "Which format do I need?": a sheet behind a link on the Format card of
// Build image and One Shot. Six tiles are the first decision on those pages
// and the hardest one for a new user. The sheet asks how the game will be
// used on the console and, for an image that is mounted, what matters most;
// it names the format that fits and says why, and "Use this format" selects
// the tile. Nothing else on the page changes, and nothing is built.
//
// Every answer restates what the page already says about a format on its
// tile, in its caption or in a tooltip (and, for upper/lower-case names, what
// the exFAT writer's own error says). It says nothing about drives, firmware
// or mounters that the app's texts do not say: what a console accepts is not
// something this app can check.

#include "app/ui/Sheet.h"

#include <functional>

namespace fw::ui {
class ChoiceTiles;
class Segmented;
} // namespace fw::ui

namespace fw::pages {

namespace formathelp {

// How the game is used on the console.
enum class Use { MountImage, InstallPackage, Folder, KrakenMod };
// For an image that is mounted: what matters most.
enum class Wish { QuickestBuild, SmallestFile, OpensOnPc };
// What a page selects. PFS means the compressed kind (.ffpfsc).
enum class Format { Exfat, Ffpkg, PfsCompressed, Fpkg, PackedFolder, ZstdImage };

struct Advice {
    Format format = Format::Exfat;
    QString name; // "exFAT", "PFS, compressed (.ffpfsc)"
    QString why;  // one or two sentences
    QString note; // an exception worth knowing, or empty
};

// The answer to the two questions (`wish` counts for Use::MountImage only).
Advice advise(Use use, Wish wish);
// The question a format answers, to open the sheet where the page stands.
Use useOf(Format format);

} // namespace formathelp

class FormatHelperSheet : public ui::Sheet {
    Q_OBJECT
public:
    explicit FormatHelperSheet(QWidget* host);

    formathelp::Use use() const;
    void setUse(formathelp::Use use);
    formathelp::Wish wish() const;
    void setWish(formathelp::Wish wish);
    formathelp::Advice advice() const { return formathelp::advise(use(), wish()); }

    ui::ChoiceTiles* useTiles() const { return m_use; }
    ui::Segmented* wishChoice() const { return m_wish; }
    QWidget* wishRow() const { return m_wishRow; } // shown for "Mount an image" only
    QString shownName() const;
    QString shownWhy() const;
    QString shownNote() const; // "" while the line is hidden
    static constexpr int kUseButton = 1; // exec() / finished(): "Use this format"

    // Opens the sheet where `current` stands; `chosen` gets the advice when
    // "Use this format" is pressed. The sheet deletes itself.
    static FormatHelperSheet* start(QWidget* host, formathelp::Format current,
                                    std::function<void(const formathelp::Advice&)> chosen);

private:
    void showAdvice();
    ui::ChoiceTiles* m_use = nullptr;
    ui::Segmented* m_wish = nullptr;
    QWidget* m_wishRow = nullptr;
    QLabel* m_name = nullptr;
    QLabel* m_why = nullptr;
    QLabel* m_note = nullptr;
};

} // namespace fw::pages
