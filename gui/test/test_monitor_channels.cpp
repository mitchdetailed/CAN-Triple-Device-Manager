// Monitor Channels' channel selection, driven offscreen against a document
// mapped through the real mapper and a DeviceLink that is never opened.
//
// The property that matters most: after a selection, the value stream still
// finds its rows. The grid is REBUILT with the chosen channels first, so every
// index the dialog keeps — the value stream's signal-to-row map, the override
// bookkeeping, the editors set as cell widgets — is made against the rows as
// they stand. The test reads the grid the way a user sees it (top to bottom,
// hidden rows skipped) AND sends a value by signal index after the selection,
// pinning that it lands on its channel's row.
//
// The selection is read from QSettings, the same key the picker writes, which
// is how it survives closing and reopening the window; the test points
// QSettings at a temporary directory so it never touches the registry.

#include <QApplication>
#include <QHeaderView>
#include <QImage>
#include <QLabel>
#include <QPixmap>
#include <QPushButton>
#include <QSettings>
#include <QTableWidget>
#include <QTemporaryDir>

#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include "../src/model/configuration.h"
#include "../src/model/device_mapper.h"
#include "../src/model/plot_history.h"
#include "../src/protocol/device_link.h"
#include "../src/ui/live_plot_dialog.h"
#include "../src/ui/monitor_channels_dialog.h"

static int fails = 0;

#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);              \
            ++fails;                                                                 \
        }                                                                            \
    } while (0)

namespace {

const char *kSelectionKey = "monitorChannelSelection";

void addChannel(ct::Configuration &config, const QString &name, const QString &unit)
{
    ct::Channel ch;
    ch.name = name;
    ch.unit = unit;
    ch.dataType = QStringLiteral("u16");
    ch.minValue = 0;
    ch.maxValue = 65535;
    ch.userDefined = true;
    config.catalog().addOrUpdateUserChannel(ch);
}

// Four channels carried by one receive message on CAN 1, so the mapper gives
// each a signal index. Names chosen to sort differently from their bit order.
void buildDocument(ct::Configuration &config)
{
    const QStringList names = {QStringLiteral("RPM"), QStringLiteral("Coolant Temp"),
                               QStringLiteral("Oil Pressure"), QStringLiteral("Boost")};
    for (const QString &name : names)
        addChannel(config, name, QStringLiteral("x"));
    ct::CommsSection section;
    section.name = QStringLiteral("Engine");
    section.device = ct::SectionDevice::ReceiveMessage;
    section.alignment = ct::SectionAlignment::WordSwap;
    section.baseAddress = 0x640;
    for (int i = 0; i < names.size(); ++i) {
        ct::CommsChannelRow row;
        row.channelName = names.at(i);
        row.startBit = i * 16;
        row.bitLength = 16;
        row.dbcFactor = 1.0;
        section.rows.append(row);
    }
    config.bus[0].sections.append(section);
}

QTableWidget *grid(QWidget *w)
{
    auto *t = w->findChild<QTableWidget *>();
    Q_ASSERT(t);
    return t;
}

// The channel names as the user sees them: visual order, hidden rows skipped.
QStringList visibleOrder(QTableWidget *t)
{
    QStringList names;
    for (int visual = 0; visual < t->rowCount(); ++visual) {
        const int row = t->verticalHeader()->logicalIndex(visual);
        if (!t->isRowHidden(row))
            names << t->item(row, 0)->text();
    }
    return names;
}

int rowOf(QTableWidget *t, const QString &name)
{
    for (int row = 0; row < t->rowCount(); ++row)
        if (t->item(row, 0)->text() == name)
            return row;
    return -1;
}

int signalIndexOf(const ct::Configuration &config, const QString &name)
{
    const ct::MappingResult mapping = ct::mapToDevice(config);
    for (auto it = mapping.signalToChannel.constBegin(); it != mapping.signalToChannel.constEnd();
         ++it)
        if (it.value() == name)
            return it.key();
    return -1;
}

// Every mapped channel — the four above plus the device channels the mapper
// always gives a slot to — in the grid's name order.
QStringList allNamesSorted(const ct::Configuration &config)
{
    QStringList names = ct::mapToDevice(config).signalToChannel.values();
    std::sort(names.begin(), names.end(), [](const QString &a, const QString &b) {
        return QString::compare(a, b, Qt::CaseInsensitive) < 0;
    });
    return names;
}

QString labelText(QWidget *w)
{
    auto *label = w->findChild<QLabel *>(QStringLiteral("selectionLabel"));
    return label ? label->text() : QString();
}

// No selection: name order, every row visible, Show All has nothing to do.
void testDefaultIsNameOrder()
{
    QSettings().remove(QLatin1String(kSelectionKey));
    ct::Configuration config;
    buildDocument(config);
    ct::DeviceLink link;
    ct::MonitorChannelsDialog d(&link, &config);
    const QStringList all = allNamesSorted(config);
    CHECK(all.size() > 4); // the device channels are in the grid as well
    CHECK(visibleOrder(grid(&d)) == all);
    CHECK(labelText(&d) == QStringLiteral("Showing all %1 channels").arg(all.size()));
    auto *showAll = d.findChild<QPushButton *>(QStringLiteral("showAllChannels"));
    CHECK(showAll && !showAll->isEnabled());
}

// A stored selection: the chosen rows first, in the chosen order, the rest
// hidden — and a value arriving by signal index still finds its row.
void testSelectionOrdersAndHides()
{
    QSettings().setValue(QLatin1String(kSelectionKey),
                         QStringList() << QStringLiteral("RPM") << QStringLiteral("Boost"));
    ct::Configuration config;
    buildDocument(config);
    ct::DeviceLink link;
    ct::MonitorChannelsDialog d(&link, &config);
    QTableWidget *t = grid(&d);

    const QStringList all = allNamesSorted(config);
    CHECK(visibleOrder(t) == (QStringList() << QStringLiteral("RPM") << QStringLiteral("Boost")));
    CHECK(t->isRowHidden(rowOf(t, QStringLiteral("Coolant Temp"))));
    CHECK(t->isRowHidden(rowOf(t, QStringLiteral("Oil Pressure"))));
    CHECK(labelText(&d) == QStringLiteral("Showing 2 of %1 channels").arg(all.size()));

    // The rows were BUILT in that order: the chosen two first, then the rest
    // in name order (hidden). The value below must still find its channel.
    CHECK(t->item(0, 0)->text() == QStringLiteral("RPM"));
    CHECK(t->item(1, 0)->text() == QStringLiteral("Boost"));
    QStringList rest = all;
    rest.removeAll(QStringLiteral("RPM"));
    rest.removeAll(QStringLiteral("Boost"));
    bool restInNameOrder = t->rowCount() == all.size();
    for (int row = 2; restInNameOrder && row < t->rowCount(); ++row)
        restInNameOrder = t->item(row, 0)->text() == rest.at(row - 2);
    CHECK(restInNameOrder);

    ct::SignalValueEntry entry;
    entry.signal_idx = static_cast<quint16>(signalIndexOf(config, QStringLiteral("RPM")));
    entry.physical_value = 1234.0f;
    emit link.signalValues(QList<ct::SignalValueEntry>() << entry);
    CHECK(t->item(rowOf(t, QStringLiteral("RPM")), 1)->text() == QStringLiteral("1234"));
    CHECK(t->item(rowOf(t, QStringLiteral("Boost")), 1)->text() == QStringLiteral("—"));

    // Show All: name order back, nothing hidden, the stored selection cleared.
    auto *showAll = d.findChild<QPushButton *>(QStringLiteral("showAllChannels"));
    CHECK(showAll && showAll->isEnabled());
    if (showAll)
        showAll->click();
    CHECK(visibleOrder(t) == all);
    CHECK(labelText(&d) == QStringLiteral("Showing all %1 channels").arg(all.size()));
    CHECK(QSettings().value(QLatin1String(kSelectionKey)).toStringList().isEmpty());
}

// A rebuild (the document changed, or a Get) makes new rows; the selection is
// applied to them again. A chosen name the document does not map is skipped
// for now and kept in the stored selection.
void testSelectionSurvivesRebuildAndSkipsUnmappedNames()
{
    QSettings().setValue(QLatin1String(kSelectionKey),
                         QStringList() << QStringLiteral("Ghost") << QStringLiteral("Oil Pressure")
                                       << QStringLiteral("RPM"));
    ct::Configuration config;
    buildDocument(config);
    ct::DeviceLink link;
    ct::MonitorChannelsDialog d(&link, &config);
    QTableWidget *t = grid(&d);
    CHECK(visibleOrder(t)
          == (QStringList() << QStringLiteral("Oil Pressure") << QStringLiteral("RPM")));
    CHECK(labelText(&d)
          == QStringLiteral("Showing 2 of %1 channels").arg(allNamesSorted(config).size()));

    d.rebuild();
    t = grid(&d);
    CHECK(visibleOrder(t)
          == (QStringList() << QStringLiteral("Oil Pressure") << QStringLiteral("RPM")));
    CHECK(QSettings().value(QLatin1String(kSelectionKey)).toStringList().size() == 3);
}

} // namespace

// The rows follow what the connected unit publishes: a 1.x unit's grid has no
// supply readings (it measures none) and no vehicle sleep, one on firmware
// older than 1.0.15 no Tx Dropped counts either, a CAN Triple 2.0's has both,
// and from 2.1.0 the sleep readings and Device Script Running too. Without a
// report, every row. That is of a CAN Triple 2.0 configuration; one for the
// CAN Triple does not map the 2.0's own channels, so it has none of those rows
// whatever the unit.
void testRowsFollowTheUnit()
{
    QSettings().remove(QLatin1String(kSelectionKey));
    ct::Configuration config;
    buildDocument(config);
    ct::DeviceCapacity target2 = ct::DeviceCapacity::builtIn();
    target2.labelBytes = 32; // a CAN Triple 2.0's names
    target2.reported = true;
    config.setCapacity(target2);
    ct::DeviceLink link;
    ct::MonitorChannelsDialog d(&link, &config);
    const auto has = [&d](const QString &name) { return rowOf(grid(&d), name) >= 0; };
    const QString supply = QStringLiteral("Device Supply Voltage");
    const QString txDropped = QStringLiteral("Device CAN1 Tx Dropped");
    const QString asleep = QStringLiteral("Device Asleep");
    const QString running = QStringLiteral("Device Script Running");
    CHECK(has(supply) && has(txDropped) && has(asleep) && has(running));
    const int all = grid(&d)->rowCount();

    d.setUnitHardware(ct::DeviceHardware::builtIn());
    CHECK(!has(supply) && !has(txDropped) && !has(asleep) && !has(running));
    CHECK(has(QStringLiteral("RPM")) && has(QStringLiteral("Device MCU VDDA")));
    CHECK(grid(&d)->rowCount() == all - 4 - 3 - 5);

    ct::DeviceHardware v2 = ct::DeviceHardware::builtIn();
    v2.family = ct::BoardFamily::CanTriple2;
    v2.reported = true;
    v2.fwMajor = 1;
    v2.fwMinor = 0;
    v2.fwPatch = 15;
    v2.features = ct::HW_FEAT_USB_LINK | ct::HW_FEAT_SUPPLY_SENSE;
    d.setUnitHardware(v2);
    CHECK(has(supply) && has(txDropped) && !has(asleep) && !has(running));
    CHECK(grid(&d)->rowCount() == all - 5);

    v2.fwMajor = 2;
    v2.fwMinor = 1;
    v2.fwPatch = 0;
    d.setUnitHardware(v2);
    CHECK(has(supply) && has(txDropped) && has(asleep)
          && has(QStringLiteral("Device CAN3 Idle Time")) && has(running));
    CHECK(grid(&d)->rowCount() == all);

    // The same document made for the CAN Triple, with that unit still there.
    config.setCapacity(ct::DeviceCapacity::builtIn());
    d.rebuild();
    CHECK(!has(supply) && has(txDropped) && !has(asleep)
          && !has(QStringLiteral("Device CAN3 Idle Time")) && !has(running));
    CHECK(has(QStringLiteral("RPM")) && has(QStringLiteral("Device MCU VDDA")));
    CHECK(grid(&d)->rowCount() == all - 9);
}

// ------------------------------------------------------------- the live plot

// What a plot holds: readings in time order, kept to the window behind the
// newest and to kMaxPoints, a lane's span, and the CSV Save writes.
void testPlotHistory()
{
    ct::PlotHistory h;
    h.setSeries(QStringList() << QStringLiteral("A") << QStringLiteral("B,x"));
    h.setWindowMs(10000);
    h.append(0, 0, 1.0);
    h.append(0, 5000, 2.0);
    h.append(1, 5000, 10.0);
    h.append(0, 4000, 9.0); // before A's last: dropped, a lane is drawn in time order
    CHECK(h.points(0).size() == 2 && h.latestMs() == 5000);
    double lo = 0, hi = 0;
    CHECK(h.range(0, 0, &lo, &hi) && lo == 1.0 && hi == 2.0);
    CHECK(h.range(0, 1000, &lo, &hi) && lo == 2.0 && hi == 2.0);
    CHECK(!h.range(1, 6000, &lo, &hi));

    CHECK(h.toCsv()
          == QStringLiteral("Time (s),A,\"B,x\"\n0.000,1,\n5.000,2,10\n"));

    // 16 s: the window is 6..16 s, for the quiet lane as well.
    h.append(0, 16000, 3.0);
    CHECK(h.points(0).size() == 1 && h.points(0).first().value == 3.0);
    CHECK(h.points(1).isEmpty());

    ct::PlotHistory many;
    many.setSeries(QStringList() << QStringLiteral("Fast"));
    many.setWindowMs(10'000'000);
    for (int i = 0; i <= ct::PlotHistory::kMaxPoints; ++i)
        many.append(0, i, double(i));
    CHECK(many.points(0).size() == ct::PlotHistory::kMaxPoints
          && many.points(0).first().value == 1.0);

    h.clear();
    CHECK(h.points(0).isEmpty() && h.latestMs() == -1 && h.series().size() == 2);
}

// The lanes are drawn: a trace in the first lane's colour across the plot.
void testPlotDraws()
{
    ct::PlotHistory h;
    h.setSeries(QStringList() << QStringLiteral("RPM") << QStringLiteral("Boost"));
    h.setWindowMs(10000);
    for (int ms = 0; ms <= 10000; ms += 20) {
        h.append(0, ms, 3000.0 + 1000.0 * ((ms / 1000) % 2));
        h.append(1, ms, double(ms % 997));
    }
    ct::LivePlotWidget w(&h);
    QPalette pal = w.palette();
    pal.setColor(QPalette::Base, Qt::white);
    pal.setColor(QPalette::Text, Qt::black);
    w.setPalette(pal);
    w.setLaneInfo(QStringList() << QStringLiteral("rpm") << QStringLiteral("kPa"),
                  QList<int>() << 0 << 1);
    w.resize(640, 320);
    const QImage img = w.grab().toImage();
    // CT_PLOT_PNG=<file> saves the frame, to look at it.
    if (qEnvironmentVariableIsSet("CT_PLOT_PNG"))
        img.save(qEnvironmentVariable("CT_PLOT_PNG"));
    int blue = 0;
    for (int y = 0; y < img.height() / 2; ++y)
        for (int x = img.width() / 3; x < img.width(); ++x) {
            const QColor c = img.pixelColor(x, y);
            if (std::abs(c.red() - 0x1f) < 40 && std::abs(c.green() - 0x77) < 40
                && std::abs(c.blue() - 0xb4) < 40)
                ++blue;
        }
    CHECK(blue > 100);
}

// Plot… opens the plot on the grid's selection; the value stream reaches it;
// Pause stops it recording; a channel the document does not map is said, not
// plotted.
void testPlotFromMonitor()
{
    QSettings().setValue(QLatin1String(kSelectionKey),
                         QStringList() << QStringLiteral("RPM") << QStringLiteral("Boost"));
    QSettings().remove(QStringLiteral("livePlot/channels"));
    ct::Configuration config;
    buildDocument(config);
    ct::DeviceLink link;
    ct::MonitorChannelsDialog d(&link, &config);
    auto *plotButton = d.findChild<QPushButton *>(QStringLiteral("plotChannels"));
    CHECK(plotButton != nullptr);
    if (!plotButton)
        return;
    plotButton->click();
    auto *plot = d.findChild<ct::LivePlotDialog *>();
    CHECK(plot != nullptr);
    if (!plot)
        return;
    CHECK(plot->channels() == (QStringList() << QStringLiteral("RPM") << QStringLiteral("Boost")));
    plotButton->click(); // raised, not a second one
    CHECK(d.findChildren<ct::LivePlotDialog *>().size() == 1);

    ct::SignalValueEntry rpm;
    rpm.signal_idx = static_cast<quint16>(signalIndexOf(config, QStringLiteral("RPM")));
    rpm.physical_value = 2500.0f;
    ct::SignalValueEntry oil;
    oil.signal_idx = static_cast<quint16>(signalIndexOf(config, QStringLiteral("Oil Pressure")));
    oil.physical_value = 3.0f;
    emit link.signalValues(QList<ct::SignalValueEntry>() << rpm << oil);
    CHECK(plot->history().points(0).size() == 1
          && plot->history().points(0).first().value == 2500.0);
    CHECK(plot->history().points(1).isEmpty()); // Boost had no reading; Oil is not plotted

    plot->setPaused(true);
    emit link.signalValues(QList<ct::SignalValueEntry>() << rpm);
    CHECK(plot->history().points(0).size() == 1);
    plot->setPaused(false);

    plot->setChannels(QStringList() << QStringLiteral("Ghost") << QStringLiteral("Oil Pressure"));
    CHECK(plot->channels() == QStringList() << QStringLiteral("Oil Pressure"));
    emit link.signalValues(QList<ct::SignalValueEntry>() << oil);
    CHECK(plot->history().points(0).size() == 1);
    // Remembered for the next Plot…
    CHECK(QSettings().value(QStringLiteral("livePlot/channels")).toStringList()
          == QStringList() << QStringLiteral("Ghost") << QStringLiteral("Oil Pressure"));
    const QList<QLabel *> info = plot->findChildren<QLabel *>();
    bool said = false;
    for (QLabel *l : info)
        said = said || l->text().contains(QStringLiteral("Ghost"));
    CHECK(said);

    // Eight lanes at the most.
    QStringList nine;
    for (int i = 0; i < 9; ++i)
        nine << QStringLiteral("RPM") + QString::number(i);
    plot->setChannels(nine);
    CHECK(QSettings().value(QStringLiteral("livePlot/channels")).toStringList().size()
          == ct::LivePlotDialog::kMaxLanes);

    // Closing Monitor Channels (which the main window keeps, hidden) closes
    // the plot too.
    d.show();
    CHECK(plot->isVisible());
    d.close();
    CHECK(!plot->isVisible());
}

int main(int argc, char **argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    // QSettings goes to a scratch directory, never to this machine's registry.
    QTemporaryDir scratch;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, scratch.path());
    QCoreApplication::setOrganizationName(QStringLiteral("ct-test"));
    QCoreApplication::setApplicationName(QStringLiteral("test_monitor_channels"));

    testDefaultIsNameOrder();
    testSelectionOrdersAndHides();
    testSelectionSurvivesRebuildAndSkipsUnmappedNames();
    testRowsFollowTheUnit();
    testPlotHistory();
    testPlotDraws();
    testPlotFromMonitor();

    if (fails == 0) {
        std::printf("test_monitor_channels: all checks passed\n");
        return 0;
    }
    std::printf("test_monitor_channels: %d check(s) failed\n", fails);
    return 1;
}
