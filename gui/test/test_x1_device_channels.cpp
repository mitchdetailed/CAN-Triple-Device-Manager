// The CAN Triple 2.0's own device channels, left out of a configuration made
// for the original CAN Triple (Mitch, 2026-11-07): the supply readings, vehicle
// sleep and Device Script Running (Channel::canTriple2Only). The CAN Triple
// never publishes them - its firmware is frozen at 1.0.16 - so each one cost
// such a configuration one of its 1000 channel slots to read 0 forever.
//
//   the catalogue  exactly those nine are marked, and they are its last rows;
//   the lists      a configuration's channel lists follow its target through a
//                  new document, a target change, a file, a copy and a clear,
//                  while the names stay found and reserved;
//   the mapper     a configuration for the CAN Triple maps none of them unless
//                  it reads one, which keeps its slot and is said to read 0; no
//                  other channel's slot moves; a user channel of the same name
//                  keeps its own slot; for a CAN Triple 2.0 it maps all of them;
//   the script     sig() of one the mapping left out is the 0 it reads there,
//                  with a warning, run here on the device's own interpreter;
//                  setSig() of one is refused; a CAN Triple 2.0 reads its slot.
#include <QCoreApplication>
#include <QSet>
#include <QTemporaryDir>
#include <QVector>

#include <cstdio>
#include <cstring>

#include "../src/model/channel_catalog.h"
#include "../src/model/configuration.h"
#include "../src/model/device_mapper.h"
#include "../src/protocol/capacity.h"
#include "../src/protocol/wire_structs.h"
#include "../src/scripting/script_compiler.h"

extern "C" {
#include "script_exec.h"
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

namespace {

// A CAN Triple 2.0's numbers, as far as this asks: it keeps its names apart.
DeviceCapacity canTriple2()
{
    DeviceCapacity c = DeviceCapacity::builtIn();
    c.labelBytes = 32;
    c.reported = true;
    return c;
}

const char *const kNine[] = {
    "Device Supply Voltage", "Device Supply Voltage Minimum", "Device Supply Voltage Maximum",
    "Device USB Supply Voltage", "Device Asleep", "Device CAN1 Idle Time",
    "Device CAN2 Idle Time", "Device CAN3 Idle Time", "Device Script Running",
};

bool listed(const QList<Channel> &list, const QString &name)
{
    for (const Channel &c : list)
        if (c.name.compare(name, Qt::CaseInsensitive) == 0)
            return true;
    return false;
}

void addUserChannel(Configuration &doc, const QString &name)
{
    Channel c;
    c.name = name;
    c.dataType = QStringLiteral("u16");
    c.baseResolution = 1.0;
    c.minValue = 0;
    c.maxValue = 65535;
    doc.catalog().addOrUpdateUserChannel(c);
}

// A receive message on CAN 1 carrying `channel`.
void addReceive(Configuration &doc, const QString &channel, quint32 id = 0x200)
{
    doc.bus[0].enabled = true;
    CommsSection rx;
    rx.name = QStringLiteral("Receive 0x%1").arg(id, 0, 16);
    rx.device = SectionDevice::ReceiveMessage;
    rx.alignment = SectionAlignment::WordSwap;
    rx.baseAddress = id;
    rx.messageLengthBytes = 8;
    CommsChannelRow row;
    row.channelName = channel;
    row.startBit = 0;
    row.bitLength = 16;
    row.dbcType = int(DbcType::Unsigned);
    row.dbcFactor = 1.0;
    rx.rows.append(row);
    doc.bus[0].sections.append(rx);
}

// A maths row that copies `from` into `to`: a document that READS `from`.
void addCopy(Configuration &doc, const QString &from, const QString &to)
{
    MathRow m;
    m.op = ct::MATH_OP_ADD;
    m.aIsChannel = true;
    m.aChannel = from;
    m.bIsChannel = false;
    m.bConst = 0.0;
    m.destChannel = to;
    doc.mathRows.append(m);
}

quint16 deviceSlot(const MappingResult &m, int id)
{
    return id < ct::DEVCH_COUNT ? m.tables.deviceChannels.signal_idx[id]
                            : m.tables.deviceChannelsExt.signal_idx[id - ct::DEVCH_EXT_BASE];
}

int readsZeroWarnings(const QStringList &warnings, const QString &name)
{
    int n = 0;
    for (const QString &w : warnings)
        if (w.contains(QStringLiteral("'%1'").arg(name)) && w.contains(QLatin1String("reads 0")))
            ++n;
    return n;
}

QVector<ScriptInstr> instructionsOf(const QByteArray &image)
{
    QVector<ScriptInstr> out;
    if (image.size() < int(sizeof(ScriptHeader)))
        return out;
    ScriptHeader h{};
    std::memcpy(&h, image.constData(), sizeof(h));
    const int n = qMin(int(h.code_bytes), int(image.size() - int(sizeof(h)))) / int(SCRIPT_INSTR_SIZE);
    for (int i = 0; i < n; ++i) {
        ScriptInstr in{};
        std::memcpy(&in, image.constData() + sizeof(h) + size_t(i) * SCRIPT_INSTR_SIZE, sizeof(in));
        out.append(in);
    }
    return out;
}

int countOp(const QByteArray &image, quint8 op)
{
    int n = 0;
    for (const ScriptInstr &in : instructionsOf(image))
        n += in.op == op ? 1 : 0;
    return n;
}

// The device's interpreter, over a value table of its own.
float g_values[1000];
float readValue(uint16_t i) { return i < 1000 ? g_values[i] : 0.0f; }
void writeValue(uint16_t i, float v)
{
    if (i < 1000)
        g_values[i] = v;
}

// ---------------------------------------------------------------- tests

void testCatalogue()
{
    std::printf("the catalogue: the nine, and nothing else, are the CAN Triple 2.0's\n");
    QSet<QString> marked;
    QSet<int> ids;
    const QList<Channel> &all = ChannelCatalog::deviceChannels();
    for (const Channel &c : all)
        if (c.canTriple2Only) {
            marked.insert(c.name);
            ids.insert(c.deviceChannelId);
        }
    CHECK(marked.size() == 9);
    for (const char *name : kNine)
        CHECK(marked.contains(QLatin1String(name)));
    // Every id from the supply block to the end of the list, which the frozen
    // 1.x line never reached: its last are the Tx Dropped counts.
    QSet<int> expected;
    for (int id = ct::DEVCH_SUPPLY; id < ct::DEVCH_EXT_END; ++id)
        expected.insert(id);
    CHECK(ids == expected);
    // The catalogue's LAST rows, so leaving them out moves no other slot.
    for (int i = 0; i < all.size(); ++i)
        CHECK(all[i].canTriple2Only == (i >= all.size() - 9));
    CHECK(ChannelCatalog::deviceChannelsFor(true).size() == ct::DEVCH_TOTAL);
    CHECK(ChannelCatalog::deviceChannelsFor(false).size() == ct::DEVCH_SUPPLY);
    for (const Channel &c : ChannelCatalog::deviceChannelsFor(false))
        CHECK(!c.canTriple2Only);
    // A user channel is never one, from a file or made here.
    Channel fromFile = Channel::fromJson(Channel().toJson());
    CHECK(!fromFile.canTriple2Only);
}

void testLists()
{
    std::printf("the lists: follow the target; the names stay found and reserved\n");
    Configuration doc;
    const QString asleep = QStringLiteral("Device Asleep");
    // A new document is made for the original CAN Triple (builtIn()).
    CHECK(!doc.capacity().isCanTriple2());
    CHECK(!doc.catalog().forCanTriple2());
    for (const char *name : kNine)
        CHECK(!listed(doc.catalog().allChannels(), QLatin1String(name)));
    CHECK(doc.catalog().search(asleep).isEmpty());
    CHECK(doc.catalog().search(QStringLiteral("supply")).isEmpty());
    // The CAN Triple's own device channels are offered as before.
    CHECK(listed(doc.catalog().allChannels(), QStringLiteral("Device OnTime")));
    CHECK(listed(doc.catalog().allChannels(), QStringLiteral("Device CAN3 Tx Dropped")));
    CHECK(doc.catalog().search(QStringLiteral("Tx Dropped")).size() == 3);
    // Still found by name (a reference keeps its type and unit), and reserved.
    CHECK(doc.catalog().findByName(asleep).isValid());
    CHECK(doc.catalog().findByName(asleep).canTriple2Only);
    CHECK(ChannelCatalog::isDeviceChannel(asleep));
    CHECK(doc.catalog().labelFor(QStringLiteral("Device Supply Voltage"))
          == QStringLiteral("Device Supply Voltage V"));

    // Made a CAN Triple 2.0 configuration: all of them.
    doc.setCapacity(canTriple2());
    CHECK(doc.catalog().forCanTriple2());
    for (const char *name : kNine)
        CHECK(listed(doc.catalog().allChannels(), QLatin1String(name)));
    CHECK(doc.catalog().search(asleep).size() == 1);
    CHECK(doc.catalog().search(QStringLiteral("Idle Time")).size() == 3);

    // A copy (a live view, a judged target) lists what its source lists.
    {
        Configuration copy;
        doc.copyContentTo(copy);
        CHECK(copy.catalog().forCanTriple2());
        CHECK(listed(copy.catalog().allChannels(), asleep));
    }

    // Through a file, both ways.
    QTemporaryDir dir;
    CHECK(dir.isValid());
    const QString v2Path = dir.filePath(QStringLiteral("v2.ct3"));
    const QString v1Path = dir.filePath(QStringLiteral("v1.ct3"));
    QString err;
    CHECK(doc.saveToFile(v2Path, &err));
    {
        Configuration back;
        CHECK(back.loadFromFile(v2Path, &err));
        CHECK(back.capacity().isCanTriple2());
        CHECK(back.catalog().forCanTriple2());
        CHECK(listed(back.catalog().allChannels(), asleep));
        // Over a document that was the other product.
        Configuration v1;
        v1.setCapacity(DeviceCapacity::builtIn());
        CHECK(v1.saveToFile(v1Path, &err));
        CHECK(back.loadFromFile(v1Path, &err));
        CHECK(!back.capacity().isCanTriple2());
        CHECK(!back.catalog().forCanTriple2());
        CHECK(!listed(back.catalog().allChannels(), asleep));
    }

    // Back to the original, by a target change and by a clear.
    doc.setCapacity(DeviceCapacity::builtIn());
    CHECK(!doc.catalog().forCanTriple2());
    CHECK(!listed(doc.catalog().allChannels(), asleep));
    doc.setCapacity(canTriple2());
    doc.clearContent();
    CHECK(!doc.capacity().isCanTriple2());
    CHECK(!doc.catalog().forCanTriple2());
    CHECK(!listed(doc.catalog().allChannels(), asleep));
}

void testMapper()
{
    std::printf("the mapper: the nine cost a CAN Triple configuration nothing\n");
    const QString coolant = QStringLiteral("Coolant Temp");

    // ---- a configuration for the CAN Triple that reads none of them ----
    Configuration v1;
    addUserChannel(v1, coolant);
    addReceive(v1, coolant);
    const MappingResult m1 = mapToDevice(v1);
    CHECK(m1.ok());
    CHECK(int(m1.tables.signalConfigs.size()) == 1 + ct::DEVCH_SUPPLY);
    CHECK(!m1.readsExtendedDeviceChannels && m1.extendedDeviceChannelsRead.isEmpty());
    for (const Channel &dev : ChannelCatalog::deviceChannels()) {
        const quint16 slot = deviceSlot(m1, dev.deviceChannelId);
        if (dev.canTriple2Only) {
            CHECK(slot == SIG_MSG_NONE);
            CHECK(!m1.channelToSignal.contains(dev.name.toLower()));
            CHECK(readsZeroWarnings(m1.warnings, dev.name) == 0);
        } else {
            CHECK(slot < m1.tables.signalConfigs.size());
            CHECK(m1.signalToChannel.value(int(slot)) == dev.name);
        }
    }

    // ---- the same configuration for a CAN Triple 2.0: every one ----
    Configuration v2;
    v2.setCapacity(canTriple2());
    addUserChannel(v2, coolant);
    addReceive(v2, coolant);
    const MappingResult m2 = mapToDevice(v2);
    CHECK(m2.ok());
    CHECK(int(m2.tables.signalConfigs.size()) == 1 + ct::DEVCH_TOTAL);
    QSet<int> seen;
    for (const Channel &dev : ChannelCatalog::deviceChannels()) {
        const quint16 slot = deviceSlot(m2, dev.deviceChannelId);
        CHECK(slot < m2.tables.signalConfigs.size());
        CHECK(!seen.contains(slot));
        seen.insert(slot);
        // No slot the CAN Triple's configuration has moved.
        if (!dev.canTriple2Only)
            CHECK(slot == deviceSlot(m1, dev.deviceChannelId));
    }
    CHECK(m2.channelToSignal.value(coolant.toLower(), -1) == 0
          && m1.channelToSignal.value(coolant.toLower(), -1) == 0);
    for (const char *name : kNine)
        CHECK(readsZeroWarnings(m2.warnings, QLatin1String(name)) == 0);

    // ---- a configuration for the CAN Triple that READS two of them ----
    const QString asleep = QStringLiteral("Device Asleep");
    const QString supply = QStringLiteral("Device Supply Voltage");
    addCopy(v1, asleep, QStringLiteral("Asleep Copy"));
    addCopy(v1, supply, QStringLiteral("Supply Copy"));
    const MappingResult m3 = mapToDevice(v1);
    CHECK(m3.ok());
    // The document's channels (Coolant Temp, the two it reads and the two it
    // writes), then the CAN Triple's device channels.
    CHECK(int(m3.tables.signalConfigs.size()) == 5 + ct::DEVCH_SUPPLY);
    const int asleepSlot = m3.channelToSignal.value(asleep.toLower(), -1);
    const int supplySlot = m3.channelToSignal.value(supply.toLower(), -1);
    CHECK(asleepSlot >= 0 && supplySlot >= 0);
    CHECK(deviceSlot(m3, ct::DEVCH_ASLEEP) == quint16(asleepSlot));
    CHECK(deviceSlot(m3, ct::DEVCH_SUPPLY) == quint16(supplySlot));
    CHECK(readsZeroWarnings(m3.warnings, asleep) == 1);
    CHECK(readsZeroWarnings(m3.warnings, supply) == 1);
    for (int id = ct::DEVCH_SUPPLY; id < ct::DEVCH_EXT_END; ++id)
        if (id != ct::DEVCH_ASLEEP && id != ct::DEVCH_SUPPLY)
            CHECK(deviceSlot(m3, id) == SIG_MSG_NONE);
    CHECK(m3.readsExtendedDeviceChannels);
    CHECK(m3.extendedDeviceChannelsRead.contains(ct::DEVCH_ASLEEP)
          && m3.extendedDeviceChannelsRead.contains(ct::DEVCH_SUPPLY));
    // A Send's check of a CAN Triple 2.0 configuration against a CAN Triple
    // says the same, as something that changes on that unit.
    {
        Configuration made2;
        v1.copyContentTo(made2);
        made2.setCapacity(canTriple2());
        const MappingResult as2 = mapToDevice(made2);
        CHECK(as2.ok() && readsZeroWarnings(as2.warnings, asleep) == 0);
        CHECK(int(as2.tables.signalConfigs.size()) == 5 + ct::DEVCH_TOTAL - 2);
    }

    // ---- a USER channel of one of their names, from an old file ----
    Configuration shadow;
    addUserChannel(shadow, supply);
    addReceive(shadow, supply);
    const MappingResult m4 = mapToDevice(shadow);
    CHECK(m4.ok());
    const int own = m4.channelToSignal.value(supply.toLower(), -1);
    CHECK(own == 0);
    // Its slot is its own: the list does not point the unit's supply at it.
    CHECK(deviceSlot(m4, ct::DEVCH_SUPPLY) == SIG_MSG_NONE);
    CHECK(readsZeroWarnings(m4.warnings, supply) == 0);
    CHECK(int(m4.tables.signalConfigs.size()) == 1 + ct::DEVCH_SUPPLY);
}

void testScript()
{
    std::printf("the script: sig() of one reads 0 with a warning, setSig() is refused\n");
    const char *src = "function on_tick()\n"
                      "    setSig(\"Out\", sig(\"Device Asleep\") + 7)\n"
                      "end\n";
    const QString asleep = QStringLiteral("Device Asleep");
    const auto docFor = [](Configuration &doc, const DeviceCapacity &target, const char *script) {
        doc.clear();
        doc.setCapacity(target);
        addUserChannel(doc, QStringLiteral("Out"));
        // Something reads Out, so the configuration maps it for the script.
        addCopy(doc, QStringLiteral("Out"), QStringLiteral("Out Copy"));
        doc.setScriptSource(QString::fromLatin1(script));
    };

    // ---- for the CAN Triple ----
    Configuration v1;
    docFor(v1, DeviceCapacity::builtIn(), src);
    ScriptSymbols s1;
    QString err;
    CHECK(ScriptSymbols::fromConfiguration(v1, &s1, &err));
    CHECK(s1.unpublishedDeviceChannels.size() == 9);
    for (const char *name : kNine)
        CHECK(s1.unpublishedDeviceChannels.contains(QLatin1String(name)));
    CHECK(!s1.signalIndex.contains(asleep));
    const ScriptCompiler::Result r1 = ScriptCompiler::compile(QString::fromLatin1(src), s1);
    CHECK(r1.ok);
    CHECK(r1.warnings.size() == 1);
    if (!r1.warnings.isEmpty())
        CHECK(r1.warnings.first().contains(QLatin1String("'Device Asleep' (line 2) reads 0")));
    CHECK(countOp(r1.image, SCRIPT_OP_LOADSIG) == 0);
    CHECK(countOp(r1.image, SCRIPT_OP_LOADK) >= 1);
    // On the device's own interpreter: the script reads 0 and writes 7.
    {
        const int out = s1.signalIndex.value(QStringLiteral("Out"), -1);
        CHECK(out >= 0);
        std::memset(g_values, 0, sizeof(g_values));
        const ScriptHost host = {readValue, writeValue};
        script_exec_init(&host);
        CHECK(script_exec_load(r1.image.constData(), uint32_t(r1.image.size()), 1000) == SCRIPT_OK);
        script_exec_begin_tick();
        CHECK(script_exec_on_tick() == SCRIPT_FAULT_NONE);
        CHECK(out >= 0 && g_values[out] == 7.0f);
    }
    // Through the Send's own path: it maps, attaches and reads no extended
    // device channel (there is no slot to read).
    {
        const MappingResult sent = mapWithScript(v1);
        CHECK(sent.ok());
        CHECK(!sent.tables.scriptChunks.isEmpty());
        CHECK(!sent.readsExtendedDeviceChannels);
        CHECK(int(sent.tables.signalConfigs.size()) == 2 + ct::DEVCH_SUPPLY);
    }
    // Read in a function called twice: one warning for its line.
    {
        const char *twice = "local function asleep() return sig(\"Device Asleep\") end\n"
                            "function on_tick()\n"
                            "    setSig(\"Out\", asleep() + asleep())\n"
                            "end\n";
        const ScriptCompiler::Result r = ScriptCompiler::compile(QString::fromLatin1(twice), s1);
        CHECK(r.ok);
        CHECK(readsZeroWarnings(r.warnings, asleep) == 1);
    }
    // Written: refused, saying why.
    {
        const char *writes = "function on_tick()\n"
                             "    setSig(\"Device Script Running\", 1)\n"
                             "end\n";
        const ScriptCompiler::Result r = ScriptCompiler::compile(QString::fromLatin1(writes), s1);
        CHECK(!r.ok);
        CHECK(r.error.contains(QLatin1String("only a CAN Triple 2.0 publishes")));
        CHECK(r.errorLine == 2);
    }
    // A name that is no channel at all is still that error.
    {
        const char *unknown = "function on_tick()\n"
                              "    setSig(\"Out\", sig(\"Device Nothing\"))\n"
                              "end\n";
        const ScriptCompiler::Result r = ScriptCompiler::compile(QString::fromLatin1(unknown), s1);
        CHECK(!r.ok && r.error.contains(QLatin1String("no channel named")));
    }
    // A configuration for the CAN Triple whose rows read it: the slot the
    // mapper kept (the mapper says it reads 0), so the script reads the slot.
    {
        Configuration reads;
        docFor(reads, DeviceCapacity::builtIn(), src);
        addCopy(reads, asleep, QStringLiteral("Asleep Copy"));
        ScriptSymbols s;
        CHECK(ScriptSymbols::fromConfiguration(reads, &s, &err));
        CHECK(s.signalIndex.contains(asleep));
        CHECK(!s.unpublishedDeviceChannels.contains(asleep));
        CHECK(s.unpublishedDeviceChannels.size() == 8);
        const ScriptCompiler::Result r = ScriptCompiler::compile(QString::fromLatin1(src), s);
        CHECK(r.ok && r.warnings.isEmpty());
        CHECK(countOp(r.image, SCRIPT_OP_LOADSIG) == 1);
    }

    // ---- for a CAN Triple 2.0: the channel's slot, no warning ----
    Configuration v2;
    docFor(v2, canTriple2(), src);
    ScriptSymbols s2;
    CHECK(ScriptSymbols::fromConfiguration(v2, &s2, &err));
    CHECK(s2.unpublishedDeviceChannels.isEmpty());
    CHECK(s2.signalIndex.contains(asleep));
    const ScriptCompiler::Result r2 = ScriptCompiler::compile(QString::fromLatin1(src), s2);
    CHECK(r2.ok && r2.warnings.isEmpty());
    CHECK(countOp(r2.image, SCRIPT_OP_LOADSIG) == 1);
    {
        const char *writes = "function on_tick()\n"
                             "    setSig(\"Device Script Running\", 1)\n"
                             "end\n";
        CHECK(ScriptCompiler::compile(QString::fromLatin1(writes), s2).ok);
    }
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    testCatalogue();
    testLists();
    testMapper();
    testScript();
    if (fails) {
        std::printf("test_x1_device_channels: %d of %d checks FAILED\n", fails, checks);
        return 1;
    }
    std::printf("test_x1_device_channels: all %d checks passed\n", checks);
    return 0;
}
