#include "app/pages/ActionBar.h"

#include "app/pages/Page.h"
#include "app/ui/Components.h"
#include "app/ui/Icons.h"
#include "app/ui/Motion.h"
#include "app/ui/Theme.h"
#include "app/ui/Widgets.h"
#include "core/Tr.h"

#include <QFontMetrics>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>

#include <algorithm>

namespace fw::pages {

using namespace ui;
using namespace theme;

namespace {

constexpr int kGap = 10;
constexpr int kTitleH = 20;
constexpr int kLineH = 16;   // a line of the text
constexpr int kTextGap = 2;  // between the title and the text
constexpr int kEdge = 13;    // above the title and under the text
constexpr int kMaxLines = 2; // of the text
constexpr int kPad = 10; // around the icon square
constexpr int kIcon = 34;
constexpr int kMinW = 150; // narrowest tile in one full row

// The room for the title and the text in a tile of `tileW` px.
int textWidth(int tileW) { return tileW - 1 - (kPad + kIcon + kPad) - kPad; }

} // namespace

ActionBar::ActionBar(QWidget* parent) : QWidget(parent)
{
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);
    setAttribute(Qt::WA_Hover);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    setAccessibleName(FW_TR("Action"));
    setProperty("fwRole", "choice"); // one control to a screen reader, its value the current action (V-13)
    m_hover = new motion::HoverFade(this, [this](int i) {
        if (i >= 0 && i < count())
            update(tileRect(i));
    });
    m_glow = new SelectionGlow(this);
}

void ActionBar::add(const QString& title, const QString& text, const QString& icon)
{
    m_items.push_back({title, text, icon, {}, true});
    m_shape = {};
    m_hover->reset();
    updateGeometry();
    syncGlow();
}

void ActionBar::setEnabledAt(int i, bool on, const QString& tip)
{
    m_items[size_t(i)].enabled = on;
    m_items[size_t(i)].tip = tip;
    update();
}

void ActionBar::setCurrent(int i)
{
    if (i == m_current || i < 0 || i >= count())
        return;
    m_current = i;
    setAccessibleDescription(FW_TR("Selected: %1").arg(m_items[size_t(i)].title)); // the tiles are painted, not widgets
    setProperty("fwChoiceValue", m_items[size_t(i)].title);
    update();
    syncGlow();
    if (onChanged)
        onChanged(i);
}

int ActionBar::Shape::tileWidth() const { return (width - (columns - 1) * kGap) / columns; }

int ActionBar::Shape::tileHeight() const { return 2 * kEdge + kTitleH + kTextGap + lines * kLineH; }

const ActionBar::Shape& ActionBar::shape(int w) const
{
    if (m_shape.width == w)
        return m_shape;
    // One row, unless its tiles are too narrow for what they say in this language.
    const auto fits = [this](const Shape& s) {
        const int tw = textWidth(s.tileWidth());
        return std::all_of(m_items.begin(), m_items.end(), [&](const Item& it) {
            return fitsLines(it.title, font::bodyStrong(), tw, 1) && fitsLines(it.text, font::caption(), tw, s.lines);
        });
    };
    const bool row = count() <= 2 || w >= count() * kMinW + (count() - 1) * kGap;
    for (const int columns : {row ? std::max(1, count()) : 2, 2})
        for (int lines = 1; lines <= kMaxLines; ++lines) {
            m_shape = {w, columns, lines};
            if (fits(m_shape))
                return m_shape;
        }
    return m_shape; // the most room there is: the rest is cut, and whole in the tooltip
}

int ActionBar::heightForWidth(int w) const
{
    const Shape& s = shape(w);
    const int rows = std::max(1, (count() + s.columns - 1) / s.columns);
    return rows * s.tileHeight() + (rows - 1) * kGap;
}

QSize ActionBar::sizeHint() const { return {720, heightForWidth(720)}; }

QSize ActionBar::minimumSizeHint() const { return {300, Shape{}.tileHeight()}; }

QRect ActionBar::tileRect(int i) const
{
    const Shape& s = shape(width());
    const int w = s.tileWidth(), h = s.tileHeight();
    return mirrored(this, QRect((i % s.columns) * (w + kGap), (i / s.columns) * (h + kGap), w, h)); // RTL: first at the right
}

int ActionBar::at(const QPoint& p) const
{
    for (int i = 0; i < count(); ++i)
        if (tileRect(i).contains(p))
            return i;
    return -1;
}

void ActionBar::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const qreal dpr = devicePixelRatioF();
    const int lines = shape(width()).lines;
    // Right to left, a Latin name that ends in a sign keeps it at its end.
    const auto shown = [rtl = isRightToLeft()](const QString& s) { return rtl ? bidiSafe(s) : s; };
    for (int i = 0; i < count(); ++i) {
        const Item& it = m_items[size_t(i)];
        const QRectF tileR = QRectF(tileRect(i)).adjusted(0.5, 0.5, -0.5, -0.5);
        // The inside is worked out left to right and mirrored as it is drawn.
        const QRectF r = mirrored(this, tileR);
        const auto vis = [this](const QRectF& x) { return mirrored(this, x); };
        const bool sel = i == m_current;
        const qreal hov = it.enabled && !sel ? m_hover->amount(i) : 0.0; // the hover tint fades
        if (sel) {
            p.setPen(Qt::NoPen);
            p.setBrush(color::bg_2);
            p.drawRoundedRect(tileR, radius::md, radius::md);
            p.setBrush(accentGradient(tileR, 40));
            p.drawRoundedRect(tileR, radius::md, radius::md);
            p.setPen(QPen(QBrush(accentGradient(tileR, 230)), 1.5));
            p.setBrush(Qt::NoBrush);
            p.drawRoundedRect(tileR.adjusted(0.5, 0.5, -0.5, -0.5), radius::md, radius::md);
        } else {
            // The tiles sit on the page, between two cards: plates like them.
            paintPlate(p, tileR, radius::md, hov);
        }
        const QRectF ir = vis(QRectF(r.left() + kPad, r.center().y() - kIcon / 2.0, kIcon, kIcon));
        p.setPen(Qt::NoPen);
        p.setBrush(sel ? QBrush(accentFillGradient(ir)) : QBrush(color::bg_4)); // white only on the fill gradient
        p.drawRoundedRect(ir, 10, 10);
        const QColor glyph = sel ? color::on_accent : it.enabled ? color::fg_2 : color::fg_5;
        p.drawPixmap(QRectF(ir.center().x() - 9, ir.center().y() - 9, 18, 18).toRect(), iconPixmap(it.icon, 18, glyph, dpr));
        // The titles of a row are on one line, also where only some of the texts wrap.
        const qreal tx = r.left() + kPad + kIcon + kPad;
        const int tw = textWidth(tileRect(i).width());
        qreal y = r.top() + kEdge;
        p.setFont(font::bodyStrong());
        p.setPen(it.enabled ? color::fg_0 : color::fg_5);
        p.drawText(vis(QRectF(tx, y, tw, kTitleH)), Qt::AlignLeft | Qt::AlignVCenter,
                   shown(QFontMetrics(font::bodyStrong()).elidedText(it.title, Qt::ElideRight, tw)));
        y += kTitleH + kTextGap;
        p.setFont(font::caption());
        p.setPen(it.enabled ? (sel ? color::fg_2 : color::fg_3) : color::fg_6);
        for (const QString& line : wrapText(it.text, font::caption(), tw, lines)) {
            p.drawText(vis(QRectF(tx, y, tw, kLineH)), Qt::AlignLeft | Qt::AlignVCenter, shown(line));
            y += kLineH;
        }
        if (hasFocus() && sel) {
            p.setPen(QPen(color::focus, 2));
            p.setBrush(Qt::NoBrush);
            p.drawRoundedRect(tileR.adjusted(-3, -3, 3, 3), radius::md + 3, radius::md + 3);
        }
    }
}

void ActionBar::mousePressEvent(QMouseEvent* e)
{
    if (e->button() != Qt::LeftButton)
        return;
    const int i = at(e->position().toPoint());
    if (i >= 0 && m_items[size_t(i)].enabled) {
        setFocus(Qt::MouseFocusReason);
        setCurrent(i);
    }
}

void ActionBar::mouseMoveEvent(QMouseEvent* e)
{
    const int i = at(e->position().toPoint());
    if (i == m_hover->hovered())
        return;
    m_hover->setHovered(i);
    // Why a tile cannot be chosen, or what it says when that is cut all the same.
    QString tip;
    if (i >= 0) {
        const Item& it = m_items[size_t(i)];
        const int tw = textWidth(tileRect(i).width());
        tip = it.tip;
        if (tip.isEmpty() && !fitsLines(it.title, font::bodyStrong(), tw, 1))
            tip = it.title + u'\n' + it.text;
        else if (tip.isEmpty() && !fitsLines(it.text, font::caption(), tw, shape(width()).lines))
            tip = it.text;
    }
    setToolTip(tip);
    setCursor(i >= 0 && m_items[size_t(i)].enabled ? Qt::PointingHandCursor : Qt::ArrowCursor);
}

void ActionBar::leaveEvent(QEvent*) { m_hover->setHovered(-1); }

void ActionBar::resizeEvent(QResizeEvent* e)
{
    QWidget::resizeEvent(e);
    syncGlow();
}

void ActionBar::keyPressEvent(QKeyEvent* e)
{
    // Left and right as they are on screen.
    const bool rtl = isRightToLeft();
    const int k = e->key();
    const int step = k == Qt::Key_Down || k == (rtl ? Qt::Key_Left : Qt::Key_Right) ? 1
                   : k == Qt::Key_Up || k == (rtl ? Qt::Key_Right : Qt::Key_Left) ? -1 : 0;
    if (!step) {
        QWidget::keyPressEvent(e);
        return;
    }
    for (int i = m_current + step; i >= 0 && i < count(); i += step)
        if (m_items[size_t(i)].enabled) {
            setCurrent(i);
            break;
        }
}

void ActionBar::changeEvent(QEvent* e)
{
    if (e->type() == QEvent::FontChange || e->type() == QEvent::StyleChange) {
        m_shape = {};
        updateGeometry();
        syncGlow();
    }
    QWidget::changeEvent(e);
}

// The selected tile's soft glow lies outside the tile: its own widget draws it.
void ActionBar::syncGlow()
{
    const bool any = m_current >= 0 && m_current < count();
    m_glow->setItemRect(any ? QRectF(tileRect(m_current)).adjusted(0.5, 0.5, -0.5, -0.5) : QRectF(), radius::md);
}

} // namespace fw::pages
