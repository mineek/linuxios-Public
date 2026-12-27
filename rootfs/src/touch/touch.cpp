// A generic plugin, so every Qt program loads it (QT_QPA_GENERIC_PLUGINS). The
// last position of the mouse is infinite until there has been a mouse event, and
// QMenu then finds that the pointer has not moved since the menu opened and
// closes instead of taking the touch. Any finite position will do.
#include <QtCore/QPointF>
#include <QtGui/QGenericPlugin>

extern QPointF lastCursorPosition asm("_ZN22QGuiApplicationPrivate18lastCursorPositionE");

class TouchPlugin : public QGenericPlugin {
    Q_OBJECT
    Q_PLUGIN_METADATA(IID QGenericPluginFactoryInterface_iid FILE "touch.json")
public:
    QObject *create(const QString &, const QString &) override {
        if (qIsInf(lastCursorPosition.x())) lastCursorPosition = QPointF(-10000, -10000);
        return new QObject;
    }
};
#include "touch.moc"
