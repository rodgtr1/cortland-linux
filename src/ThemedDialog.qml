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
    background: Rectangle {
        color: dialog.Material.dialogColor
        radius: Math.min(10, appTheme.radius)
        border.color: appTheme.surface0
    }
}
