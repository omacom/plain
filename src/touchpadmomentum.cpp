#include "touchpadmomentum.h"

#include <QMetaObject>
#include <QWheelEvent>
#include <QtMath>

namespace {

constexpr quint64 kVelocityWindowMs = 80;
constexpr qsizetype kMaxSamples = 8;
constexpr qreal kMinFlickVelocity = 120.0;

} // namespace

TouchpadMomentum::TouchpadMomentum(QObject *parent) : QObject(parent) {}

void TouchpadMomentum::setTarget(QQuickItem *target) {
    if (m_target == target)
        return;
    if (m_target && m_target != m_content)
        m_target->removeEventFilter(this);
    m_samples.clear();
    m_target = target;
    if (m_target && m_target != m_content)
        m_target->installEventFilter(this);
    emit targetChanged();
}

void TouchpadMomentum::setContent(QQuickItem *content) {
    if (m_content == content)
        return;
    if (m_content && m_content != m_target)
        m_content->removeEventFilter(this);
    m_content = content;
    if (m_content && m_content != m_target)
        m_content->installEventFilter(this);
    emit contentChanged();
}

void TouchpadMomentum::recordSample(quint64 timestamp, const QPointF &delta) {
    if (!m_samples.isEmpty() && timestamp < m_samples.last().timestamp)
        m_samples.clear();
    if (m_samples.size() == kMaxSamples)
        m_samples.removeFirst();
    m_samples.append({timestamp, delta});
}

QPointF TouchpadMomentum::velocityAt(quint64 timestamp) const {
    if (m_samples.isEmpty() || timestamp < m_samples.last().timestamp)
        return {};

    QPointF total;
    QPointF lastDelta;
    quint64 first = timestamp;
    for (auto sample = m_samples.crbegin(); sample != m_samples.crend(); ++sample) {
        if (timestamp - sample->timestamp > kVelocityWindowMs)
            break;
        first = sample->timestamp;
        total += sample->delta;
        if (lastDelta.x() == 0.0)
            lastDelta.setX(sample->delta.x());
        if (lastDelta.y() == 0.0)
            lastDelta.setY(sample->delta.y());
    }

    // Use the last nonzero direction on each axis after a gesture reversal.
    if (total.x() * lastDelta.x() < 0.0)
        total.setX(0.0);
    if (total.y() * lastDelta.y() < 0.0)
        total.setY(0.0);
    return total * (1000.0 / qMax<quint64>(16, timestamp - first));
}

bool TouchpadMomentum::eventFilter(QObject *watched, QEvent *event) {
    if (event->type() == QEvent::MouseButtonPress) {
        m_samples.clear();
        // TextArea handles the press before Flickable can stop the motion.
        if (watched == m_content && m_target && m_target->property("flicking").toBool())
            QMetaObject::invokeMethod(m_target, "cancelFlick");
    }
    if (watched != m_target || event->type() != QEvent::Wheel)
        return false;

    const auto *wheel = static_cast<QWheelEvent *>(event);
    if (wheel->modifiers() & Qt::ControlModifier) {
        m_samples.clear();
        return false;
    }

    switch (wheel->phase()) {
    case Qt::ScrollBegin:
        m_samples.clear();
        [[fallthrough]];
    case Qt::ScrollUpdate:
        if (!wheel->pixelDelta().isNull())
            recordSample(wheel->timestamp(), wheel->pixelDelta());
        break;
    case Qt::ScrollEnd: {
        const QPointF velocity = velocityAt(wheel->timestamp());
        m_samples.clear();
        // Let Flickable handle ScrollEnd so it releases its drag state.
        if (m_target->property("interactive").toBool()
            && qHypot(velocity.x(), velocity.y()) >= kMinFlickVelocity)
            QMetaObject::invokeMethod(m_target, "flick", Q_ARG(qreal, velocity.x()), Q_ARG(qreal, velocity.y()));
        break;
    }
    default:
        // Native momentum and discrete wheel input end our sampling.
        m_samples.clear();
        break;
    }

    return false;
}
