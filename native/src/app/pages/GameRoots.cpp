#include "app/pages/GameRoots.h"

#include "app/services/GameInfo.h"
#include "app/ui/Icons.h"
#include "app/ui/Motion.h"
#include "app/ui/Widgets.h"
#include "core/Tr.h"

#include <QAbstractButton>
#include <QDir>
#include <QFileInfo>
#include <QKeyEvent>
#include <QPainter>
#include <QVBoxLayout>

#include <algorithm>

namespace fw::pages {

using namespace ui;
using namespace theme;

namespace {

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

} // namespace

GameRootsBox::GameRootsBox(QWidget* parent) : QWidget(parent)
{
    m_list = vbox(this, space::sm);
    hide();
}

void GameRootsBox::setGames(const GameSummary& s)
{
    while (QLayoutItem* it = m_list->takeAt(0)) {
        if (QWidget* w = it->widget()) { // a row's own click can lead here
            w->hide();
            w->deleteLater();
        }
        delete it;
    }
    const int shown = std::min<int>(int(s.gameRoots.size()), 8);
    for (int i = 0; i < shown; ++i) {
        const QString root = s.gameRoots[i];
        auto* pick = new GameRootRow(QDir::toNativeSeparators(QDir(s.folder).relativeFilePath(root)), this);
        pick->setAccessibleName(FW_TR("Use %1").arg(QFileInfo(root).fileName()));
        pick->setToolTip(plainTip(nativePath(root)));
        connect(pick, &QAbstractButton::clicked, this, [this, root] {
            if (onChosen)
                onChosen(root);
        });
        m_list->addWidget(pick);
    }
    QStringList rest;
    if (s.gameRoots.size() > shown)
        rest << FW_TR("and %1 more.").arg(s.gameRoots.size() - shown);
    if (s.rootsTruncated)
        rest << FW_TR("The search stopped after 4,000 folders.");
    if (!rest.isEmpty())
        m_list->addWidget(caption(rest.join(u' '), this));
    if (onAllOfThem && shown > 1) {
        auto* all = new Link(FW_TR("Build several at once in the Library"), this);
        connect(all, &Link::activated, this, [this, folder = s.folder] { onAllOfThem(folder); }, Qt::QueuedConnection);
        m_list->addWidget(all, 0, Qt::AlignLeft);
    }
    setVisible(shown > 0);
}

} // namespace fw::pages
