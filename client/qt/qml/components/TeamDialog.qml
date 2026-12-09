import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Pulse.Client

/// The Team page in its own top-level window.
///
/// The dashboard opens this so the operator can inspect the GT roster, the
/// per-member ledger and the embedded-runtime card without leaving the
/// account comparison. It hosts the same TeamPage component the sidebar uses
/// and binds it to the same controller, so both surfaces read one shared
/// snapshot rather than polling twice.
///
/// The page is instantiated only while the dialog is open. TeamPage owns a
/// 10 s trade-history refresh timer; a permanently created second instance
/// would keep that timer running for a window nobody is looking at.
Dialog {
    id: root

    property var controller

    title: qsTr("Team")
    modal: false
    popupType: Popup.Window
    width: 1080
    height: 760
    standardButtons: Dialog.NoButton

    background: Rectangle {
        color: Style.windowBackground
        radius: Style.radius
        border.color: Style.separator
    }

    contentItem: ColumnLayout {
        spacing: Style.gapSmall

        Loader {
            id: pageLoader

            Layout.fillWidth: true
            Layout.fillHeight: true
            /// Create the page on first open, destroy it on close.
            active: root.opened
            sourceComponent: teamPageComponent
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: Style.gapSmall

            Item { Layout.fillWidth: true }

            MacButton {
                text: qsTr("Close")
                onClicked: root.close()
            }
        }
    }

    Component {
        id: teamPageComponent

        TeamPage {
            controller: root.controller
        }
    }
}
