// "Monitor Channels" (Online > Monitor Channels, F3) — live grid of channel
// values fed by the device's always-on value stream. Non-modal.
//
// With device firmware 1.0.12 the grid also OVERRIDES: an Override tick and an
// editor per channel pin that channel on the device at the editor's value
// (CMD_SET_OVERRIDE), so transmit messages, conditions and calculations run
// against a made-up reading. The dialog is the override's only owner: it
// refreshes the device's lease every second while anything is pinned, and
// closing it releases everything. The device releases them itself a few
// seconds after the dialog's last word (OVERRIDE_LEASE_MS), which is what
// makes a pulled cable safe. Device channels — written by the hardware — get
// no tick. On older firmware the two columns stay hidden.
#pragma once

#include <QDialog>
#include <QElapsedTimer>
#include <QHash>
#include <QMap>
#include <QPointer>
#include <QSet>

#include "../model/channel.h"
#include "../model/configuration.h"
#include "../protocol/device_link.h"
#include "../protocol/hardware.h"

#include <optional>

class QCloseEvent;
class QLabel;
class QPushButton;
class QTableWidget;
class QTableWidgetItem;
class QTimer;

namespace ct {

class LivePlotDialog;

class MonitorChannelsDialog : public QDialog
{
    Q_OBJECT
public:
    MonitorChannelsDialog(DeviceLink *link, Configuration *config, QWidget *parent = nullptr);

    // Rebuilds the channel rows from the current document mapping (call after
    // the configuration changes / is sent). Releases every override first:
    // the rows it belonged to are about to be replaced.
    void rebuild();

    // How many channels this dialog currently has pinned on the device.
    int overrideCount() const { return m_overriddenRows.size(); }

    // The connected unit's hardware report. The rows then leave out the device
    // channels that unit does not publish (DeviceHardware::
    // publishesDeviceChannel): a row that can only ever read 0 says something
    // false about the unit. Without a report every row is shown. Rebuilds only
    // when that changes which rows there are.
    void setUnitHardware(const std::optional<DeviceHardware> &hardware);

protected:
    // Closing releases every override on the device, then the lease stops.
    void closeEvent(QCloseEvent *event) override;

private:
    void onSignalValues(const QList<ct::SignalValueEntry> &values);
    void onStaleTick(); // grays out rows not updated within ~2 s
    // The channel selection: Select Channels… opens the picker; the grid is
    // then REBUILT with the chosen rows first, in the chosen order
    // (rebuildRows), and applyChannelSelection() hides the rest. The latter
    // also runs whenever an override is ticked or released, because a pinned
    // row is exempt from hiding.
    void onSelectChannels();
    // Plot…: the live plot (live_plot_dialog.h), opened on the channels it
    // plotted last, else the first of this grid's selection; raised when open.
    void onPlot();
    // Whether the unit whose report this dialog holds publishes the named
    // channel; true for every channel when it holds none.
    bool unitPublishes(const QString &channelName) const;
    void applyChannelSelection();
    // The body of rebuild(). keepOverrides carries the pinned channels across
    // by signal index — right only while the MAPPING is unchanged, i.e. the
    // rows are being rebuilt for a new selection and not for a new document.
    void rebuildRows(bool keepOverrides);
    void setEditorValue(int row, double value);

    // Overrides. The probe sends one lease command: older firmware answers
    // "unknown command", and the columns stay hidden.
    void probeOverrideSupport();
    void onOverrideToggled(QTableWidgetItem *item);
    void sendOverride(int row);
    void onLeaseTick();
    void clearAllOverrides(bool tellDevice);
    void updateOverrideSummary();
    QWidget *makeOverrideEditor(const Channel &ch, int row);
    double editorValue(int row) const;

    DeviceLink *m_link;
    Configuration *m_config;
    std::optional<DeviceHardware> m_unitHardware; // see setUnitHardware
    QTableWidget *m_table;
    QLabel *m_infoLabel;
    QPushButton *m_selectButton = nullptr;
    QPushButton *m_showAllButton = nullptr;
    QPushButton *m_plotButton = nullptr;
    QPointer<LivePlotDialog> m_plotDialog;
    QLabel *m_selectionLabel = nullptr;  // "Showing 13 of 240 channels"
    QStringList m_selection;             // chosen names in display order; empty = all
    QList<Channel> m_channels;           // every channel the grid maps, for the picker
    QTimer *m_staleTimer;
    QPushButton *m_clearOverridesButton = nullptr;
    QTimer *m_leaseTimer = nullptr;
    QHash<int, int> m_signalToRow;        // device signal idx -> table row
    QHash<int, int> m_rowToSignal;        // table row -> device signal idx
    QHash<int, qint64> m_lastUpdateMs;    // device signal idx -> ms timestamp
    QHash<int, QString> m_signalUnits;    // device signal idx -> unit suffix
    QHash<int, int> m_signalDecimals;     // device signal idx -> decimal places
    // Only signals whose channel is enumerated (Channel::enumLabels non-empty)
    // have an entry, so the per-update lookup misses cheaply for the rest.
    QHash<int, QMap<int, QString>> m_signalEnumLabels;
    QSet<int> m_overriddenRows;           // rows pinned on the device right now
    bool m_overridesSupported = false;
    bool m_overrideProbeDone = false;
    bool m_updatingChecks = false;        // guards itemChanged while the code ticks boxes
    QElapsedTimer m_clock;
};

} // namespace ct
