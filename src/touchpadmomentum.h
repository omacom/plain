#pragma once

#include <QObject>
#include <QPointF>
#include <QPointer>
#include <QQuickItem>
#include <QVector>

// Adds kinetic momentum when a touchpad scroll gesture ends (Qt::ScrollEnd) on
// a Flickable without native OS momentum (e.g. Wayland). Normal discrete mouse
// wheels, drags, scrollbars, bounds behavior and platforms that deliver
// Qt::ScrollMomentum are left untouched.
class TouchpadMomentum : public QObject {
    Q_OBJECT
    Q_PROPERTY(QQuickItem *target READ target WRITE setTarget)

public:
    explicit TouchpadMomentum(QObject *parent = nullptr);

    QQuickItem *target() const { return m_target; }
    void setTarget(QQuickItem *target);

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
    QVector<Sample> m_samples;
};
