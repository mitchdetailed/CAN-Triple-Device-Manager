// The recent values of the channels a live plot draws (ui/live_plot_dialog.h):
// for each channel, its readings in the order they arrived, each stamped with
// the milliseconds of the session clock it arrived at. Kept to the plot's time
// window behind the newest reading and to kMaxPoints a channel, so a plot left
// open all day holds minutes, not hours.
//
// Model code with no widgets, so the arithmetic the plot depends on - what is
// in the window, the span a lane scales to, the CSV a Save writes - is tested
// on its own.
#pragma once

#include <QString>
#include <QStringList>
#include <QVector>

namespace ct {

class PlotHistory
{
public:
    struct Point {
        qint64 ms = 0;
        double value = 0.0;
    };

    // Most readings one channel keeps, whatever the window: five minutes of a
    // 100 Hz stream.
    static constexpr int kMaxPoints = 30000;

    // The channels, in lane order. Clears every reading.
    void setSeries(const QStringList &names);
    QStringList series() const { return m_names; }

    // How far behind the newest reading a reading is kept, in ms (>= 1000).
    void setWindowMs(qint64 ms);
    qint64 windowMs() const { return m_windowMs; }

    // A reading of channel `series` at `ms`. Older readings fall out of the
    // window as this one arrives. A reading stamped before the channel's last
    // is dropped: a lane is drawn in time order.
    void append(int series, qint64 ms, double value);

    const QVector<Point> &points(int series) const;
    // The newest stamp of any channel; -1 before the first reading.
    qint64 latestMs() const { return m_latestMs; }

    // The span of channel `series`'s readings at or after `fromMs`. False
    // when it has none there.
    bool range(int series, qint64 fromMs, double *lo, double *hi) const;

    // Every reading as CSV: a header "Time (s)" and the channel names, then a
    // row for each moment any channel has a reading, its time in seconds from
    // the first, a channel without a reading at that moment left empty.
    QString toCsv() const;

    void clear();

private:
    void prune(int series);

    QStringList m_names;
    QVector<QVector<Point>> m_points;
    qint64 m_windowMs = 30000;
    qint64 m_latestMs = -1;
};

} // namespace ct
