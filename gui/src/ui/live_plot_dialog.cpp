#include "live_plot_dialog.h"

#include <QComboBox>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QSaveFile>
#include <QSettings>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <climits>
#include <cmath>

#include "../model/channel_catalog.h"
#include "../model/configuration.h"
#include "../model/device_mapper.h"
#include "../protocol/device_link.h"
#include "monitor_channel_select_dialog.h"
#include "window_memory.h"

namespace ct {

namespace {

const char kChannelsKey[] = "livePlot/channels";
const char kWindowKey[] = "livePlot/windowMs";

// A lane's colour: distinct from its neighbours, and lightened on a dark
// theme so a blue line stays visible on a near-black ground.
QColor laneColor(int lane, bool dark)
{
    static const QColor kColors[] = {
        QColor(0x1f, 0x77, 0xb4), QColor(0xd6, 0x27, 0x28), QColor(0x2c, 0xa0, 0x2c),
        QColor(0xff, 0x7f, 0x0e), QColor(0x94, 0x67, 0xbd), QColor(0x8c, 0x56, 0x4b),
        QColor(0xe3, 0x77, 0xc2), QColor(0x17, 0xbe, 0xcf),
    };
    const QColor c = kColors[lane % 8];
    return dark ? c.lighter(150) : c;
}

// A tick spacing for the time axis that gives about six ticks across `spanMs`.
qint64 tickStepMs(qint64 spanMs)
{
    static const qint64 kSteps[] = { 500, 1000, 2000, 5000, 10000, 15000, 30000, 60000, 120000 };
    for (qint64 step : kSteps)
        if (spanMs / step <= 8)
            return step;
    return 300000;
}

} // namespace

// ------------------------------------------------------------------ the lanes

LivePlotWidget::LivePlotWidget(const PlotHistory *history, QWidget *parent)
    : QWidget(parent)
    , m_history(history)
{
    setMinimumSize(320, 160);
    setAutoFillBackground(false);
}

void LivePlotWidget::setLaneInfo(const QStringList &units, const QList<int> &decimals)
{
    m_units = units;
    m_decimals = decimals;
}

void LivePlotWidget::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    const QPalette pal = palette();
    p.fillRect(rect(), pal.base());
    const bool dark = pal.base().color().lightness() < 128;
    const QColor text = pal.text().color();
    // From the text colour rather than the palette's mid tone, which all but
    // vanishes on a dark theme: faint for the grid, dimmed for the spans.
    QColor grid = text;
    grid.setAlpha(45);
    QColor dim = text;
    dim.setAlpha(150);

    const QStringList names = m_history->series();
    const QFontMetrics fm(font());
    const int bottom = fm.height() + 8;  // the time axis
    const int labelWidth = std::min(190, std::max(120, width() / 4));
    const QRect plotArea(labelWidth, 4, width() - labelWidth - 8, height() - bottom - 4);
    if (names.isEmpty() || plotArea.width() < 20 || plotArea.height() < 20) {
        p.setPen(text);
        p.drawText(rect(), Qt::AlignCenter,
                   tr("No channels - press Channels… to choose up to %1")
                       .arg(LivePlotDialog::kMaxLanes));
        return;
    }

    const qint64 window = m_history->windowMs();
    const qint64 right = m_rightMs >= 0 ? m_rightMs : std::max<qint64>(0, m_history->latestMs());
    const qint64 left = right - window;
    const auto xOf = [&](qint64 ms) {
        return plotArea.left() + double(ms - left) / double(window) * plotArea.width();
    };

    // The time axis: seconds before the right edge, which is now while running.
    p.setPen(grid);
    const qint64 step = tickStepMs(window);
    for (qint64 back = 0; back <= window; back += step) {
        const double x = xOf(right - back);
        p.drawLine(QPointF(x, plotArea.top()), QPointF(x, plotArea.bottom()));
        p.save();
        p.setPen(text);
        const QString label = back == 0 ? tr("0 s")
                                        : QStringLiteral("-%1 s").arg(double(back) / 1000.0, 0, 'g', 4);
        const int w = fm.horizontalAdvance(label);
        p.drawText(QPointF(std::clamp(x - w / 2.0, double(plotArea.left()),
                                      double(plotArea.right() - w)),
                           plotArea.bottom() + fm.ascent() + 4),
                   label);
        p.restore();
    }

    const int lanes = names.size();
    const double laneHeight = double(plotArea.height()) / lanes;
    for (int lane = 0; lane < lanes; ++lane) {
        const double top = plotArea.top() + lane * laneHeight;
        const QRectF laneRect(plotArea.left(), top, plotArea.width(), laneHeight);
        const QColor color = laneColor(lane, dark);
        p.setPen(grid);
        if (lane > 0)
            p.drawLine(QPointF(0, top), QPointF(width(), top));

        const int decimals = lane < m_decimals.size() ? m_decimals[lane] : 2;
        const QString unit = lane < m_units.size() ? m_units[lane] : QString();
        const QVector<PlotHistory::Point> &points = m_history->points(lane);

        // The label: the name, the newest reading, the lane's span.
        p.setPen(color);
        QFont bold = font();
        bold.setBold(true);
        p.setFont(bold);
        const QRectF labelRect(4, top + 2, labelWidth - 8, laneHeight - 4);
        p.drawText(labelRect, Qt::AlignLeft | Qt::AlignTop,
                   QFontMetrics(bold).elidedText(names[lane], Qt::ElideRight, int(labelRect.width())));
        p.setFont(font());
        p.setPen(text);
        if (!points.isEmpty() && laneHeight >= 2.2 * fm.height()) {
            const QString now = QString::number(points.last().value, 'f', decimals)
                                + (unit.isEmpty() ? QString() : QLatin1Char(' ') + unit);
            p.drawText(labelRect.adjusted(0, fm.height(), 0, 0), Qt::AlignLeft | Qt::AlignTop, now);
        }

        double lo = 0.0, hi = 0.0;
        if (!m_history->range(lane, left, &lo, &hi)) {
            p.setPen(dim);
            p.drawText(laneRect, Qt::AlignCenter, tr("no readings"));
            continue;
        }
        // The window's span under the name, where there is room for it: what
        // the lane is scaled to, so its height can be read.
        if (laneHeight >= 4.4 * fm.height()) {
            p.setPen(dim);
            p.drawText(labelRect, Qt::AlignLeft | Qt::AlignBottom,
                       tr("max %1\nmin %2")
                           .arg(QString::number(hi, 'f', decimals),
                                QString::number(lo, 'f', decimals)));
        }
        if (hi - lo < 1e-9) {
            const double pad = std::max(1.0, std::fabs(lo) * 0.05);
            lo -= pad;
            hi += pad;
        }
        const double inset = std::min(6.0, laneHeight / 6.0);
        const auto yOf = [&](double v) {
            return laneRect.bottom() - inset
                   - (v - lo) / (hi - lo) * (laneRect.height() - 2 * inset);
        };

        // The trace, a pixel column at a time where readings outnumber
        // pixels: each column's first, lowest, highest and last reading, so
        // a spike narrower than a pixel is still drawn.
        QPainterPath path;
        bool started = false;
        int column = INT_MIN;
        double first = 0, low = 0, high = 0, last = 0;
        const auto flush = [&]() {
            if (column == INT_MIN)
                return;
            const double x = column;
            for (double v : { first, low, high, last }) {
                const QPointF pt(x, yOf(v));
                if (!started) {
                    path.moveTo(pt);
                    started = true;
                } else {
                    path.lineTo(pt);
                }
            }
        };
        for (const PlotHistory::Point &pt : points) {
            if (pt.ms < left)
                continue;
            const int x = int(std::lround(xOf(pt.ms)));
            if (x != column) {
                flush();
                column = x;
                first = low = high = last = pt.value;
            } else {
                low = std::min(low, pt.value);
                high = std::max(high, pt.value);
                last = pt.value;
            }
        }
        flush();
        p.save();
        p.setClipRect(laneRect);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(QPen(color, 1.6));
        p.drawPath(path);
        p.restore();
    }
}

// ------------------------------------------------------------------ the dialog

LivePlotDialog::LivePlotDialog(DeviceLink *link, Configuration *config,
                               const QStringList &channels, QWidget *parent)
    : QDialog(parent)
    , m_link(link)
    , m_config(config)
{
    setWindowTitle(tr("Live Plot"));
    resize(820, 520);
    rememberWindowSize(this, QStringLiteral("livePlot"));
    m_clock.start();

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(8, 8, 8, 8);
    auto *controls = new QHBoxLayout;
    auto *choose = new QPushButton(tr("Channels…"), this);
    choose->setObjectName(QStringLiteral("plotChannels"));
    choose->setToolTip(tr("Choose up to %1 channels to plot, top to bottom.").arg(kMaxLanes));
    connect(choose, &QPushButton::clicked, this, &LivePlotDialog::onChooseChannels);
    controls->addWidget(choose);
    controls->addWidget(new QLabel(tr("Window:"), this));
    m_windowCombo = new QComboBox(this);
    m_windowCombo->setObjectName(QStringLiteral("plotWindow"));
    for (const auto &w : { qMakePair(tr("10 s"), 10000), qMakePair(tr("30 s"), 30000),
                           qMakePair(tr("1 min"), 60000), qMakePair(tr("5 min"), 300000) })
        m_windowCombo->addItem(w.first, w.second);
    const int savedWindow = QSettings().value(QLatin1String(kWindowKey), 30000).toInt();
    m_windowCombo->setCurrentIndex(std::max(0, m_windowCombo->findData(savedWindow)));
    m_history.setWindowMs(m_windowCombo->currentData().toInt());
    connect(m_windowCombo, &QComboBox::currentIndexChanged, this, [this]() {
        const int ms = m_windowCombo->currentData().toInt();
        m_history.setWindowMs(ms);
        QSettings().setValue(QLatin1String(kWindowKey), ms);
        m_plot->update();
    });
    controls->addWidget(m_windowCombo);
    m_pauseButton = new QPushButton(tr("Pause"), this);
    m_pauseButton->setObjectName(QStringLiteral("plotPause"));
    connect(m_pauseButton, &QPushButton::clicked, this, [this]() { setPaused(!m_paused); });
    controls->addWidget(m_pauseButton);
    auto *clear = new QPushButton(tr("Clear"), this);
    connect(clear, &QPushButton::clicked, this, [this]() {
        m_history.clear();
        m_plot->update();
    });
    controls->addWidget(clear);
    auto *save = new QPushButton(tr("Save CSV…"), this);
    save->setObjectName(QStringLiteral("plotSaveCsv"));
    connect(save, &QPushButton::clicked, this, &LivePlotDialog::onSaveCsv);
    controls->addWidget(save);
    controls->addStretch(1);
    layout->addLayout(controls);

    m_plot = new LivePlotWidget(&m_history, this);
    layout->addWidget(m_plot, 1);
    m_info = new QLabel(this);
    m_info->setWordWrap(true);
    layout->addWidget(m_info);

    // Twenty frames a second whatever the stream's rate: a repaint per batch
    // of readings would paint as often as the device talks.
    m_repaint = new QTimer(this);
    m_repaint->setInterval(50);
    connect(m_repaint, &QTimer::timeout, m_plot, qOverload<>(&QWidget::update));
    m_repaint->start();

    if (m_link)
        connect(m_link, &DeviceLink::signalValues, this, &LivePlotDialog::addValues);
    if (m_config)
        connect(m_config, &Configuration::documentReset, this, [this]() {
            setChannels(m_history.series() + m_unmapped);
        });
    setChannels(channels);
}

void LivePlotDialog::setChannels(const QStringList &names)
{
    QStringList chosen;
    for (const QString &n : names)
        if (!n.isEmpty() && !chosen.contains(n))
            chosen << n;
    m_history.setSeries(chosen.mid(0, kMaxLanes));
    QSettings().setValue(QLatin1String(kChannelsKey), m_history.series());
    remap();
}

void LivePlotDialog::remap()
{
    m_signalToSeries.clear();
    m_unmapped.clear();
    QStringList units;
    QList<int> decimals;
    QHash<QString, int> signalOf;
    if (m_config) {
        const MappingResult mapping = mapToDevice(*m_config);
        for (auto it = mapping.signalToChannel.constBegin();
             it != mapping.signalToChannel.constEnd(); ++it)
            signalOf.insert(it.value(), it.key());
    }
    const QStringList names = m_history.series();
    QStringList kept;
    for (const QString &name : names) {
        if (!signalOf.contains(name)) {
            m_unmapped << name;
            continue;
        }
        kept << name;
    }
    if (kept != names)
        m_history.setSeries(kept);
    for (int lane = 0; lane < kept.size(); ++lane) {
        m_signalToSeries.insert(signalOf.value(kept[lane]), lane);
        const Channel ch = m_config ? m_config->catalog().findByName(kept[lane]) : Channel();
        units << (ch.isValid() ? ch.unit : QString());
        decimals << (ch.isValid() ? ch.decimalPlaces : 2);
    }
    m_plot->setLaneInfo(units, decimals);
    m_plot->update();
    updateInfo();
}

void LivePlotDialog::addValues(const QList<ct::SignalValueEntry> &values)
{
    if (m_paused)
        return;
    const qint64 now = m_clock.elapsed();
    for (const SignalValueEntry &v : values) {
        const auto it = m_signalToSeries.constFind(int(v.signal_idx));
        if (it != m_signalToSeries.constEnd())
            m_history.append(it.value(), now, double(v.physical_value));
    }
}

void LivePlotDialog::setPaused(bool paused)
{
    m_paused = paused;
    m_pauseButton->setText(paused ? tr("Resume") : tr("Pause"));
    // Paused, the right edge stays where the last reading was; resumed, it
    // follows the stream again.
    m_plot->setRightEdgeMs(paused ? m_history.latestMs() : -1);
    m_plot->update();
    updateInfo();
}

void LivePlotDialog::onChooseChannels()
{
    QList<Channel> all;
    if (m_config) {
        const MappingResult mapping = mapToDevice(*m_config);
        QStringList names = mapping.signalToChannel.values();
        std::sort(names.begin(), names.end(), [](const QString &a, const QString &b) {
            return QString::compare(a, b, Qt::CaseInsensitive) < 0;
        });
        for (const QString &n : names) {
            Channel ch = m_config->catalog().findByName(n);
            if (!ch.isValid())
                ch.name = n;
            all << ch;
        }
    }
    MonitorChannelSelectDialog dialog(all, m_history.series(), this);
    dialog.setWindowTitle(tr("Channels to Plot"));
    if (dialog.exec() != QDialog::Accepted)
        return;
    const QStringList chosen = dialog.selection();
    if (chosen.size() > kMaxLanes)
        QMessageBox::information(this, tr("Live Plot"),
                                 tr("A plot shows %1 channels; the first %1 chosen are plotted.")
                                     .arg(kMaxLanes));
    setChannels(chosen);
}

void LivePlotDialog::onSaveCsv()
{
    const QString path = QFileDialog::getSaveFileName(this, tr("Save Plot as CSV"), QString(),
                                                      tr("CSV files (*.csv)"));
    if (path.isEmpty())
        return;
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(m_history.toCsv().toUtf8()) < 0
        || !file.commit())
        QMessageBox::warning(this, tr("Save Plot as CSV"),
                             tr("Could not write %1:\n%2").arg(path, file.errorString()));
}

void LivePlotDialog::updateInfo()
{
    QStringList parts;
    if (m_paused)
        parts << tr("Paused: readings arriving now are not recorded.");
    if (!m_unmapped.isEmpty())
        parts << tr("Not in this document's mapping, so not plotted: %1.")
                     .arg(m_unmapped.join(QStringLiteral(", ")));
    if (!m_link)
        parts << tr("No device link: nothing will arrive.");
    m_info->setText(parts.join(QLatin1Char(' ')));
    m_info->setVisible(!parts.isEmpty());
}

} // namespace ct
