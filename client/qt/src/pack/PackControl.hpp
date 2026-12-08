#pragma once

#include <QObject>
#include <QString>
#include <QTimer>
#include <QtQml/qqmlregistration.h>

namespace pulse::client
{

/// File bridge for the XAU strategy pack's operator switches.
///
/// The executor lives in the gold-trader-mind repository and watches
/// `<repo>/data/xau_pack/control.json`. QML has no file I/O, so the Dashboard
/// checkboxes go through this object: it reads the file at construction,
/// rewrites it atomically on every toggle, and polls it so a change made by
/// the executor's CLI or the GT desktop app is reflected here as well.
///
/// Both switches default OFF. `syncReal` mirrors orders onto the REAL account
/// (8081); the dashboard asks for confirmation before enabling it.
class PackControl : public QObject
{
    Q_OBJECT
    QML_ELEMENT

    Q_PROPERTY(bool reverse READ reverse WRITE setReverse NOTIFY changed)
    Q_PROPERTY(bool syncReal READ syncReal WRITE setSyncReal NOTIFY changed)
    /// Absolute path of the control file (shown as a tooltip).
    Q_PROPERTY(QString path READ path CONSTANT)
    /// Last read/write error, empty when healthy.
    Q_PROPERTY(QString lastError READ lastError NOTIFY changed)

  public:
    explicit PackControl(QObject *parent = nullptr);

    [[nodiscard]] bool reverse() const { return m_reverse; }
    [[nodiscard]] bool syncReal() const { return m_syncReal; }
    void setReverse(bool enabled);
    void setSyncReal(bool enabled);

    [[nodiscard]] QString path() const { return m_path; }
    [[nodiscard]] QString lastError() const { return m_lastError; }

  signals:
    void changed();

  private:
    /// Read the file and update the properties when they differ.
    void load();
    /// Write the current values atomically. Returns false with lastError set.
    [[nodiscard]] bool save();
    void setError(const QString &message);

    QString m_path;
    bool m_reverse{false};
    bool m_syncReal{false};
    QString m_lastError;
    QTimer m_pollTimer;
};

} // namespace pulse::client
