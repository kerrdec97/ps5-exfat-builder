#pragma once

// The actions of a page as tiles in one row (Image tools: Extract, Verify,
// Convert, Edit): icon square, title, a short text under it. The text takes a
// second line where one is too short for it, and then every tile is higher;
// where two lines are still too short, there are two tiles per row. The
// selected tile has the signature gradient like ChoiceTiles. Painted (no item
// widgets); keyboard: arrows. The accessible description names the selected
// tile.

#include <QString>
#include <QWidget>

#include <functional>
#include <vector>

namespace fw::ui {
class SelectionGlow;
namespace motion {
class HoverFade;
}
} // namespace fw::ui

namespace fw::pages {

class ActionBar : public QWidget {
public:
    explicit ActionBar(QWidget* parent = nullptr);

    std::function<void(int)> onChanged;

    void add(const QString& title, const QString& text, const QString& icon);
    // `tip`: why the tile cannot be chosen.
    void setEnabledAt(int i, bool on, const QString& tip = {});
    bool enabledAt(int i) const { return m_items[size_t(i)].enabled; }
    int count() const { return int(m_items.size()); }
    int current() const { return m_current; }
    void setCurrent(int i);
    // Where tile `i` is on the screen.
    QRect tileRect(int i) const;

    bool hasHeightForWidth() const override { return true; }
    int heightForWidth(int w) const override;
    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

protected:
    void paintEvent(QPaintEvent* e) override;
    void mousePressEvent(QMouseEvent* e) override;
    void mouseMoveEvent(QMouseEvent* e) override;
    void leaveEvent(QEvent* e) override;
    void resizeEvent(QResizeEvent* e) override;
    void keyPressEvent(QKeyEvent* e) override;
    void changeEvent(QEvent* e) override;

private:
    struct Item {
        QString title, text, icon, tip;
        bool enabled = true;
    };
    // How the tiles are laid out in `width` px: tiles per row, lines of text.
    struct Shape {
        int width = -1, columns = 1, lines = 1;
        int tileWidth() const;
        int tileHeight() const;
    };
    const Shape& shape(int w) const;
    int at(const QPoint& p) const;
    void syncGlow();

    std::vector<Item> m_items;
    mutable Shape m_shape; // the last one asked for; add() and a new font forget it
    int m_current = 0;
    ui::motion::HoverFade* m_hover; // which tile the pointer is over; the tint fades
    ui::SelectionGlow* m_glow;      // the selected tile's soft glow, outside the tile
};

} // namespace fw::pages
