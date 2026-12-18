import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material

// A Material dialog with a plain background. Material's own draws through a
// layer (for its shadow) that blends wrongly in a translucent window
// (`[window] opacity` below 1), leaving the middle of the dialog see-through
// between its solid title and button rows. Preferences draws its own the
// same way.
Dialog {
    id: dialog
    Material.roundedScale: appTheme.radius
    // A dark dim over the window. Material's own, in its dark theme, lays a
    // light grey over the terminal and brightens it instead.
    Overlay.modal: Rectangle { color: Qt.rgba(0, 0, 0, 0.5) }
    background: Rectangle {
        color: dialog.Material.dialogColor
        radius: Math.min(10, appTheme.radius)
        border.color: appTheme.surface0
    }
}
