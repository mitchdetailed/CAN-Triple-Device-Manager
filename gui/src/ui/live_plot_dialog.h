// "Live Plot" (Monitor Channels > Plot…): up to eight channels drawn against
// time as the device's value stream brings them, each in a lane of its own
// scaled to what it read in the window, so a speed in rpm and a flag in 0/1
// can be watched side by side. Non-modal; Pause holds the trace still, Save
// CSV… writes what it holds (model/plot_history.h keeps it).
#pragma once

#include <QDialog>
#include <QElapsedTimer>
#include <QHash>
#include <QWidget>

#include "../model/plot_history.h"
#include "../protocol/wire_structs.h"

class QComboBox;
class QLabel;
class QPushButton;
class QTimer;

namespace ct {

class Configuration;
class DeviceLink;

// The lanes, drawn from a PlotHistory it does not own.
class LivePlotWidget : public QWidget
{
    Q_OBJECT
public:
    explicit LivePlotWidget(const PlotHistory *history, QWidget *parent = nullptr);
    // Each lane's unit and decimal places, for its labels.
    void setLaneInfo(const QStringList &units, const QList<int> &decimals);
    // The moment the right edge shows; -1 follows the newest reading.
    void setRightEdgeMs(qint64 ms) { m_rightMs = ms; }
    QSize sizeHint() const override { return QSize(760, 420); }

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    const PlotHistory *m_history;
    QStringList m_units;
    QList<int> m_decimals;
    qint64 m_rightMs = -1;
};

class LivePlotDialog : public QDialog
{
    Q_OBJECT
public:
    static constexpr int kMaxLanes = 8;

    LivePlotDialog(DeviceLink *link, Configuration *config, const QStringList &channels,
                   QWidget *parent = nullptr);

    // The lanes: the first kMaxLanes of `names`, the ones the document maps.
    void setChannels(const QStringList &names);
    QStringList channels() const { return m_history.series(); }
    // Readings from the device's value stream (DeviceLink::signalValues): the
    // plotted channels' are added, unless paused.
    void addValues(const QList<ct::SignalValueEntry> &values);
    const PlotHistory &history() const { return m_history; }
    bool isPaused() const { return m_paused; }
    void setPaused(bool paused);

private:
    void remap(); // the plotted channels' signal indices, from the document's mapping
    void onChooseChannels();
    void onSaveCsv();
    void updateInfo();

    DeviceLink *m_link;
    Configuration *m_config;
    PlotHistory m_history;
    LivePlotWidget *m_plot = nullptr;
    QHash<int, int> m_signalToSeries; // device signal idx -> lane
    QStringList m_unmapped;           // chosen channels the document does not map
    QElapsedTimer m_clock;
    QTimer *m_repaint = nullptr;
    bool m_paused = false;
    QPushButton *m_pauseButton = nullptr;
    QComboBox *m_windowCombo = nullptr;
    QLabel *m_info = nullptr;
};

} // namespace ct
