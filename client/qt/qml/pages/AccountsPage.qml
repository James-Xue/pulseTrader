import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Pulse.Client

/// Accounts — bind multiple Gate.io accounts by API key/secret.
///
/// The primary account (the one edited on the connection profile) is always
/// first; every additional bound account becomes a co-hosted CFD follower
/// stack in the engine, mirroring the simulated account independently. Each
/// account keeps its own trade history, positions, risk book and manual-hedge
/// registry: the engine scopes the trade DB by a fingerprint of the API key.
///
/// Credential edits, additions and removals are written to the encrypted vault
/// and take effect after the next engine start (the client must be restarted
/// because the embedded GT runtime cannot restart in the same process). Follow
/// switches and lot multipliers are written to the pack control file and apply
/// live; they also require the global Sync real / Reverse direction switches.
ColumnLayout {
    id: root

    property var account
    property var pack
    /// Primary engine controller, used for the read-only credential test.
    property var controller
    property var accountControllers

    /// True after an account was added/edited/removed: engine stacks are built
    /// from the generated config at startup, so a restart is required.
    property bool restartPending: false
    /// Latest test_account outcome, shown under the header.
    property string testMessage: ""
    property bool testOk: false
    property string testAccountName: ""

    /// Pending follow-switch confirmation / deletion.
    property var pendingFollow: null
    property var pendingDelete: null

    /// Edit/add dialog state.
    property string editMode: ""
    property string editId: ""
    property bool editIsPrimary: false
    property string editError: ""

    /// Rows: the primary account from the profile followed by the vault's
    /// follower accounts. Reading followAccounts/controllers registers the
    /// QML dependencies so the list refreshes on vault or controller changes.
    readonly property var rows: {
        const list = []
        if (!root.account) {
            return list
        }
        const follow = root.account.followAccounts
        const controllers = root.accountControllers
            ? root.accountControllers.controllers : []
        list.push({
            id: "live",
            isPrimary: true,
            name: root.account.profileName.length > 0
                  ? root.account.profileName : qsTr("Primary account"),
            apiKey: root.account.profileApiKey,
            apiSecret: root.account.profileApiSecret,
            port: 8081,
            controller: root.controller
        })
        for (let i = 0; i < follow.length; ++i) {
            const entry = follow[i]
            list.push({
                id: entry.id,
                isPrimary: false,
                name: entry.name,
                apiKey: entry.apiKey,
                apiSecret: entry.apiSecret,
                port: entry.port,
                controller: root.accountControllers
                            ? root.accountControllers.controllerFor(entry.id)
                            : null
            })
        }
        // Touch `controllers` so adding/removing a follower re-evaluates rows.
        if (controllers.length < 0) {
            return list
        }
        return list
    }

    function maskKey(key) {
        if (!key) {
            return "—"
        }
        if (key.length <= 8) {
            return key.slice(0, 2) + "…" + key.slice(-2)
        }
        return key.slice(0, 4) + "…" + key.slice(-4)
    }

    /// PackControl-backed lookups; reading `pack.accounts` registers the
    /// binding dependency on the control file's change signal.
    function followEnabled(id) {
        const accounts = root.pack ? root.pack.accounts : null
        return accounts ? root.pack.accountEnabled(id) : false
    }

    function multiplier(id) {
        const accounts = root.pack ? root.pack.accounts : null
        return accounts ? root.pack.accountLotMultiplier(id) : 1.0
    }

    function controllerState(row) {
        if (!row.controller) {
            return qsTr("Not running")
        }
        if (row.controller.connectionState === EngineController.Ready) {
            return qsTr("Running")
        }
        if (row.controller.connectionState === EngineController.Connecting) {
            return qsTr("Connecting…")
        }
        return qsTr("Not running")
    }

    function requestFollow(row, enabled) {
        if (!root.pack) {
            return
        }
        if (enabled) {
            root.pendingFollow = row
            followConfirm.open()
        } else {
            root.pack.setAccountEnabled(row.id, false)
        }
    }

    function testAccount(row) {
        if (!root.controller) {
            return
        }
        root.testAccountName = row.name
        root.testOk = false
        root.testMessage = qsTr("Testing %1…").arg(row.name)
        const market = (row.isPrimary && root.account
                        && root.account.profileMarket.length > 0)
                       ? root.account.profileMarket : "cfd"
        root.controller.testAccount(row.apiKey, row.apiSecret, market)
    }

    function openAdd() {
        root.editMode = "add"
        root.editId = ""
        root.editIsPrimary = false
        root.editError = ""
        nameField.text = qsTr("Account %1").arg(root.rows.length + 1)
        keyField.text = ""
        secretField.text = ""
        multiplierField.text = "1.00"
        editDialog.open()
        nameField.forceActiveFocus()
    }

    function openEdit(row) {
        root.editMode = "edit"
        root.editId = row.id
        root.editIsPrimary = row.isPrimary
        root.editError = ""
        nameField.text = row.name
        keyField.text = row.apiKey
        secretField.text = row.apiSecret
        multiplierField.text = root.multiplier(row.id).toFixed(2)
        editDialog.open()
        nameField.forceActiveFocus()
    }

    function saveEdit() {
        if (!root.account) {
            return
        }
        const name = nameField.text.trim()
        const key = keyField.text.trim()
        const secret = secretField.text.trim()
        const mult = Number(multiplierField.text)

        if (key.length === 0 || secret.length === 0) {
            root.editError = qsTr("API key and secret are required.")
            return
        }
        if (!isFinite(mult) || mult <= 0 || mult > 1000) {
            root.editError = qsTr("Lot multiplier must be between 0 and 1000.")
            return
        }

        if (root.editMode === "add") {
            const id = root.account.addFollowAccount(name, key, secret)
            if (id.length === 0) {
                root.editError = root.account.lastError
                return
            }
            root.pack.setAccountLotMultiplier(id, mult)
            root.restartPending = true
        } else if (root.editIsPrimary) {
            if (!root.account.savePrimaryAccount(name, key, secret)) {
                root.editError = root.account.lastError
                return
            }
            root.pack.setAccountLotMultiplier(root.editId, mult)
            root.restartPending = true
        } else {
            if (!root.account.updateFollowAccount(root.editId, name, key, secret)) {
                root.editError = root.account.lastError
                return
            }
            root.pack.setAccountLotMultiplier(root.editId, mult)
            root.restartPending = true
        }

        editDialog.close()
    }

    function requestDelete(row) {
        if (!row || row.isPrimary) {
            return
        }
        root.pendingDelete = row
        deleteConfirm.open()
    }

    PageHeader {
        Layout.fillWidth: true
        title: qsTr("Accounts")
        subtitle: qsTr("Bind multiple Gate.io API keys; each account follows the simulated account independently and keeps its own trade history.")

        MacButton {
            text: qsTr("Add account")
            primary: true
            onClicked: root.openAdd()
        }
    }

    Rectangle {
        Layout.fillWidth: true
        visible: root.restartPending
        implicitHeight: restartText.implicitHeight + 2 * Style.gapSmall
        radius: Style.radius
        color: Style.controlBackground
        border.width: 1
        border.color: Style.warning

        SelectableText {
            id: restartText
            anchors.fill: parent
            anchors.margins: Style.gapSmall
            text: qsTr("Account credentials changed. Close and reopen the client to start the updated account stacks (follow switches and lot multipliers already apply live).")
            color: Style.warning
            font.pixelSize: Style.fontSizeSmall
            wrapMode: TextEdit.Wrap
        }
    }

    SelectableText {
        Layout.fillWidth: true
        visible: root.testMessage.length > 0
        text: root.testMessage.length > 0 && root.testAccountName.length > 0
              ? qsTr("%1: %2").arg(root.testAccountName).arg(root.testMessage)
              : root.testMessage
        color: root.testOk ? Style.success : Style.warning
        font.pixelSize: Style.fontSizeSmall
        wrapMode: TextEdit.Wrap
    }

    Flickable {
        Layout.fillWidth: true
        Layout.fillHeight: true
        contentWidth: width
        contentHeight: list.implicitHeight
        clip: true

        ColumnLayout {
            id: list
            width: parent.width
            spacing: Style.gap

            Repeater {
                model: root.rows

                delegate: Rectangle {
                    id: accountCard
                    Layout.fillWidth: true
                    implicitHeight: cardBody.implicitHeight + 2 * Style.pad
                    radius: Style.radius
                    color: Style.contentBackground
                    border.width: 1
                    border.color: Style.separator

                    ColumnLayout {
                        id: cardBody
                        anchors.fill: parent
                        anchors.margins: Style.pad
                        spacing: Style.gapSmall

                        RowLayout {
                            Layout.fillWidth: true
                            spacing: Style.gapSmall

                            SelectableText {
                                text: modelData.name
                                color: Style.text
                                font.pixelSize: Style.fontSize
                                font.weight: Font.DemiBold
                            }

                            StatusPill {
                                text: modelData.isPrimary
                                      ? qsTr("PRIMARY") : qsTr("FOLLOWER")
                                tone: modelData.isPrimary ? "live" : "neutral"
                                compact: true
                            }

                            StatusPill {
                                text: root.followEnabled(modelData.id)
                                      ? qsTr("FOLLOWING") : qsTr("PAUSED")
                                tone: root.followEnabled(modelData.id)
                                      ? "live" : "neutral"
                                compact: true
                            }

                            Item { Layout.fillWidth: true }

                            SelectableText {
                                text: "127.0.0.1:" + modelData.port
                                color: Style.tertiaryText
                                font.pixelSize: 10
                                font.family: Style.monoFamily
                            }
                        }

                        RowLayout {
                            Layout.fillWidth: true
                            spacing: Style.gapLarge

                            SelectableText {
                                text: qsTr("API key %1").arg(root.maskKey(modelData.apiKey))
                                color: Style.secondaryText
                                font.pixelSize: Style.fontSizeSmall
                                font.family: Style.monoFamily
                            }

                            SelectableText {
                                text: root.controllerState(modelData)
                                color: modelData.controller
                                       && modelData.controller.connectionState
                                          === EngineController.Ready
                                       ? Style.success : Style.secondaryText
                                font.pixelSize: Style.fontSizeSmall
                            }

                            SelectableText {
                                text: qsTr("Lot ×%1").arg(
                                          root.multiplier(modelData.id).toFixed(2))
                                color: Style.secondaryText
                                font.pixelSize: Style.fontSizeSmall
                                font.family: Style.monoFamily
                            }

                            Item { Layout.fillWidth: true }
                        }

                        SelectableText {
                            Layout.fillWidth: true
                            text: root.followEnabled(modelData.id)
                                  ? qsTr("Follows new simulated opens, SL/TP changes and closes. Global Sync real / Reverse direction and member switches also apply.")
                                  : qsTr("Not following the simulated account. Enable Follow to mirror new opens.")
                            color: Style.tertiaryText
                            font.pixelSize: Style.fontSizeSmall
                            wrapMode: TextEdit.Wrap
                        }

                        RowLayout {
                            Layout.fillWidth: true
                            spacing: Style.gapSmall

                            MacButton {
                                text: root.followEnabled(modelData.id)
                                      ? qsTr("Stop following")
                                      : qsTr("Follow")
                                destructive: root.followEnabled(modelData.id)
                                onClicked: root.requestFollow(
                                    modelData, !root.followEnabled(modelData.id))
                            }

                            MacButton {
                                text: qsTr("Test")
                                enabled: root.controller !== null
                                         && root.controller !== undefined
                                         && root.controller.connectionState
                                            === EngineController.Ready
                                         && !root.controller.accountTestInFlight
                                onClicked: root.testAccount(modelData)
                            }

                            MacButton {
                                text: qsTr("Edit")
                                onClicked: root.openEdit(modelData)
                            }

                            MacButton {
                                visible: !modelData.isPrimary
                                text: qsTr("Delete")
                                destructive: true
                                onClicked: root.requestDelete(modelData)
                            }

                            Item { Layout.fillWidth: true }
                        }
                    }
                }
            }
        }
    }

    /// Add / edit one account. Credentials go into the encrypted vault; the
    /// lot multiplier goes into the pack control file.
    Dialog {
        id: editDialog

        parent: Overlay.overlay
        modal: true
        focus: true
        closePolicy: Popup.CloseOnEscape
        standardButtons: Dialog.NoButton
        padding: Style.pad
        width: Math.min(parent ? parent.width - 2 * Style.pad : 440, 460)
        x: parent ? Math.round((parent.width - width) / 2) : 0
        y: parent ? Math.round((parent.height - height) / 2) : 0
        title: root.editMode === "add" ? qsTr("Add Gate account")
                                        : qsTr("Edit account")

        background: Rectangle {
            radius: Style.radiusLarge
            color: Style.contentBackground
            border.width: 1
            border.color: Style.controlBorder
        }

        contentItem: ColumnLayout {
            spacing: Style.gapSmall

            SelectableText {
                text: qsTr("Account name")
                color: Style.labelText
                font.pixelSize: Style.fontSizeSmall
            }
            MacTextField {
                id: nameField
                Layout.fillWidth: true
                placeholderText: qsTr("e.g. Gold account 2")
            }

            SelectableText {
                text: qsTr("API key")
                color: Style.labelText
                font.pixelSize: Style.fontSizeSmall
            }
            MacTextField {
                id: keyField
                Layout.fillWidth: true
                placeholderText: qsTr("Gate.io API key")
            }

            SelectableText {
                text: qsTr("API secret")
                color: Style.labelText
                font.pixelSize: Style.fontSizeSmall
            }
            MacTextField {
                id: secretField
                Layout.fillWidth: true
                echoMode: TextInput.Password
                placeholderText: qsTr("Gate.io API secret")
            }

            SelectableText {
                text: qsTr("Lot multiplier")
                color: Style.labelText
                font.pixelSize: Style.fontSizeSmall
            }
            MacTextField {
                id: multiplierField
                Layout.fillWidth: true
                placeholderText: "1.00"
            }
            SelectableText {
                Layout.fillWidth: true
                text: qsTr("Real quantity = simulated lots × multiplier, rounded to Gate's 0.01-lot step. Results below 0.01 lot are skipped, never upsized.")
                color: Style.tertiaryText
                font.pixelSize: Style.fontSizeSmall
                wrapMode: TextEdit.Wrap
            }

            SelectableText {
                Layout.fillWidth: true
                visible: root.editError.length > 0
                text: root.editError
                color: Style.danger
                font.pixelSize: Style.fontSizeSmall
                wrapMode: TextEdit.Wrap
            }
        }

        footer: RowLayout {
            spacing: Style.gapSmall

            Item { Layout.fillWidth: true }

            MacButton {
                text: qsTr("Cancel")
                onClicked: editDialog.close()
            }

            MacButton {
                text: qsTr("Save")
                primary: true
                onClicked: root.saveEdit()
            }
        }
    }

    ConfirmDialog {
        id: followConfirm
        title: qsTr("Enable following?")
        message: root.pendingFollow
                 ? qsTr("Let %1 follow the simulated account's opens, SL/TP changes and closes. Real money will be used on that Gate account. Global Sync real / Reverse direction and member switches also apply.")
                       .arg(root.pendingFollow.name)
                 : ""
        confirmText: qsTr("Follow")
        destructive: true
        onConfirmed: {
            if (root.pendingFollow && root.pack) {
                root.pack.setAccountEnabled(root.pendingFollow.id, true)
            }
            root.pendingFollow = null
        }
        onRejected: root.pendingFollow = null
    }

    ConfirmDialog {
        id: deleteConfirm
        title: qsTr("Delete account?")
        message: root.pendingDelete
                 ? qsTr("Remove %1 from this client? Its API key is forgotten; open positions on Gate are untouched and its trade history remains on disk.")
                       .arg(root.pendingDelete.name)
                 : ""
        confirmText: qsTr("Delete")
        destructive: true
        onConfirmed: {
            if (root.pendingDelete && root.account) {
                root.pack.removeAccount(root.pendingDelete.id)
                root.account.removeFollowAccount(root.pendingDelete.id)
                root.restartPending = true
            }
            root.pendingDelete = null
        }
        onRejected: root.pendingDelete = null
    }

    Connections {
        target: root.controller

        function onAccountTestFinished(ok, message) {
            root.testOk = ok
            root.testMessage = message
        }
    }
}
