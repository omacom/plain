#pragma once

#include <QObject>
#include <QPointF>
#include <QPointer>
#include <QQuickItem>
#include <QVector>

// Adds kinetic momentum when a touchpad scroll gesture ends (Qt::ScrollEnd) on
// a Flickable without native OS momentum (e.g. Wayland). Normal discrete mouse
// wheels, drags, scrollbars, Ctrl+wheel, bounds behavior and platforms that
// deliver Qt::ScrollMomentum are left untouched.
class TouchpadMomentum : public QObject {
    Q_OBJECT
    Q_PROPERTY(QQuickItem *target READ target WRITE setTarget NOTIFY targetChanged)
    Q_PROPERTY(QQuickItem *content READ content WRITE setContent NOTIFY contentChanged)

public:
    explicit TouchpadMomentum(QObject *parent = nullptr);

    QQuickItem *target() const { return m_target; }
    void setTarget(QQuickItem *target);
    QQuickItem *content() const { return m_content; }
    void setContent(QQuickItem *content);

signals:
    void targetChanged();
    void contentChanged();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    struct Sample {
        quint64 timestamp;
        QPointF delta;
    };

    void recordSample(quint64 timestamp, const QPointF &delta);
    QPointF velocityAt(quint64 timestamp) const;

    QPointer<QQuickItem> m_target;
    QPointer<QQuickItem> m_content;
    QVector<Sample> m_samples;
};
