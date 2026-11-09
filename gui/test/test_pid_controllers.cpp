// PID controllers (Calculations > PID Controllers; a CAN Triple 2.0 from
// firmware 2.1.0, store v26) in the Manager:
//
//   the target   the unit's report has their table and its ceiling;
//                PidControllers where it does, the reason where it does not;
//   the file     every field of a row round-trips, through the document's file
//                too, and a document without them writes no key;
//   the mapper   each active row to its record field by field — a fixed value
//                or no channel as SIG_MSG_NONE — and back from a Get as the same
//                row; refused for a target without them, past the table's
//                ceiling, and for an unfinished row;
//   checks       Check Channels' errors, warnings and notes;
//   rename       a channel renamed is renamed in every row;
//   the report   the Channel Summary Report lists them, and what they use;
//   the unit     with the CAN Triple 2.0 engine in the build (the private tree):
//                the Manager's records run by the unit's own engine
//                (v2_plan_oracle.c, v2o_gateway_run) — a received measurement,
//                the controller's output transmitted, and a disabled controller
//                tracking its channel.
#include <QByteArray>
#include <QCoreApplication>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QVector>

#include <cmath>
#include <cstdio>
#include <cstring>

#include "../src/model/config_report.h"
#include "../src/model/configuration.h"
#include "../src/model/device_mapper.h"
#include "../src/model/plan_budget.h"
#include "../src/model/target_features.h"
#include "../src/model/validation.h"
#include "../src/protocol/capacity.h"

using namespace ct;

static int fails = 0;
static int checks = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++checks;                                                                        \
        if (!(cond)) {                                                                   \
            ++fails;                                                                     \
            std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);               \
        }                                                                                \
    } while (0)

#ifdef CT_HAS_V2_ORACLE
extern "C" {
typedef struct {
    uint32_t tick;
    uint8_t bus;
    uint32_t id;
    uint8_t len;
    uint8_t data[64];
} V2oFrame;
const unsigned char *v2o_report(unsigned *size);
long v2o_gateway_run(const void *const *tables, const unsigned *counts, const void *setup,
                     const void *devch, const void *devch_ext,
                     const V2oFrame *in, unsigned nin, unsigned ticks, unsigned short tick_ms,
                     V2oFrame *out, unsigned max_out, float *values, unsigned nvalues);
}
#endif

namespace {

// A CAN Triple 2.0 on 2.1.0: the unit's own report where the build has the
// engine, else the numbers it states for the PID controllers.
DeviceCapacity pidTarget()
{
#ifdef CT_HAS_V2_ORACLE
    unsigned size = 0;
    const unsigned char *report = v2o_report(&size);
    DeviceCapacity unit;
    if (parseCapacityReport(QByteArray(reinterpret_cast<const char *>(report), int(size)), &unit))
        return unit;
    std::printf("  the unit's capacity report did not parse\n");
    ++fails;
#endif
    DeviceCapacity c = DeviceCapacity::builtIn();
    c.tables.resize(DEVICE_TABLE_COUNT);
    c.tables[int(DeviceTable::Pid)] = TableCapacity{16, int(sizeof(PidConfig))};
    c.storeVersion = EXPECTED_STORE_VERSION_2;
    c.labelBytes = 32;
    c.reported = true;
    return c;
}

// The same unit on 2.0.12, before the PID controllers' table.
DeviceCapacity olderTarget()
{
    DeviceCapacity c = pidTarget();
    if (c.tables.size() > int(DeviceTable::MsgOptions))
        c.tables.resize(int(DeviceTable::MsgOptions));
    if (c.plan.ceiling.size() > int(DeviceTable::MsgOptions))
        c.plan.ceiling.resize(int(DeviceTable::MsgOptions));
    return c;
}

void addChannel(Configuration &config, const QString &name, const QString &type = QStringLiteral("u16"),
                double lo = 0, double hi = 65535)
{
    Channel c;
    c.name = name;
    c.dataType = type;
    c.decimalPlaces = 0;
    c.minValue = lo;
    c.maxValue = hi;
    c.userDefined = true;
    config.catalog().addOrUpdateUserChannel(c);
}

CommsChannelRow row(const QString &channel, int start, int bits)
{
    CommsChannelRow r;
    r.channelName = channel;
    r.startBit = start;
    r.bitLength = bits;
    r.dbcType = int(DbcType::Unsigned);
    return r;
}

ConstantRow constant(const QString &name, double value)
{
    ConstantRow k;
    k.name = name;
    k.dataType = QStringLiteral("float");
    k.value = value;
    return k;
}

// THE DOCUMENT:
//   CAN1  Engine 0x100: Boost (u16, bits 0..15), Boost Target (u16, 16..31).
//   CAN2  Actuators 0x200 every 10 ms: Wastegate Duty (u8, 0..7) and Fan Duty
//         (u8, 8..15).
//   Boost   Wastegate Duty to bring Boost to 50: Kp 0.5, Ki 1.0 a second, held
//           to 0..100, the rest fixed or none.
//   Fan     Fan Duty, its setpoint, gains and every control from channels:
//           Boost Target, the three gain constants, a feed-forward of 7, an
//           enable of 0 (so it tracks Manual Fan, 12), a reset; the derivative
//           of the error, smoothed over 0.05 s; a deadband of 0.5; integral
//           limits; reverse acting.
void document(Configuration &config, const DeviceCapacity &target)
{
    config.setCapacity(target);
    addChannel(config, QStringLiteral("Boost"));
    addChannel(config, QStringLiteral("Boost Target"));
    addChannel(config, QStringLiteral("Wastegate Duty"), QStringLiteral("u8"), 0, 255);
    addChannel(config, QStringLiteral("Fan Duty"), QStringLiteral("u8"), 0, 255);
    for (int b = 0; b < 2; ++b) {
        config.bus[b].enabled = true;
        config.bus[b].rateKbps = 500;
    }
    CommsSection engine;
    engine.name = QStringLiteral("Engine");
    engine.device = SectionDevice::ReceiveMessage;
    engine.alignment = SectionAlignment::WordSwap;
    engine.baseAddress = 0x100;
    engine.messageLengthBytes = 8;
    engine.defaultValueOnTimeout = false;
    engine.rows << row(QStringLiteral("Boost"), 0, 16) << row(QStringLiteral("Boost Target"), 16, 16);
    config.bus[0].sections << engine;
    CommsSection actuators;
    actuators.name = QStringLiteral("Actuators");
    actuators.device = SectionDevice::TransmitMessage;
    actuators.alignment = SectionAlignment::WordSwap;
    actuators.baseAddress = 0x200;
    actuators.messageLengthBytes = 8;
    actuators.transmitRateHz = 100;
    actuators.rows << row(QStringLiteral("Wastegate Duty"), 0, 8) << row(QStringLiteral("Fan Duty"), 8, 8);
    config.bus[1].sections << actuators;

    config.constantRows << constant(QStringLiteral("Fan Kp"), -2.0)
                        << constant(QStringLiteral("Fan Ki"), -0.25)
                        << constant(QStringLiteral("Fan Kd"), -0.01)
                        << constant(QStringLiteral("Fan Feed"), 7.0)
                        << constant(QStringLiteral("Fan Enable"), 0.0)
                        << constant(QStringLiteral("Manual Fan"), 12.0)
                        << constant(QStringLiteral("Fan Reset"), 0.0);

    PidRow boost;
    boost.outputChannel = QStringLiteral("Wastegate Duty");
    boost.measureChannel = QStringLiteral("Boost");
    boost.setpointValue = 50;
    boost.kp = 0.5;
    boost.ki = 1.0;
    boost.kd = 0;
    boost.outMin = 0;
    boost.outMax = 100;
    PidRow fan;
    fan.outputChannel = QStringLiteral("Fan Duty");
    fan.measureChannel = QStringLiteral("Boost");
    fan.setpointIsChannel = true;
    fan.setpointChannel = QStringLiteral("Boost Target");
    fan.setpointValue = 3;
    fan.kpIsChannel = true;
    fan.kpChannel = QStringLiteral("Fan Kp");
    fan.kp = -1;
    fan.kiIsChannel = true;
    fan.kiChannel = QStringLiteral("Fan Ki");
    fan.kdIsChannel = true;
    fan.kdChannel = QStringLiteral("Fan Kd");
    fan.feedForwardChannel = QStringLiteral("Fan Feed");
    fan.enableChannel = QStringLiteral("Fan Enable");
    fan.trackChannel = QStringLiteral("Manual Fan");
    fan.resetChannel = QStringLiteral("Fan Reset");
    fan.outMin = 0;
    fan.outMax = 100;
    fan.iMin = -20;
    fan.iMax = 20;
    fan.derivativeFilter = 0.0625; // a float holds it exactly, so it comes back the same
    fan.derivativeOnError = true;
    fan.deadband = 0.5;
    config.pidRows << boost << fan;
}

bool anyIssue(const QList<ValidationIssue> &issues, ValidationIssue::Severity sev, const QString &text)
{
    for (const ValidationIssue &i : issues)
        if (i.severity == sev && i.message.contains(text))
            return true;
    return false;
}

bool anyContains(const QStringList &list, const QString &text)
{
    for (const QString &s : list)
        if (s.contains(text))
            return true;
    return false;
}

// ------------------------------------------------------------- the target
void testTarget()
{
    std::printf("the target: their table and its ceiling where the unit says so\n");
    const DeviceCapacity unit = pidTarget();
    CHECK(unit.pidControllers() && unit.itemSizeOf(DeviceTable::Pid) == int(sizeof(PidConfig)));
    CHECK(targetHas(unit, TargetFeature::PidControllers));
    CHECK(targetLacksText(unit, TargetFeature::PidControllers).isEmpty());
#ifdef CT_HAS_V2_ORACLE
    CHECK(unit.plansTables() && unit.limitOf(DeviceTable::Pid) == 4095
          && unit.capacityOf(DeviceTable::Pid) == 16);
    // The plan's arithmetic knows their measure, or it could not cost one.
    QVector<int> counts(DEVICE_TABLE_COUNT, 0);
    counts[int(DeviceTable::Messages)] = 4;
    counts[int(DeviceTable::Signals)] = 20;
    counts[int(DeviceTable::Pid)] = 40;
    const PlanCostResult cost = unit.planCost(planCapacities(counts));
    CHECK(cost.costed && cost.fits());
#endif
    DeviceCapacity back;
    CHECK(DeviceCapacity::fromJson(unit.toJson(), &back) && back.sameTarget(unit)
          && back.pidControllers());
    const DeviceCapacity older = olderTarget();
    CHECK(!older.pidControllers() && !targetHas(older, TargetFeature::PidControllers));
    CHECK(targetLacksText(older, TargetFeature::PidControllers).contains(QStringLiteral("2.1.0")));
    CHECK(!targetHas(DeviceCapacity::builtIn(), TargetFeature::PidControllers));
    CHECK(targetLacksText(DeviceCapacity::builtIn(), TargetFeature::PidControllers)
              .contains(QStringLiteral("CAN Triple 2.0")));
}

// --------------------------------------------------------------- the file
void testFile()
{
    std::printf("the file: every field round-trips, and no key without them\n");
    Configuration config;
    document(config, pidTarget());
    for (const PidRow &p : config.pidRows)
        CHECK(PidRow::fromJson(p.toJson()).toJson() == p.toJson());
    // An empty object reads as the defaults.
    const PidRow blank = PidRow::fromJson(QJsonObject());
    CHECK(blank.kp == 1.0 && blank.ki == 0.0 && blank.outMin == 0.0 && blank.outMax == 100.0
          && blank.active && !blank.setpointIsChannel && blank.iMax == 0.0);

    QTemporaryDir dir;
    CHECK(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("pid.ct3"));
    QString error;
    CHECK(config.saveJsonToFile(path, &error));
    Configuration back;
    CHECK(back.loadFromFile(path, &error));
    CHECK(back.pidRows.size() == 2);
    for (int i = 0; i < back.pidRows.size() && i < 2; ++i)
        CHECK(back.pidRows[i].toJson() == config.pidRows[i].toJson());

    Configuration none;
    document(none, pidTarget());
    none.pidRows.clear();
    const QString plain = dir.filePath(QStringLiteral("none.ct3"));
    CHECK(none.saveJsonToFile(plain, &error));
    QFile f(plain);
    CHECK(f.open(QIODevice::ReadOnly) && !f.readAll().contains("pidControllers"));
}

// ------------------------------------------------------------- the mapper
void testMapper()
{
    std::printf("the mapper: each row to its record and back from a Get\n");
    Configuration config;
    document(config, pidTarget());
    PidRow off = config.pidRows[0];
    off.active = false;
    off.outputChannel = QStringLiteral("Unused Duty");
    config.pidRows << off; // switched off: no record
    const MappingResult r = mapToDevice(config);
    CHECK(r.ok());
    if (!r.ok()) {
        std::printf("  %s\n", qPrintable(r.errors.join(QStringLiteral("; "))));
        return;
    }
    CHECK(r.tables.pid.size() == 2);
    if (r.tables.pid.size() != 2)
        return;
    const auto slot = [&r](const char *name) {
        return quint16(r.channelToSignal.value(QString::fromLatin1(name).toLower(), -1));
    };
    const PidConfig &b = r.tables.pid[0];
    CHECK(b.flags == PIDFLAG_ACTIVE);
    CHECK(b.measure_idx == slot("Boost") && b.dest_signal_idx == slot("Wastegate Duty"));
    CHECK(b.setpoint_idx == SIG_MSG_NONE && b.setpoint == 50.0f);
    CHECK(b.kp_idx == SIG_MSG_NONE && b.ki_idx == SIG_MSG_NONE && b.kd_idx == SIG_MSG_NONE);
    CHECK(b.kp == 0.5f && b.ki == 1.0f && b.kd == 0.0f);
    CHECK(b.ff_idx == SIG_MSG_NONE && b.enable_idx == SIG_MSG_NONE && b.track_idx == SIG_MSG_NONE
          && b.reset_idx == SIG_MSG_NONE);
    CHECK(b.out_min == 0.0f && b.out_max == 100.0f && b.i_min == 0.0f && b.i_max == 0.0f);
    CHECK(b.d_filter_s == 0.0f && b.deadband == 0.0f);
    CHECK(b.reserved[0] == 0 && b.reserved[1] == 0 && b.reserved[2] == 0);
    const PidConfig &f = r.tables.pid[1];
    CHECK(f.flags == (PIDFLAG_ACTIVE | PIDFLAG_D_ON_ERROR));
    CHECK(f.setpoint_idx == slot("Boost Target") && f.setpoint == 3.0f);
    CHECK(f.kp_idx == slot("Fan Kp") && f.ki_idx == slot("Fan Ki") && f.kd_idx == slot("Fan Kd"));
    CHECK(f.ff_idx == slot("Fan Feed") && f.enable_idx == slot("Fan Enable")
          && f.track_idx == slot("Manual Fan") && f.reset_idx == slot("Fan Reset"));
    CHECK(f.i_min == -20.0f && f.i_max == 20.0f && f.d_filter_s == 0.0625f && f.deadband == 0.5f);
    CHECK(tableCountsOf(r.tables)[int(DeviceTable::Pid)] == 2);
    // The unit's form is the record whole.
    const DeviceTables unit = tablesForUnit(r.tables, pidTarget());
    CHECK(unit.pid.size() == 2
          && std::memcmp(unit.pid.constData(), r.tables.pid.constData(), 2 * sizeof(PidConfig)) == 0);

    // Back from a Get: the active rows, field by field.
    Configuration back;
    back.setCapacity(pidTarget());
    QStringList notes;
    mapFromDevice(r.tables, back, &notes);
    CHECK(back.pidRows.size() == 2);
    for (int i = 0; i < back.pidRows.size() && i < 2; ++i) {
        const QJsonObject got = back.pidRows[i].toJson(), want = config.pidRows[i].toJson();
        if (got != want)
            std::printf("  row %d came back as %s\n", i, qPrintable(QString::fromUtf8(
                                                            QJsonDocument(got).toJson(QJsonDocument::Compact))));
        CHECK(got == want);
    }
    // And the same records again from what came back.
    const MappingResult again = mapToDevice(back);
    CHECK(again.ok() && again.tables.pid.size() == 2);
    if (again.tables.pid.size() == 2) {
        // The slots may number differently; the values and flags may not.
        for (int i = 0; i < 2; ++i) {
            const PidConfig &x = again.tables.pid[i], &y = r.tables.pid[i];
            CHECK(x.flags == y.flags && x.setpoint == y.setpoint && x.kp == y.kp && x.ki == y.ki
                  && x.kd == y.kd && x.out_min == y.out_min && x.out_max == y.out_max
                  && x.i_min == y.i_min && x.i_max == y.i_max && x.d_filter_s == y.d_filter_s
                  && x.deadband == y.deadband);
        }
    }

    // Refused for a target without them, by name.
    Configuration older;
    document(older, olderTarget());
    const MappingResult refused = mapToDevice(older);
    CHECK(!refused.ok() && anyContains(refused.errors, QStringLiteral("does not run PID controllers")));
    CHECK(refused.tables.pid.isEmpty());
    // Past the table's ceiling.
    DeviceCapacity one = pidTarget();
    if (one.plansTables())
        one.plan.ceiling[int(DeviceTable::Pid)] = 1;
    else
        one.tables[int(DeviceTable::Pid)].capacity = 1;
    Configuration full;
    document(full, one);
    const MappingResult over = mapToDevice(full);
    CHECK(!over.ok() && anyContains(over.errors, QStringLiteral("PID controller table is full (1)")));
    // An unfinished row: a gain said to be a channel, naming none.
    Configuration unfinished;
    document(unfinished, pidTarget());
    unfinished.pidRows[0].kiIsChannel = true;
    unfinished.pidRows[0].kiChannel.clear();
    const MappingResult half = mapToDevice(unfinished);
    CHECK(!half.ok() && anyContains(half.errors, QStringLiteral("no Ki channel")));
    unfinished.pidRows[0].kiIsChannel = false;
    unfinished.pidRows[0].measureChannel.clear();
    CHECK(anyContains(mapToDevice(unfinished).errors, QStringLiteral("no measured channel")));
}

// ----------------------------------------------------------------- checks
void testChecks()
{
    std::printf("Check Channels: what is wrong with a controller, and what is worth saying\n");
    Configuration config;
    document(config, pidTarget());
    QList<ValidationIssue> issues = validateConfiguration(config);
    for (const ValidationIssue &i : issues)
        if (i.severity == ValidationIssue::Error)
            std::printf("  unexpected error: %s: %s\n", qPrintable(i.location), qPrintable(i.message));
    CHECK(!anyIssue(issues, ValidationIssue::Error, QString()));
    CHECK(anyIssue(issues, ValidationIssue::Info, QStringLiteral("PID controllers")));
    // The fan's derivative is smoothed; the boost loop has no derivative.
    CHECK(!anyIssue(issues, ValidationIssue::Info, QStringLiteral("derivative is not smoothed")));
    // Output limits hold each integral: no windup.
    CHECK(!anyIssue(issues, ValidationIssue::Warning, QStringLiteral("no output limits")));
    // Integral limits alone hold it too.
    Configuration held;
    document(held, pidTarget());
    held.pidRows[0].outMin = held.pidRows[0].outMax = 0;
    held.pidRows[0].iMin = -10;
    held.pidRows[0].iMax = 10;
    CHECK(!anyIssue(validateConfiguration(held), ValidationIssue::Warning,
                    QStringLiteral("no output limits")));

    Configuration older;
    document(older, olderTarget());
    CHECK(anyIssue(validateConfiguration(older), ValidationIssue::Error,
                   QStringLiteral("does not run (it needs a CAN Triple 2.0 on firmware 2.1.0")));

    Configuration bad;
    document(bad, pidTarget());
    PidRow &p = bad.pidRows[0];
    p.measureChannel = p.outputChannel; // measures itself
    p.kp = 1.0;
    p.ki = -1.0; // opposite signs
    p.kd = 0.1;  // unsmoothed
    p.outMin = p.outMax = 0; // no limits, no integral limits
    p.trackChannel = QStringLiteral("Manual Fan"); // tracked, never disabled
    issues = validateConfiguration(bad);
    CHECK(anyIssue(issues, ValidationIssue::Warning, QStringLiteral("measures its own output")));
    CHECK(anyIssue(issues, ValidationIssue::Warning, QStringLiteral("opposite signs")));
    CHECK(anyIssue(issues, ValidationIssue::Warning, QStringLiteral("no output limits and no integral")));
    CHECK(anyIssue(issues, ValidationIssue::Info, QStringLiteral("derivative is not smoothed")));
    CHECK(anyIssue(issues, ValidationIssue::Info, QStringLiteral("no enable channel ever disables")));
    // Every gain 0.
    Configuration zero;
    document(zero, pidTarget());
    zero.pidRows[0].kp = zero.pidRows[0].ki = zero.pidRows[0].kd = 0;
    CHECK(anyIssue(validateConfiguration(zero), ValidationIssue::Warning, QStringLiteral("every gain is 0")));
    // Two writers: a maths row writing the controller's output too.
    Configuration two;
    document(two, pidTarget());
    MathRow m;
    m.op = MATH_OP_ADD;
    m.aIsChannel = true;
    m.aChannel = QStringLiteral("Boost");
    m.destChannel = QStringLiteral("Wastegate Duty");
    two.mathRows << m;
    CHECK(anyIssue(validateConfiguration(two), ValidationIssue::Warning,
                   QStringLiteral("PID Controller 1")));
    // An unfinished row is an error here too.
    Configuration half;
    document(half, pidTarget());
    half.pidRows[1].setpointChannel.clear();
    CHECK(anyIssue(validateConfiguration(half), ValidationIssue::Error,
                   QStringLiteral("no setpoint channel selected")));
}

// ------------------------------------------------------- rename, report
void testRenameAndReport()
{
    std::printf("a rename reaches every row, and the report lists them\n");
    Configuration config;
    document(config, pidTarget());
    CHECK(config.renameChannelReferences(QStringLiteral("Boost"), QStringLiteral("MAP")) > 0);
    CHECK(config.pidRows[0].measureChannel == QStringLiteral("MAP")
          && config.pidRows[1].measureChannel == QStringLiteral("MAP"));
    config.renameChannelReferences(QStringLiteral("Fan Ki"), QStringLiteral("Fan Integral"));
    config.renameChannelReferences(QStringLiteral("Manual Fan"), QStringLiteral("Fan Manual"));
    CHECK(config.pidRows[1].kiChannel == QStringLiteral("Fan Integral")
          && config.pidRows[1].trackChannel == QStringLiteral("Fan Manual"));
    CHECK(config.generatedChannelNames().contains(QStringLiteral("Fan Duty")));

    const QString report = configSummaryText(config);
    CHECK(report.contains(QStringLiteral("PID Controllers")));
    CHECK(report.contains(QStringLiteral("Wastegate Duty - PID controller")));
    const ChannelUsage usage = analyzeChannelUsage(config);
    CHECK(usage.generators.value(QStringLiteral("fan duty")).contains(QStringLiteral("PID Controller 2")));
    CHECK(usage.users.value(QStringLiteral("fan feed")).contains(QStringLiteral("PID Controller 2")));
    CHECK(!usage.incomplete.contains(QStringLiteral("Fan Duty")));
}

#ifdef CT_HAS_V2_ORACLE
// A table's records in the unit's own form (config_transfer.cpp's sliceFor):
// messages and signals without their labels, the signal's upper halves after
// it; every other table whole.
template <typename T>
QByteArray whole(const QVector<T> &items)
{
    return QByteArray(reinterpret_cast<const char *>(items.constData()),
                      int(items.size() * qsizetype(sizeof(T))));
}

void testUnit()
{
    std::printf("the unit: the Manager's records run by the 2.0's own engine\n");
    Configuration config;
    document(config, pidTarget());
    const MappingResult r = mapToDevice(config);
    CHECK(r.ok());
    if (!r.ok())
        return;
    const DeviceTables t = tablesForUnit(r.tables, pidTarget());
    QVector<QByteArray> forms(DEVICE_TABLE_COUNT);
    for (const CanMessageConfig &m : t.messages)
        forms[int(DeviceTable::Messages)].append(reinterpret_cast<const char *>(&m) + V2_MESSAGE_AT,
                                                 V2_MESSAGE_BYTES);
    for (int i = 0; i < t.signalConfigs.size(); ++i) {
        forms[int(DeviceTable::Signals)].append(
            reinterpret_cast<const char *>(&t.signalConfigs[i]) + V2_SIGNAL_AT, V2_SIGNAL_BYTES);
        const quint32 high = t.signalMuxHigh.value(i, 0u);
        forms[int(DeviceTable::Signals)].append(reinterpret_cast<const char *>(&high), 4);
    }
    forms[int(DeviceTable::Constants)] = whole(t.constants);
    forms[int(DeviceTable::Pid)] = whole(t.pid);
    const void *tables[DEVICE_TABLE_COUNT] = {};
    unsigned counts[DEVICE_TABLE_COUNT] = {};
    counts[int(DeviceTable::Messages)] = unsigned(t.messages.size());
    counts[int(DeviceTable::Signals)] = unsigned(t.signalConfigs.size());
    counts[int(DeviceTable::Constants)] = unsigned(t.constants.size());
    counts[int(DeviceTable::Pid)] = unsigned(t.pid.size());
    for (int i = 0; i < DEVICE_TABLE_COUNT; ++i)
        tables[i] = forms[i].constData();
    const QVector<ControlCanPayload> setups = busSetupsOf(config.bus);

    // Boost 20 and Boost Target 30 at once, and nothing after: a second of
    // passes of 10 ms.
    V2oFrame in[1] = {};
    in[0].tick = 0;
    in[0].bus = 1;
    in[0].id = 0x100;
    in[0].len = 8;
    in[0].data[0] = 20;
    in[0].data[2] = 30;
    static V2oFrame out[512];
    const int channels = int(r.tables.signalConfigs.size());
    QVector<float> values(channels);
    const long n = v2o_gateway_run(tables, counts, setups.constData(), &t.deviceChannels,
                                   &t.deviceChannelsExt, in, 1, 100, 10, out, 512, values.data(),
                                   unsigned(channels));
    CHECK(n > 0);
    if (n <= 0) {
        std::printf("  v2o_gateway_run: %ld\n", n);
        return;
    }
    const auto value = [&](const char *name) {
        return values.value(r.channelToSignal.value(QString::fromLatin1(name).toLower(), 0));
    };
    // The boost loop: 0.5 x 30 and 1.0 x 30 a second, over the second's
    // passes (the first with the frame), held under 100: 45.
    const float duty = value("Wastegate Duty");
    std::printf("  after a second: Wastegate Duty %.3f, Fan Duty %.3f\n", double(duty),
                double(value("Fan Duty")));
    CHECK(std::fabs(duty - 45.0f) < 0.35f);
    // The fan's is disabled, so it follows Manual Fan.
    CHECK(value("Fan Duty") == 12.0f);
    // And the last frame the unit sent carries both.
    const V2oFrame *last = nullptr;
    for (long k = 0; k < n; ++k)
        if (out[k].bus == 2 && out[k].id == 0x200)
            last = &out[k];
    CHECK(last != nullptr);
    if (last) {
        CHECK(std::abs(int(last->data[0]) - 45) <= 1);
        CHECK(last->data[1] == 12);
    }
}
#endif

} // namespace

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    QCoreApplication app(argc, argv);
    testTarget();
    testFile();
    testMapper();
    testChecks();
    testRenameAndReport();
#ifdef CT_HAS_V2_ORACLE
    testUnit();
#else
    std::printf("the unit: skipped (this tree has no CAN Triple 2.0 engine)\n");
#endif
    if (fails) {
        std::printf("test_pid_controllers: %d of %d checks FAILED\n", fails, checks);
        return 1;
    }
    std::printf("test_pid_controllers: all %d checks passed\n", checks);
    return 0;
}
