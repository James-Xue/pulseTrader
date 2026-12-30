pragma Singleton

import QtQuick

/// macOS-like design tokens with a light and a dark variant.
///
/// The application runs on the Basic Controls style, which draws almost
/// nothing, so every colour, radius and type size in the UI comes from here.
/// `dark` is a normal (writable) property: the title-bar toggle flips it and
/// every binding re-evaluates, so the whole UI re-themes without a restart.
QtObject {
    /// Dark is the default; Main.qml restores the saved choice at startup.
    property bool dark: true

    // -- Surfaces -----------------------------------------------------------
    // macOS dark elevation: the window is darkest, cards lift above it, and
    // controls sit a step above the cards. Cards stay a step below the sidebar
    // so the two large surfaces stay distinct, and #242427 keeps danger text
    // (#FF453A) at 4.5:1 on cards (WCAG AA).
    readonly property color windowBackground: dark ? "#1E1E1E" : "#ECECEC"
    readonly property color sidebarBackground: dark ? "#252528" : "#E4E4E7"
    readonly property color contentBackground: dark ? "#242427" : "#FFFFFF"
    readonly property color controlBackground: dark ? "#2C2C2E" : "#FFFFFF"
    readonly property color controlBackgroundHover: dark ? "#3A3A3C" : "#F7F7F8"
    readonly property color controlBackgroundPressed: dark ? "#48484A" : "#E8E8EA"

    // -- Lines and text -----------------------------------------------------
    readonly property color separator: dark ? "#3A3A3C" : "#D1D1D6"
    readonly property color controlBorder: dark ? "#48484A" : "#C7C7CC"
    readonly property color text: dark ? "#F5F5F7" : "#1D1D1F"
    readonly property color secondaryText: dark ? "#A1A1A6" : "#6E6E73"
    readonly property color tertiaryText: dark ? "#7C7C82" : "#8E8E93"

    /// Contrast-safe role for table headers, field labels and helper copy.
    /// `tertiaryText` is reserved for genuinely secondary metadata, because it
    /// falls below 4.5:1 for small text on the card surfaces.
    readonly property color labelText: dark ? "#B8B8BE" : "#5A5A5F"

    // -- Accents ------------------------------------------------------------
    // Light mode uses the darker system variants that stay legible on white;
    // dark mode uses the brighter dark-appearance variants.
    readonly property color accent: dark ? "#0A84FF" : "#007AFF"
    readonly property color accentPressed: dark ? "#0069D9" : "#0062CC"
    readonly property color selection: dark ? "#0A84FF" : "#007AFF"
    readonly property color success: dark ? "#30D158" : "#30A46C"
    readonly property color warning: dark ? "#FFD60A" : "#E5A000"
    readonly property color danger: dark ? "#FF453A" : "#D70015"

    // -- Engine identity ----------------------------------------------------
    //
    // Main.qml binds `mode` to the connected engine ("live" | "testnet" |
    // "paper"). Every surface that must be unmistakable uses modeColor /
    // modeTint rather than a local hardcoded colour, so the paper badge in the
    // title bar, the page-header pill and the window accent stay in sync.
    property string mode: "live"
    readonly property color modeLive: dark ? "#FF6961" : "#D70015"
    readonly property color modeTestnet: dark ? "#FFB340" : "#B25000"
    readonly property color modePaper: dark ? "#A78BFA" : "#6E3BD8"
    readonly property color modeColor: "paper" === mode ? modePaper
                                     : ("testnet" === mode ? modeTestnet
                                                           : modeLive)
    readonly property color modeTint: Qt.rgba(modeColor.r, modeColor.g,
                                              modeColor.b, dark ? 0.18 : 0.10)

    // -- Interaction states -------------------------------------------------
    readonly property color focusRing: accent
    readonly property color hoverRow: dark ? Qt.rgba(1, 1, 1, 0.06)
                                           : Qt.rgba(0, 0, 0, 0.04)
    /// Zebra stripe for dense tables. One step above contentBackground: just
    /// enough contrast to trace a row across many columns, quiet enough that
    /// alternate rows do not compete with the data.
    readonly property color rowAlternate: dark ? "#2C2C2E" : "#F7F7F9"
    readonly property color disabledText: dark ? "#6E6E73" : "#AEAEB2"
    readonly property color disabledSurface: dark ? "#242426" : "#F2F2F7"
    readonly property color disabledBorder: dark ? "#3A3A3C" : "#D8D8DC"
    readonly property color warningSurface: dark ? "#3A3218" : "#FFF4D6"
    readonly property color dangerSurface: dark ? "#3A1F22" : "#FDE8E7"

    // -- Market direction ---------------------------------------------------
    //
    // Chinese markets colour rises red and falls green; western markets the
    // reverse. SettingsPage toggles `redUp`; Main.qml binds it to the saved
    // preference. Every price-direction and PnL colour goes through upColor /
    // downColor so one switch flips the whole UI.
    property bool redUp: true
    readonly property color upColor: redUp ? danger : success
    readonly property color downColor: redUp ? success : danger

    // -- Shape --------------------------------------------------------------
    readonly property int radiusSmall: 5
    readonly property int radius: 8
    readonly property int radiusLarge: 12

    /// Outer window corner radius (macOS uses roughly 10-12 px).
    readonly property int windowRadius: 10
    readonly property int hairline: 1

    // -- Spacing ------------------------------------------------------------
    readonly property int gapSmall: 6
    readonly property int gap: 12
    readonly property int gapLarge: 20
    readonly property int pad: 16

    // -- Type ---------------------------------------------------------------
    // No SF Pro on Linux; Noto Sans is the closest neutral grotesque and Qt
    // falls back to Noto Sans CJK for Chinese glyphs automatically.
    readonly property string fontFamily: "Noto Sans"
    /// Tabular figures for prices, quantities and PnL rows so columns line up.
    readonly property string monoFamily: "monospace"
    readonly property int fontSizeSmall: 11
    readonly property int fontSize: 13
    readonly property int fontSizeLarge: 15
    readonly property int titleSize: 20
    readonly property int sectionTitleSize: 13

    // -- Chrome -------------------------------------------------------------
    readonly property int titleBarHeight: 38
    readonly property int sidebarWidth: 208
    /// Icon-only rail: 32 px pill inside a 12 px gutter on each side.
    readonly property int sidebarCollapsedWidth: 56
    readonly property int rowHeight: 34
}
