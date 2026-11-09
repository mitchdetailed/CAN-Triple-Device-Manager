// A device script reading a lookup table (bytecode version 3; a CAN Triple 2.0
// from firmware 2.1.0; script_vm.h, TABLES) in the Manager:
//
//   the target   the unit's report says it runs version 3; ScriptTables where
//                it does, the reason where it does not;
//   the script   table("Name", x[, y[, z]]) compiled against the configuration's
//                tables by their output channels' names, one input per axis, to
//                version 3 (a script without it keeps its version); each wrong
//                use refused by name; the listing names the table; a kept image
//                for a target that runs no version 3, or reading a table the
//                configuration no longer has, refused before anything is erased;
//   the unit     with the CAN Triple 2.0 engine in the build (the private tree):
//                the Manager's tables and compiled script run by the unit's own
//                engine (v2_plan_oracle.c, v2o_gateway_run), the script's
//                reading of each table at the table's own inputs the same bits
//                as the table's pass writes.
//
// The desktop simulator's table() is test_script_sim's: it is the 1.x tree's
// VM, which cannot share an executable with the 2.0 engine.
#include <QByteArray>
#include <QCoreApplication>
#include <QVector>
#include <QtEndian>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>

#include "../src/model/configuration.h"
#include "../src/model/device_mapper.h"
#include "../src/model/target_features.h"
#include "../src/protocol/capacity.h"
#include "../src/scripting/script_compiler.h"
#include "../src/scripting/script_disassembler.h"

extern "C" {
#include "script_vm.h"
}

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
// engine, else the numbers it states for table().
DeviceCapacity tablesTarget()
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
    c.tables[int(DeviceTable::TableDefs)] = TableCapacity{16, int(sizeof(TableDef))};
    c.tables[int(DeviceTable::TableData)] = TableCapacity{256, int(sizeof(TableChunk))};
    c.storeVersion = EXPECTED_STORE_VERSION_2;
    c.labelBytes = 32;
    c.scriptVersion = 3;
    c.scriptMaxLinks = 16;
    c.scriptMaxDepth = 32;
    c.scriptMaxSends = 8;
    c.scriptFramePool = 8192;
    c.reported = true;
    return c;
}

// The same unit on 2.0.12: version 2, frame buffers but no table().
DeviceCapacity olderTarget()
{
    DeviceCapacity c = tablesTarget();
    c.scriptVersion = 2;
    return c;
}

void addChannel(Configuration &config, const QString &name, const QString &type, double lo, double hi)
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

TableAxis axis(const QString &channel, std::initializer_list<double> sites, bool interp = true)
{
    TableAxis a;
    a.channel = channel;
    a.channelType = false;
    a.dataType = QStringLiteral("float");
    a.interp = interp;
    for (double s : sites)
        a.sites.append(s);
    return a;
}

const char kScript[] = R"(
function on_tick()
    local rpm = sig("RPM")
    setSig("Limit Copy", table("Torque Limit", rpm))
    setSig("Request At 3000", table("Torque Request", 3000, sig("Pedal")))
    setSig("Spark Here", table("spark", rpm, sig("Pedal"), sig("Gear")))
end
)";

// THE DOCUMENT:
//   CAN1  Engine 0x100: RPM (u16, bits 0..15), Pedal (u8, 16..23), Gear (u8,
//         24..31).
//   Tables  Torque Limit over RPM; Torque Request over RPM and Pedal; Spark over
//           RPM, Pedal and Gear (Gear held, not interpolated); Off Table, off.
//   Script  each table read at inputs of its own: Torque Limit and Spark at
//           their tables' own inputs, Torque Request at RPM 3000.
void document(Configuration &config, const DeviceCapacity &target, const char *script = kScript)
{
    config.setCapacity(target);
    addChannel(config, QStringLiteral("RPM"), QStringLiteral("u16"), 0, 65535);
    addChannel(config, QStringLiteral("Pedal"), QStringLiteral("u8"), 0, 255);
    addChannel(config, QStringLiteral("Gear"), QStringLiteral("u8"), 0, 255);
    for (const char *out : {"Torque Limit", "Torque Request", "Spark", "Off Out", "Limit Copy",
                            "Request At 3000", "Spark Here"})
        addChannel(config, QString::fromLatin1(out), QStringLiteral("float"), -1e9, 1e9);
    config.bus[0].enabled = true;
    config.bus[0].rateKbps = 500;
    CommsSection engine;
    engine.name = QStringLiteral("Engine");
    engine.device = SectionDevice::ReceiveMessage;
    engine.alignment = SectionAlignment::WordSwap;
    engine.baseAddress = 0x100;
    engine.messageLengthBytes = 8;
    engine.defaultValueOnTimeout = false;
    engine.rows << row(QStringLiteral("RPM"), 0, 16) << row(QStringLiteral("Pedal"), 16, 8)
                << row(QStringLiteral("Gear"), 24, 8);
    config.bus[0].sections << engine;

    LookupTable limit;
    limit.axes = 1;
    limit.outputChannel = QStringLiteral("Torque Limit");
    limit.x = axis(QStringLiteral("RPM"), {1000, 2000, 4000, 6000, 7000});
    limit.values = {100, 180, 320.5, 300, 250};
    LookupTable request;
    request.axes = 2;
    request.outputChannel = QStringLiteral("Torque Request");
    request.x = axis(QStringLiteral("RPM"), {1000, 3000, 5000});
    request.y = axis(QStringLiteral("Pedal"), {0, 50, 100});
    request.values = {0, 0, 0, 40, 120, 150, 90, 260, 330};
    LookupTable spark;
    spark.axes = 3;
    spark.outputChannel = QStringLiteral("Spark");
    spark.x = axis(QStringLiteral("RPM"), {1000, 4000});
    spark.y = axis(QStringLiteral("Pedal"), {0, 100});
    spark.z = axis(QStringLiteral("Gear"), {1, 3, 5}, /*interp=*/false);
    spark.values = {10, 30, 8, 25, 12, 32, 9, 27, 14, 35, 11, 29};
    LookupTable off;
    off.axes = 1;
    off.outputChannel = QStringLiteral("Off Out");
    off.x = axis(QStringLiteral("RPM"), {0, 1});
    off.values = {1, 2};
    off.active = false;
    config.tables << limit << request << spark << off;
    // What the script writes, read by a maths row each: a channel only the
    // script names has no slot to write.
    for (const char *out : {"Limit Copy", "Request At 3000", "Spark Here"}) {
        MathRow echo;
        echo.op = MATH_OP_ADD;
        echo.aIsChannel = true;
        echo.aChannel = QString::fromLatin1(out);
        echo.bIsChannel = false;
        echo.bConst = 0;
        echo.destChannel = QString::fromLatin1(out) + QStringLiteral(" Echo");
        config.mathRows << echo;
    }
    config.setScriptSource(QString::fromLatin1(script));
}

ScriptCompiler::Result compileIn(const Configuration &config, const QString &source)
{
    ScriptSymbols symbols;
    QString error;
    if (!ScriptSymbols::fromConfiguration(config, &symbols, &error)) {
        ScriptCompiler::Result r;
        r.error = error;
        return r;
    }
    return ScriptCompiler::compile(source, symbols);
}

QString scriptOf(const char *body)
{
    return QStringLiteral("function on_tick()\n%1\nend\n").arg(QString::fromLatin1(body));
}

ScriptHeader headerOf(const QByteArray &image)
{
    ScriptHeader h{};
    if (image.size() >= int(sizeof(h)))
        std::memcpy(&h, image.constData(), sizeof(h));
    return h;
}

QVector<ScriptInstr> codeOf(const QByteArray &image)
{
    const ScriptHeader h = headerOf(image);
    QVector<ScriptInstr> code(int(h.code_bytes / SCRIPT_INSTR_SIZE));
    if (!code.isEmpty())
        std::memcpy(code.data(), image.constData() + sizeof(ScriptHeader), h.code_bytes);
    return code;
}

// ---------------------------------------------------------------- tests

void testTarget()
{
    std::printf("the target: version 3 where the unit says so\n");
    const DeviceCapacity unit = tablesTarget();
    CHECK(unit.scriptVersion == 3 && unit.scriptTables() && unit.scriptFrames());
    CHECK(targetHas(unit, TargetFeature::ScriptTables));
    CHECK(targetLacksText(unit, TargetFeature::ScriptTables).isEmpty());
    CHECK(SCRIPT_VERSION_TABLES == 3u && SCRIPT_OP_TABLE == 0x4Bu);
    const DeviceCapacity older = olderTarget();
    CHECK(!older.scriptTables() && older.scriptFrames());
    CHECK(targetLacksText(older, TargetFeature::ScriptTables).contains(QStringLiteral("2.1.0")));
    CHECK(targetLacksText(DeviceCapacity::builtIn(), TargetFeature::ScriptTables)
              .contains(QStringLiteral("CAN Triple 2.0")));
    DeviceCapacity back;
    CHECK(DeviceCapacity::fromJson(unit.toJson(), &back) && back.scriptTables());
}

void testScript()
{
    std::printf("the script: table() by its output's name, one input per axis\n");
    Configuration config;
    document(config, tablesTarget());
    ScriptSymbols symbols;
    QString error;
    CHECK(ScriptSymbols::fromConfiguration(config, &symbols, &error));
    // The tables the unit will hold, by name; the one switched off is not there.
    CHECK(symbols.tables.size() == 3 && symbols.tablesRefusal.isEmpty());
    CHECK(symbols.tables.value(QStringLiteral("torque limit")).axes == 1
          && symbols.tables.value(QStringLiteral("torque request")).axes == 2
          && symbols.tables.value(QStringLiteral("spark")).axes == 3);
    CHECK(!symbols.tables.contains(QStringLiteral("off out")));
    CHECK(symbols.tableDefs.size() == 3 && !symbols.tableData.isEmpty());

    const ScriptCompiler::Result r = ScriptCompiler::compile(config.scriptSource(), symbols);
    if (!r.ok)
        std::printf("  line %d: %s\n", r.errorLine, qPrintable(r.error));
    CHECK(r.ok && headerOf(r.image).version == SCRIPT_VERSION_TABLES && headerOf(r.image).links == 0);
    QVector<int> read;
    for (const ScriptInstr &in : codeOf(r.image))
        if (in.op == SCRIPT_OP_TABLE)
            read.append(int(SCRIPT_TABLE_INDEX(in.imm)));
    CHECK(read == (QVector<int>{symbols.tables.value(QStringLiteral("torque limit")).index,
                                symbols.tables.value(QStringLiteral("torque request")).index,
                                symbols.tables.value(QStringLiteral("spark")).index}));
    CHECK(r.straightLineCost > 3u * script_op_cost(SCRIPT_OP_TABLE));
    // The listing names each table.
    QHash<quint16, QString> names;
    for (const ScriptSymbols::Table &t : symbols.tables)
        names.insert(quint16(t.index), t.name);
    const ScriptListing listing = disassembleScriptImage(r.image, {}, {}, names);
    int listed = 0;
    for (const ScriptListingLine &line : listing.lines)
        if (line.mnemonic == QLatin1String("TABLE")
            && (line.operands.contains(QLatin1String("(Torque Limit)"))
                || line.operands.contains(QLatin1String("(Torque Request)"))
                || line.operands.contains(QLatin1String("(Spark)"))))
            ++listed;
    CHECK(listing.valid && listed == 3);
    // Each line in full: the result, the row from 1, the name, and the three
    // inputs, the Z input's from the imm.
    QStringList want, have;
    for (const ScriptInstr &in : codeOf(r.image))
        if (in.op == SCRIPT_OP_TABLE) {
            const quint16 row = quint16(SCRIPT_TABLE_INDEX(in.imm));
            want << QStringLiteral("r%1 = table %2 (%3) at (r%4, r%5, r%6)")
                        .arg(int(in.dst))
                        .arg(int(row) + 1)
                        .arg(names.value(row))
                        .arg(int(in.a))
                        .arg(int(in.b))
                        .arg(int(SCRIPT_TABLE_Z(in.imm)));
        }
    for (const ScriptListingLine &line : listing.lines)
        if (line.mnemonic == QLatin1String("TABLE"))
            have << line.operands;
    if (have != want)
        std::printf("  listed %s\n  wanted %s\n", qPrintable(have.join(QStringLiteral(" | "))),
                    qPrintable(want.join(QStringLiteral(" | "))));
    CHECK(have == want && want.size() == 3);

    // A script that reads no table keeps the version it had.
    const ScriptCompiler::Result plain =
        compileIn(config, scriptOf("setSig(\"Limit Copy\", sig(\"RPM\") * 2)"));
    CHECK(plain.ok && headerOf(plain.image).version == 1);

    // Each wrong use, by name.
    const struct {
        const char *body;
        const char *says;
    } wrong[] = {
        {"setSig(\"Limit Copy\", table(\"Nope\", 1))", "no lookup table writes a channel named 'Nope'"},
        {"setSig(\"Limit Copy\", table(\"Off Out\", 1))", "switched off"},
        {"setSig(\"Limit Copy\", table(\"Torque Limit\"))", "has 1 axis, so it takes an input for each"},
        {"setSig(\"Limit Copy\", table(\"Torque Request\", 1))", "has 2 axes"},
        {"setSig(\"Limit Copy\", table(\"Torque Limit\", 1, 2))", "and no more"},
        {"setSig(\"Limit Copy\", table(sig(\"RPM\"), 1))", "the table's name in quotes"},
    };
    for (const auto &w : wrong) {
        const ScriptCompiler::Result bad = compileIn(config, scriptOf(w.body));
        if (bad.ok || !bad.error.contains(QLatin1String(w.says)))
            std::printf("  '%s': %s\n", w.body, qPrintable(bad.error));
        CHECK(!bad.ok && bad.error.contains(QLatin1String(w.says)));
    }
    // A function of the script's may not take the name.
    const ScriptCompiler::Result named = compileIn(
        config, QStringLiteral("local function table(x) return x end\n") + scriptOf("setSig(\"Limit Copy\", 1)"));
    CHECK(!named.ok && named.error.contains(QLatin1String("built in")));

    // A target that runs no version 3, and one that is no CAN Triple 2.0.
    Configuration older;
    document(older, olderTarget());
    const ScriptCompiler::Result refused = compileIn(older, older.scriptSource());
    CHECK(!refused.ok && refused.error.contains(QLatin1String("table() is not available"))
          && refused.error.contains(QLatin1String("2.1.0")));
    const MappingResult notMapped = mapWithScript(older);
    CHECK(!notMapped.ok());

    // A kept image: for a target without version 3, refused before anything is
    // erased; reading a table the configuration no longer has, likewise.
    Configuration kept;
    document(kept, olderTarget());
    kept.setScriptSource(QString());
    kept.setScriptBytecode(r.image);
    const MappingResult keptOld = mapWithScript(kept);
    CHECK(!keptOld.ok()
          && keptOld.errors.join(QLatin1Char('\n')).contains(QLatin1String("table() (bytecode version 3)")));
    Configuration fewer;
    document(fewer, tablesTarget());
    fewer.tables.removeLast(); // Off Table: no record either way
    fewer.tables.removeLast(); // Spark: the image reads a third table
    fewer.setScriptSource(QString());
    fewer.setScriptBytecode(r.image);
    const MappingResult gone = mapWithScript(fewer);
    CHECK(!gone.ok()
          && gone.errors.join(QLatin1Char('\n')).contains(QLatin1String("reads lookup table 3")));
}

#ifdef CT_HAS_V2_ORACLE
template <typename T>
QByteArray whole(const QVector<T> &items)
{
    return QByteArray(reinterpret_cast<const char *>(items.constData()),
                      int(items.size() * qsizetype(sizeof(T))));
}

bool sameBits(float a, float b) { return std::memcmp(&a, &b, sizeof(a)) == 0; }

void testUnit()
{
    std::printf("the unit: the script's readings are the tables' own bits\n");
    Configuration config;
    document(config, tablesTarget());
    const MappingResult r = mapWithScript(config);
    CHECK(r.ok());
    if (!r.ok()) {
        std::printf("  %s\n", qPrintable(r.errors.join(QStringLiteral("; "))));
        return;
    }
    const DeviceTables t = tablesForUnit(r.tables, tablesTarget());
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
    forms[int(DeviceTable::TableDefs)] = whole(t.tableDefs);
    forms[int(DeviceTable::TableData)] = whole(t.tableData);
    forms[int(DeviceTable::Script)] = whole(t.scriptChunks);
    const void *tables[DEVICE_TABLE_COUNT] = {};
    unsigned counts[DEVICE_TABLE_COUNT] = {};
    counts[int(DeviceTable::Messages)] = unsigned(t.messages.size());
    counts[int(DeviceTable::Signals)] = unsigned(t.signalConfigs.size());
    counts[int(DeviceTable::TableDefs)] = unsigned(t.tableDefs.size());
    counts[int(DeviceTable::TableData)] = unsigned(t.tableData.size());
    counts[int(DeviceTable::Script)] = unsigned(t.scriptChunks.size());
    for (int i = 0; i < DEVICE_TABLE_COUNT; ++i)
        tables[i] = forms[i].constData();
    const QVector<ControlCanPayload> setups = busSetupsOf(config.bus);
    const auto slot = [&r](const char *name) {
        return r.channelToSignal.value(QString::fromLatin1(name).toLower(), 0);
    };

    // RPM, Pedal and Gear at once, then three passes: between sites, on them,
    // past them, each gear.
    const struct {
        int rpm, pedal, gear;
    } at[] = {{3000, 40, 3}, {4500, 75, 5}, {1000, 0, 1}, {7500, 120, 4}, {2500, 33, 2}, {3000, 100, 0}};
    int same = 0;
    for (const auto &p : at) {
        V2oFrame in[1] = {};
        in[0].tick = 0;
        in[0].bus = 1;
        in[0].id = 0x100;
        in[0].len = 8;
        in[0].data[0] = uint8_t(p.rpm & 0xFF);
        in[0].data[1] = uint8_t(p.rpm >> 8);
        in[0].data[2] = uint8_t(p.pedal);
        in[0].data[3] = uint8_t(p.gear);
        static V2oFrame out[64];
        const int channels = int(r.tables.signalConfigs.size());
        QVector<float> values(channels);
        const long n = v2o_gateway_run(tables, counts, setups.constData(), &t.deviceChannels,
                                       &t.deviceChannelsExt, in, 1, 3, 10, out, 64, values.data(),
                                       unsigned(channels));
        CHECK(n >= 0);
        if (n < 0) {
            std::printf("  v2o_gateway_run: %ld\n", n);
            return;
        }
        const float limit = values.value(slot("Torque Limit")), copy = values.value(slot("Limit Copy"));
        const float spark = values.value(slot("Spark")), sparkHere = values.value(slot("Spark Here"));
        if (!sameBits(limit, copy) || !sameBits(spark, sparkHere))
            std::printf("  RPM %d Pedal %d Gear %d: Torque Limit %.9g / %.9g, Spark %.9g / %.9g\n",
                        p.rpm, p.pedal, p.gear, double(limit), double(copy), double(spark),
                        double(sparkHere));
        CHECK(sameBits(limit, copy) && sameBits(spark, sparkHere));
        same += 2;
        // At RPM 3000 the table's own reading is the script's at 3000.
        if (p.rpm == 3000) {
            CHECK(sameBits(values.value(slot("Torque Request")), values.value(slot("Request At 3000"))));
            ++same;
        }
        // And a reading the table could give: inside its values' range.
        CHECK(copy >= 100.0f && copy <= 320.5f);
    }
    std::printf("  %d readings, each the table's own bits\n", same);
}
#endif

} // namespace

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    QCoreApplication app(argc, argv);
    testTarget();
    testScript();
#ifdef CT_HAS_V2_ORACLE
    testUnit();
#else
    std::printf("the unit: skipped (this tree has no CAN Triple 2.0 engine)\n");
#endif
    if (fails) {
        std::printf("test_script_tables: %d of %d checks FAILED\n", fails, checks);
        return 1;
    }
    std::printf("test_script_tables: all %d checks passed\n", checks);
    return 0;
}
