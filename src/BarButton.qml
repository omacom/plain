import QtQuick
import QtQuick.Controls

// A small text button for the find bar, at the desktop's text size: a label
// with a faint hover, and a fill while checked (match case).
Item {
    id: button

    Accessible.role: Accessible.Button
    Accessible.name: button.tooltip.length > 0 ? button.tooltip : button.text
    Accessible.checkable: checkable
    Accessible.checked: checked
    Accessible.onPressAction: press()

    // Accessible presses bypass the mouse hit test, even behind a modal dialog.
    function press() {
        if (!enabled || !visible || win.modalOpen)
            return
        if (checkable)
            checked = !checked
        clicked()
    }

    property string text
    property string tooltip
    property bool checkable: false
    property bool checked: false

    signal clicked()

    implicitWidth: Math.max(implicitHeight, label.implicitWidth + 16)
    implicitHeight: label.implicitHeight + 10
    opacity: enabled ? 1 : 0.4

    Tip {
        visible: area.containsMouse && button.tooltip.length > 0
        text: button.tooltip
    }

    Rectangle {
        anchors.fill: parent
        radius: Math.min(4, theme.radius)
        color: button.checked ? win.tint(theme.accent, 0.25)
             : area.pressed ? win.tint(theme.foreground, 0.14)
             : area.containsMouse ? win.tint(theme.foreground, 0.08) : "transparent"
    }

    Text {
        id: label
        anchors.centerIn: parent
        text: button.text
        font.family: theme.fontFamily
        font.pixelSize: theme.textSize
        color: button.checked ? theme.brightForeground : theme.foreground
    }

    MouseArea {
        id: area
        anchors.fill: parent
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        onClicked: button.press()
    }
}
