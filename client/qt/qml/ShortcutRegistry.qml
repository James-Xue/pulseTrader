pragma Singleton

import QtQuick
import QtCore

/// One source of truth for every configurable keyboard shortcut.
///
/// The window's Shortcut objects bind their `sequence` to `bindings[id]`, and
/// the Settings page edits the same map, so a rebind takes effect immediately
/// and survives a restart. Overrides are stored as one JSON object under
/// [shortcuts] overridesJson; an empty string means "disabled", while a
/// missing key means "use the default".
///
/// While the capture dialog is open, `capturing` is true and every global
/// Shortcut disables itself: otherwise pressing the combination being captured
/// (Ctrl+B, say) would trigger the old action instead of reaching the dialog.
///
/// The root is an invisible Item rather than QtObject because QtObject has no
/// default property, and the Settings store below must be a child object.
Item {
    id: root

    visible: false
    width: 0
    height: 0

    /// Every action the client can bind. `sequence` is the default; ids are
    /// stable and are the persistence key, so never rename one without a
    /// migration. Order here is the order the Settings page renders.
    readonly property var actions: [
        { id: "nav.dashboard", category: qsTr("Navigation"),
          label: qsTr("Go to Dashboard"), sequence: "Ctrl+1" },
        { id: "nav.positions", category: qsTr("Navigation"),
          label: qsTr("Go to Positions"), sequence: "Ctrl+2" },
        { id: "nav.orders", category: qsTr("Navigation"),
          label: qsTr("Go to Orders"), sequence: "Ctrl+3" },
        { id: "nav.signals", category: qsTr("Navigation"),
          label: qsTr("Go to Signals"), sequence: "Ctrl+4" },
        { id: "nav.market", category: qsTr("Navigation"),
          label: qsTr("Go to Market"), sequence: "Ctrl+5" },
        { id: "nav.gold", category: qsTr("Navigation"),
          label: qsTr("Go to Gold Traders"), sequence: "Ctrl+6" },
        { id: "nav.team", category: qsTr("Navigation"),
          label: qsTr("Go to Team"), sequence: "Ctrl+7" },
        { id: "nav.accounts", category: qsTr("Navigation"),
          label: qsTr("Go to Accounts"), sequence: "Ctrl+9" },
        { id: "nav.settings", category: qsTr("Navigation"),
          label: qsTr("Go to Settings"), sequence: "Ctrl+8" },
        { id: "app.toggleSidebar", category: qsTr("Window"),
          label: qsTr("Collapse or expand the sidebar"), sequence: "Ctrl+B" },
        { id: "app.nextPage", category: qsTr("Window"),
          label: qsTr("Next page"), sequence: "Ctrl+Tab" },
        { id: "app.previousPage", category: qsTr("Window"),
          label: qsTr("Previous page"), sequence: "Ctrl+Shift+Tab" },
        { id: "data.refresh", category: qsTr("Data"),
          label: qsTr("Refresh all data"), sequence: "F5" },
        { id: "app.openSettings", category: qsTr("Window"),
          label: qsTr("Open the Settings page"), sequence: "Ctrl+," },
        { id: "view.toggleTheme", category: qsTr("View"),
          label: qsTr("Toggle dark mode"), sequence: "Ctrl+Shift+D" },
        { id: "view.toggleLanguage", category: qsTr("View"),
          label: qsTr("Toggle interface language"), sequence: "Ctrl+Shift+L" }
    ]

    /// User overrides loaded from the store. Missing id = default; "" = off.
    property var overrides: ({})
    /// Effective id -> sequence map the window and the Settings page bind to.
    property var bindings: ({})
    /// True while the capture dialog owns the keyboard.
    property bool capturing: false

    signal changed()

    Settings {
        id: store
        category: "shortcuts"
        property string overridesJson: "{}"
    }

    Component.onCompleted: root.reload()

    function reload() {
        let parsed = ({})
        try {
            parsed = JSON.parse(store.overridesJson) || ({})
        } catch (error) {
            // A corrupt or hand-edited value must never leave the user with
            // no working shortcuts: fall back to the defaults.
            parsed = ({})
        }
        root.overrides = parsed
        root.rebuild()
    }

    function rebuild() {
        const map = ({})
        for (let i = 0; i < root.actions.length; ++i) {
            const action = root.actions[i]
            map[action.id] = root.overrides.hasOwnProperty(action.id)
                            ? root.overrides[action.id] : action.sequence
        }
        root.bindings = map
    }

    function persist() {
        store.overridesJson = JSON.stringify(root.overrides)
        root.rebuild()
        root.changed()
    }

    function actionById(id) {
        for (let i = 0; i < root.actions.length; ++i) {
            if (root.actions[i].id === id) {
                return root.actions[i]
            }
        }
        return null
    }

    function effectiveSequence(id) {
        return root.bindings[id] || ""
    }

    function defaultSequence(id) {
        const action = root.actionById(id)
        return action ? action.sequence : ""
    }

    function isOverridden(id) {
        return root.overrides.hasOwnProperty(id)
    }

    function hasAnyOverride() {
        for (const key in root.overrides) {
            return true
        }
        return false
    }

    /// Bind `id` to `sequence`. Returns "" on success, or the label of the
    /// action that already owns this combination. Exact comparison is enough:
    /// every sequence comes from a canonical builder (Ctrl, Alt, Shift, Meta
    /// order) or from the defaults above.
    function setBinding(id, sequence) {
        for (const key in root.bindings) {
            if (key !== id && root.bindings[key] === sequence) {
                const owner = root.actionById(key)
                return owner ? owner.label : key
            }
        }
        root.overrides[id] = sequence
        root.persist()
        return ""
    }

    /// Disable the shortcut without forgetting the default.
    function clearBinding(id) {
        root.overrides[id] = ""
        root.persist()
    }

    /// Drop the override so the default applies again.
    function resetBinding(id) {
        delete root.overrides[id]
        root.persist()
    }

    function resetAll() {
        root.overrides = ({})
        root.persist()
    }
}
