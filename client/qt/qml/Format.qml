pragma Singleton

import QtQuick

/// One formatting vocabulary for the whole client.
///
/// Pages used to carry private `toFixed` helpers with drifting decimals and
/// four different ways to render "no value". These functions centralise:
/// 1. the dash for absent values (never 0.00 for "not reported"),
/// 2. thousands grouping for money and prices,
/// 3. sign handling for PnL (the engine reports signed numbers, the UI
///    should show the sign instead of leaving the operator to compare),
/// 4. relative ages for freshness labels.
QtObject {
    /// The single "absent" glyph. A real zero must be formatted as 0.00, so
    /// callers never have to guess whether a value is missing.
    readonly property string dash: "—"

    /// True only for a finite JS number. Strings, null and undefined are
    /// treated as absent rather than coerced, because Qt can deliver JSON
    /// numbers as strings in some payloads and `Number("")` would print 0.
    function has(value) {
        return typeof value === "number" && isFinite(value)
    }

    /// Beijing (UTC+8) calendar-day key ("yyyy-MM-dd") for an epoch-ms stamp.
    /// The operator's accounting day rolls at 00:00 CST. Shifting by eight
    /// hours and taking the UTC date part keeps the key in Beijing regardless
    /// of the machine's configured timezone. An absent or non-positive stamp
    /// yields "" so callers drop the row instead of inventing a day.
    function beijingDayKey(milliseconds) {
        if (!has(milliseconds) || milliseconds <= 0) {
            return ""
        }
        return new Date(milliseconds + 8 * 3600 * 1000)
                .toISOString().slice(0, 10)
    }

    /// Insert thousands separators into an already fixed-point string,
    /// preserving the sign and the decimal part.
    function group(text) {
        const negative = text.charAt(0) === "-"
        const body = negative ? text.substring(1) : text
        const dot = body.indexOf(".")
        const whole = dot < 0 ? body : body.substring(0, dot)
        const fraction = dot < 0 ? "" : body.substring(dot)
        let grouped = ""
        for (let i = 0; i < whole.length; ++i) {
            if (i > 0 && 0 === (whole.length - i) % 3) {
                grouped += ","
            }
            grouped += whole.charAt(i)
        }
        return (negative ? "-" : "") + grouped + fraction
    }

    function fixed(value, digits) {
        if (!has(value)) {
            return dash
        }
        return group(Number(value).toFixed(digits))
    }

    /// Money and two-decimal prices. 3644.8 -> "3,644.80".
    function money(value) {
        return fixed(value, 2)
    }

    /// Fees use four decimals: they are rounded UP to 0.0001 USDT at the
    /// source, and two decimals would read a 0.0073 fee as 0.01.
    function fee(value) {
        return fixed(value, 4)
    }

    /// Price with an adaptive precision: large instruments keep cents, small
    /// ones keep enough significant digits to avoid showing a flat 0.00.
    function price(value) {
        if (!has(value)) {
            return dash
        }
        const magnitude = Math.abs(value)
        if (magnitude >= 1.0) {
            return fixed(value, 2)
        }
        if (magnitude >= 0.01) {
            return fixed(value, 4)
        }
        return fixed(value, 8)
    }

    /// Quantity trimmed to at most `digits` decimals (default six), without
    /// trailing zeros. The dashboard passes 4: a raw contract count from a
    /// legacy position otherwise renders as 0.59962293187056.
    function qty(value, digits) {
        if (!has(value)) {
            return dash
        }
        const places = undefined === digits ? 6 : digits
        let text = Number(value).toFixed(places)
        while (text.indexOf(".") >= 0 && text.endsWith("0")) {
            text = text.substring(0, text.length - 1)
        }
        if (text.endsWith(".")) {
            text = text.substring(0, text.length - 1)
        }
        return group(text)
    }

    /// Signed two-decimal value with an explicit plus for positive numbers.
    function signed(value, digits) {
        if (!has(value)) {
            return dash
        }
        const places = undefined === digits ? 2 : digits
        const text = fixed(Math.abs(value), places)
        if (value > 0) {
            return "+" + text
        }
        if (value < 0) {
            return "-" + text
        }
        return text
    }

    /// Percentage with a sign, for PnL and change figures.
    function percent(value, digits) {
        if (!has(value)) {
            return dash
        }
        return signed(value, undefined === digits ? 2 : digits) + "%"
    }

    /// Relative age for freshness labels: "now", "3s", "2m", "4h", "2d".
    function age(milliseconds) {
        if (!has(milliseconds) || milliseconds < 0) {
            return dash
        }
        const seconds = Math.floor(milliseconds / 1000)
        if (seconds < 1) {
            return "now"
        }
        if (seconds < 60) {
            return seconds + "s"
        }
        const minutes = Math.floor(seconds / 60)
        if (minutes < 60) {
            return minutes + "m"
        }
        const hours = Math.floor(minutes / 60)
        if (hours < 24) {
            return hours + "h"
        }
        return Math.floor(hours / 24) + "d"
    }

    /// Wall-clock time of an epoch-millisecond stamp.
    function time(milliseconds) {
        if (!has(milliseconds) || milliseconds <= 0) {
            return dash
        }
        return Qt.formatTime(new Date(milliseconds), "hh:mm:ss")
    }

    /// Full local date and time, used by tooltips and detail dialogs.
    function dateTime(milliseconds) {
        if (!has(milliseconds) || milliseconds <= 0) {
            return dash
        }
        return Qt.formatDateTime(new Date(milliseconds), "yyyy-MM-dd hh:mm:ss")
    }
}
