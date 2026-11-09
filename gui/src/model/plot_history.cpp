#include "plot_history.h"

#include <QMap>

#include <algorithm>

namespace ct {

void PlotHistory::setSeries(const QStringList &names)
{
    m_names = names;
    m_points = QVector<QVector<Point>>(names.size());
    m_latestMs = -1;
}

void PlotHistory::setWindowMs(qint64 ms)
{
    m_windowMs = qMax<qint64>(1000, ms);
    for (int i = 0; i < m_points.size(); ++i)
        prune(i);
}

void PlotHistory::append(int series, qint64 ms, double value)
{
    if (series < 0 || series >= m_points.size())
        return;
    QVector<Point> &points = m_points[series];
    if (!points.isEmpty() && ms < points.last().ms)
        return;
    points.append(Point{ms, value});
    if (ms > m_latestMs) {
        m_latestMs = ms;
        for (int i = 0; i < m_points.size(); ++i)
            prune(i);
    } else {
        prune(series);
    }
}

// Behind the newest reading of ANY channel, so a channel that has gone quiet
// empties as the others move on, as its lane on the screen does.
void PlotHistory::prune(int series)
{
    QVector<Point> &points = m_points[series];
    const qint64 oldest = m_latestMs - m_windowMs;
    int drop = 0;
    while (drop < points.size() && points[drop].ms < oldest)
        ++drop;
    drop = qMax(drop, int(points.size()) - kMaxPoints);
    if (drop > 0)
        points.remove(0, drop);
}

const QVector<PlotHistory::Point> &PlotHistory::points(int series) const
{
    static const QVector<Point> kNone;
    return series >= 0 && series < m_points.size() ? m_points[series] : kNone;
}

bool PlotHistory::range(int series, qint64 fromMs, double *lo, double *hi) const
{
    bool any = false;
    for (const Point &p : points(series)) {
        if (p.ms < fromMs)
            continue;
        if (!any) {
            *lo = *hi = p.value;
            any = true;
        } else {
            *lo = std::min(*lo, p.value);
            *hi = std::max(*hi, p.value);
        }
    }
    return any;
}

QString PlotHistory::toCsv() const
{
    // Every moment any channel has a reading, and each channel's reading then.
    QMap<qint64, QVector<QString>> rows;
    for (int s = 0; s < m_points.size(); ++s)
        for (const Point &p : m_points[s]) {
            QVector<QString> &row = rows[p.ms];
            if (row.isEmpty())
                row.resize(m_points.size());
            row[s] = QString::number(p.value, 'g', 10);
        }
    const auto field = [](QString text) {
        if (text.contains(QLatin1Char(',')) || text.contains(QLatin1Char('"'))) {
            text.replace(QLatin1Char('"'), QStringLiteral("\"\""));
            text = QLatin1Char('"') + text + QLatin1Char('"');
        }
        return text;
    };
    QStringList lines;
    QStringList header{QStringLiteral("Time (s)")};
    for (const QString &name : m_names)
        header << field(name);
    lines << header.join(QLatin1Char(','));
    const qint64 first = rows.isEmpty() ? 0 : rows.firstKey();
    for (auto it = rows.constBegin(); it != rows.constEnd(); ++it) {
        QStringList line{QString::number(double(it.key() - first) / 1000.0, 'f', 3)};
        for (const QString &v : it.value())
            line << v;
        lines << line.join(QLatin1Char(','));
    }
    return lines.join(QLatin1Char('\n')) + QLatin1Char('\n');
}

void PlotHistory::clear()
{
    for (QVector<Point> &points : m_points)
        points.clear();
    m_latestMs = -1;
}

} // namespace ct
