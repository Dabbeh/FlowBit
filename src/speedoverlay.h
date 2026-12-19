#pragma once

#include "theme.h"

#include <QFrame>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QScreen>

namespace net {

class SpeedOverlay final : public QFrame {
public:
    SpeedOverlay()
        : QFrame(nullptr, Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint
                             | Qt::WindowDoesNotAcceptFocus)
    {
        setWindowTitle(QStringLiteral("Flowbit speed overlay"));
        setAttribute(Qt::WA_TranslucentBackground);
        setAttribute(Qt::WA_ShowWithoutActivating);
        setAttribute(Qt::WA_QuitOnClose, false);
        setCursor(Qt::SizeAllCursor);
        setToolTip(QStringLiteral("Drag to move. Toggle Speed overlay in the Flowbit tray menu."));
        auto *layout = new QHBoxLayout(this);
        layout->setContentsMargins(12, 8, 12, 8);
        layout->setSpacing(8);
        const auto addRate = [&](const QString &arrow, const QColor &accent) {
            auto *direction = new QLabel(arrow, this);
            direction->setStyleSheet(QStringLiteral("color: %1").arg(accent.name()));
            layout->addWidget(direction);
            auto *rate = new QLabel(this);
            rate->setFont(theme::counterFont(10, true));
            rate->setMinimumWidth(92);
            layout->addWidget(rate);
            return rate;
        };
        m_down = addRate(QStringLiteral("↓"), theme::kGraphDownload());
        m_up = addRate(QStringLiteral("↑"), theme::kGraphUpload());
        setRates(theme::formatBytesPerSec(0), theme::formatBytesPerSec(0));
        adjustSize();
        if (const auto *screen = QGuiApplication::primaryScreen()) {
            const QRect area = screen->availableGeometry();
            move(area.right() - width() - 16, area.top() + 16);
        }
    }

    void setRates(const QString &down, const QString &up)
    {
        m_down->setText(down);
        m_up->setText(up);
    }

protected:
    void paintEvent(QPaintEvent *) override { theme::paintCard(this); }

    void mousePressEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton)
            m_dragOffset = event->globalPosition().toPoint() - pos();
    }

    void mouseMoveEvent(QMouseEvent *event) override
    {
        if (event->buttons().testFlag(Qt::LeftButton))
            move(event->globalPosition().toPoint() - m_dragOffset);
    }

private:
    QLabel *m_down;
    QLabel *m_up;
    QPoint m_dragOffset;
};

} // namespace net
