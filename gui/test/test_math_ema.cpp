// Exponential moving averages, the maths op EMA (a CAN Triple 2.0 from firmware
// 2.0.12; protocol.h, MATH_OP_EMA), in the Manager:
//
//   the op       its name, value and operands, from the one table everything
//                asks (kMathOps, mathOpArity);
//   the target   run where the target's report says so (math_op_count,
//                TargetFeature::MovingAverages), and the reason where it is not;
//   the mapper   an average sent as the unit's op 31 with its input and its time
//                constant, and a Get bringing it back; refused, by name, for a
//                target that does not run it, and when tables mapped for one are
//                sent to an older unit; an inactive one goes as it is;
//   checks       Check Channels says the same, and warns of a time constant of
//                0 or below;
//   the file     a row of op 31 round-trips, and the summary reads it;
//   the unit     with the CAN Triple 2.0 engine in the build (the private tree):
//                averages mapped by the Manager and run by the unit's own engine,
//                a constant and a channel time constant, against the formula.
#include <QByteArray>
#include <QCoreApplication>
#include <QJsonObject>
#include <QVector>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "../src/model/config_report.h"
#include "../src/model/configuration.h"
#include "../src/model/device_mapper.h"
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
const unsigned char *v2o_report(unsigned *size);
long v2o_math_run(unsigned short channels, const void *math, unsigned nm,
                  const unsigned short *inputs, unsigned ninputs, const float *values,
                  unsigned passes, unsigned short ms, float *out);
}
#endif

namespace {

// A CAN Triple 2.0 on 2.0.12: the unit's own report where the build has the
// engine, else the built-in numbers with what the checks below ask of it.
DeviceCapacity emaTarget()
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
    c.mathOps = MATH_OP_COUNT;
    c.labelBytes = 32; // a CAN Triple 2.0's names
    c.reported = true;
    return c;
}

// The same unit on firmware before 2.0.12: every op but the average.
DeviceCapacity olderTarget()
{
    DeviceCapacity c = emaTarget();
    c.mathOps = MATH_OP_COUNT_BEFORE_EMA;
    return c;
}

void addChannel(Configuration &config, const QString &name)
{
    Channel c;
    c.name = name;
    c.dataType = QStringLiteral("float");
    c.decimalPlaces = 2;
    c.minValue = -1e9;
    c.maxValue = 1e9;
    c.userDefined = true;
    config.catalog().addOrUpdateUserChannel(c);
}

MathRow average(const QString &in, const QString &out, double tau, const QString &tauChannel = {})
{
    MathRow m;
    m.op = MATH_OP_EMA;
    m.aIsChannel = true;
    m.aChannel = in;
    m.bIsChannel = !tauChannel.isEmpty();
    m.bChannel = tauChannel;
    m.bConst = tau;
    m.destChannel = out;
    return m;
}

// A document for `target`: Raw Pressure averaged into Smoothed Pressure over
// half a second.
void document(Configuration &config, const DeviceCapacity &target)
{
    config.setCapacity(target);
    addChannel(config, QStringLiteral("Raw Pressure"));
    addChannel(config, QStringLiteral("Smoothed Pressure"));
    config.mathRows << average(QStringLiteral("Raw Pressure"), QStringLiteral("Smoothed Pressure"),
                               0.5);
}

bool anyContains(const QStringList &list, const QString &text)
{
    for (const QString &s : list)
        if (s.contains(text))
            return true;
    return false;
}

// ---------------------------------------------------------------- the op
void testOp()
{
    // The ops past it are the ones with a memory (2.1.0).
    CHECK(MATH_OP_EMA == 31 && MATH_OP_COUNT_BEFORE_MEMORY == 32 && MATH_OP_COUNT_BEFORE_EMA == 31);
    CHECK(QString::fromLatin1(mathOpName(MATH_OP_EMA)) == QStringLiteral("EMA"));
    CHECK(mathOpArity(MATH_OP_EMA) == 2); // A the input, B the time constant
    int named = 0;
    for (const MathOpEntry &e : kMathOps)
        named += (std::strcmp(e.name, "EMA") == 0 && e.value == MATH_OP_EMA) ? 1 : 0;
    CHECK(named == 1);
}

// ------------------------------------------------------------ the target
void testTarget()
{
    const DeviceCapacity unit = emaTarget();
    CHECK(unit.movingAverages() && unit.runsMathOp(MATH_OP_EMA) && unit.runsMathOp(MATH_OP_WRAP));
    CHECK(targetHas(unit, TargetFeature::MovingAverages));
    CHECK(targetLacksText(unit, TargetFeature::MovingAverages).isEmpty());
    const DeviceCapacity older = olderTarget();
    CHECK(!older.movingAverages() && older.runsMathOp(MATH_OP_WRAP));
    CHECK(targetLacksText(older, TargetFeature::MovingAverages).contains(QStringLiteral("2.0.12")));
    const DeviceCapacity one = DeviceCapacity::builtIn();
    CHECK(!one.movingAverages() && !targetHas(one, TargetFeature::MovingAverages));
    CHECK(targetLacksText(one, TargetFeature::MovingAverages)
              .contains(QStringLiteral("Needs a CAN Triple 2.0")));
}

// ------------------------------------------------------------ the mapper
void testMapper()
{
    {
        Configuration config;
        document(config, emaTarget());
        const MappingResult mr = mapToDevice(config);
        if (!mr.ok())
            std::printf("  %s\n", qPrintable(mr.errors.join(QStringLiteral("; "))));
        CHECK(mr.ok() && mr.tables.math.size() == 1);
        if (mr.tables.math.size() == 1) {
            const MathConfig &m = mr.tables.math[0];
            CHECK(m.op == MATH_OP_EMA && m.is_active == 1);
            CHECK(m.input_a_type == 1 && m.input_b_type == 0 && m.input_b_const == 0.5f);
            // C is not read: written as the zero every unused operand is.
            const quint8 zero[4] = {0, 0, 0, 0};
            CHECK(m.input_c_type == 0 && std::memcmp(m.input_c_val, zero, 4) == 0);
            CHECK(m.input_a_idx != m.dest_signal_idx);
        }
        // A Get brings it back.
        Configuration back;
        mapFromDevice(mr.tables, back);
        CHECK(back.mathRows.size() == 1);
        if (back.mathRows.size() == 1) {
            const MathRow &m = back.mathRows[0];
            CHECK(m.op == MATH_OP_EMA && m.aIsChannel && !m.bIsChannel && m.bConst == 0.5);
            CHECK(m.aChannel == QStringLiteral("Raw Pressure")
                  && m.destChannel == QStringLiteral("Smoothed Pressure"));
        }
        // Mapped for 2.0.12, sent to an older unit: refused by name.
        CHECK(anyContains(tablesExceeding(mr.tables, olderTarget()),
                          QStringLiteral("an exponential moving average, which this device's "
                                         "firmware does not run")));
        CHECK(!anyContains(tablesExceeding(mr.tables, emaTarget()),
                           QStringLiteral("exponential moving average")));
    }
    {
        // Two of them, on a target before 2.0.12: refused there, each by its row.
        Configuration config;
        document(config, olderTarget());
        config.mathRows << average(QStringLiteral("Raw Pressure"), QStringLiteral("Smoothed 2"), 2.0);
        const MappingResult mr = mapToDevice(config);
        CHECK(!mr.ok());
        CHECK(anyContains(mr.errors, QStringLiteral("Math 1: an exponential moving average"))
              && anyContains(mr.errors, QStringLiteral("Math 2: an exponential moving average")));
        // An original CAN Triple too.
        Configuration one;
        document(one, DeviceCapacity::builtIn());
        CHECK(anyContains(mapToDevice(one).errors, QStringLiteral("exponential moving average")));
        // An inactive one is not sent, and so not refused.
        Configuration off;
        document(off, olderTarget());
        off.mathRows[0].active = false;
        const MappingResult quiet = mapToDevice(off);
        CHECK(quiet.ok() && quiet.tables.math.isEmpty());
    }
    {
        // Several sent to an older unit: counted.
        Configuration config;
        document(config, emaTarget());
        config.mathRows << average(QStringLiteral("Raw Pressure"), QStringLiteral("Smoothed 2"), 2.0);
        const MappingResult mr = mapToDevice(config);
        CHECK(mr.ok());
        CHECK(anyContains(tablesExceeding(mr.tables, olderTarget()),
                          QStringLiteral("2 exponential moving averages")));
    }
}

// ----------------------------------------------------------------- checks
void testChecks()
{
    const auto issues = [](const Configuration &config, ValidationIssue::Severity severity,
                           const QString &text) {
        int n = 0;
        for (const ValidationIssue &vi : validateConfiguration(config))
            n += (vi.severity == severity && vi.location == QStringLiteral("Math 1")
                  && vi.message.contains(text))
                     ? 1
                     : 0;
        return n;
    };
    {
        Configuration config;
        document(config, olderTarget());
        CHECK(issues(config, ValidationIssue::Error,
                     QStringLiteral("an exponential moving average, which this configuration's "
                                    "target does not run"))
              == 1);
        Configuration one;
        document(one, DeviceCapacity::builtIn());
        CHECK(issues(one, ValidationIssue::Error, QStringLiteral("exponential moving average")) == 1);
    }
    {
        Configuration config;
        document(config, emaTarget());
        CHECK(issues(config, ValidationIssue::Error, QStringLiteral("exponential")) == 0);
        CHECK(issues(config, ValidationIssue::Warning, QStringLiteral("averages nothing")) == 0);
        config.mathRows[0].bConst = 0.0;
        CHECK(issues(config, ValidationIssue::Warning, QStringLiteral("averages nothing")) == 1);
        config.mathRows[0].bConst = -1.0;
        CHECK(issues(config, ValidationIssue::Warning, QStringLiteral("averages nothing")) == 1);
        // A channel time constant is the channel's to say.
        addChannel(config, QStringLiteral("Smoothing"));
        config.mathRows[0].bIsChannel = true;
        config.mathRows[0].bChannel = QStringLiteral("Smoothing");
        CHECK(issues(config, ValidationIssue::Warning, QStringLiteral("averages nothing")) == 0);
    }
}

// --------------------------------------------------------------- the file
void testFile()
{
    const MathRow m = average(QStringLiteral("Raw Pressure"), QStringLiteral("Smoothed Pressure"),
                              0.75);
    const MathRow back = MathRow::fromJson(m.toJson());
    CHECK(back.op == MATH_OP_EMA && back.bConst == 0.75 && back.aChannel == m.aChannel
          && back.destChannel == m.destChannel);
    Configuration config;
    document(config, emaTarget());
    CHECK(configSummaryText(config).contains(
        QStringLiteral("Smoothed Pressure = ema(Raw Pressure, time constant 0.5 s)")));
}

#ifdef CT_HAS_V2_ORACLE
// ------------------------------------------------------------- the unit

// One pass of an average, as the unit works it out.
float stepped(float y, float x, float tau, unsigned short ms)
{
    return y - (x - y) * std::expm1(-(float(ms) * 0.001f) / tau);
}

void testTheUnit()
{
    // Raw averaged over 0.5 s into Avg, and over Tau seconds into Avg2.
    Configuration config;
    config.setCapacity(emaTarget());
    for (const char *name : {"Raw", "Tau", "Avg", "Avg2"})
        addChannel(config, QLatin1String(name));
    config.mathRows << average(QStringLiteral("Raw"), QStringLiteral("Avg"), 0.5)
                    << average(QStringLiteral("Raw"), QStringLiteral("Avg2"), 0.0,
                               QStringLiteral("Tau"));
    const MappingResult mr = mapToDevice(config);
    if (!mr.ok())
        std::printf("  %s\n", qPrintable(mr.errors.join(QStringLiteral("; "))));
    CHECK(mr.ok() && mr.tables.math.size() == 2);
    if (!mr.ok() || mr.tables.math.size() != 2)
        return;
    const MathConfig &a = mr.tables.math[0];
    const MathConfig &b = mr.tables.math[1];
    const unsigned short channels = (unsigned short)mr.tables.signalConfigs.size();
    const unsigned short inputs[2] = {a.input_a_idx, b.input_b_idx};
    // Raw: 0 on the first pass, where both start, then a step to 100, then 40;
    // Tau 0.25 s, then 2 s.
    const unsigned passes = 300;
    QVector<float> values(int(passes) * 2);
    for (unsigned p = 0; p < passes; ++p) {
        values[int(p) * 2] = p == 0 ? 0.0f : (p < 150 ? 100.0f : 40.0f);
        values[int(p) * 2 + 1] = p < 100 ? 0.25f : 2.0f;
    }
    QVector<float> out(int(passes) * channels);
    const long rc = v2o_math_run(channels, mr.tables.math.constData(), 2, inputs, 2,
                                 values.constData(), passes, 10, out.data());
    CHECK(rc == 0);
    if (rc != 0) {
        std::printf("  the unit refused the Send: %ld\n", rc);
        return;
    }
    float y1 = 0.0f, y2 = 0.0f;
    double worst = 0.0;
    for (unsigned p = 0; p < passes; ++p) {
        const float x = values[int(p) * 2];
        if (p > 0) {
            y1 = stepped(y1, x, 0.5f, 10);
            y2 = stepped(y2, x, values[int(p) * 2 + 1], 10);
        }
        const float got1 = out[int(p) * channels + a.dest_signal_idx];
        const float got2 = out[int(p) * channels + b.dest_signal_idx];
        worst = std::max(worst, std::fabs(double(got1) - double(y1)));
        worst = std::max(worst, std::fabs(double(got2) - double(y2)));
    }
    std::printf("  300 passes of two averages on the unit's engine: within %.2g of the "
                "recurrence\n",
                worst);
    CHECK(worst < 1e-4);
    // One time constant after the step: 63 %, as the formula says.
    const float at50 = out[50 * channels + a.dest_signal_idx];
    CHECK(std::fabs(at50 - 100.0f * float(1.0 - std::exp(-0.5 / 0.5))) < 0.05f);
}
#endif

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    testOp();
    testTarget();
    testMapper();
    testChecks();
    testFile();
#ifdef CT_HAS_V2_ORACLE
    testTheUnit();
#else
    std::printf("test_math_ema: no CAN Triple 2.0 engine in this build; its check skipped\n");
#endif
    if (fails == 0) {
        std::printf("test_math_ema: all checks passed (%d)\n", checks);
        return 0;
    }
    std::printf("test_math_ema: %d of %d checks FAILED\n", fails, checks);
    return 1;
}
