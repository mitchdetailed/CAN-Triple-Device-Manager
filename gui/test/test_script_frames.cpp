// The device script's frame buffers (bytecode version 2; a CAN Triple 2.0 from
// firmware 2.0.12; script_vm.h, FRAMES) in the Manager:
//
//   the target   the unit's report says it runs version 2 and how much its
//                links may take, and charges the frame opcodes their costs;
//                ScriptFrames where it does, the reason where it does not, and
//                all of it through the .ct3's capacity and back;
//   the mapper   a transmit message sent by the script alone goes as the unit's
//                MSGTX_SCRIPT_ONLY and comes back from a Get; refused, by name,
//                for a target that would send it on its period instead; Check
//                Channels says the same, the summary says so, and the file
//                keeps it;
//   the script   compiled against the configuration's messages by their
//                Communications names; its buffers' RAM counted in the
//                configuration's (memoryUseOf); a script that uses frames
//                refused for a target that does not run them, and a kept image
//                whose links no longer name the right messages refused before
//                anything is erased; the listing names the links;
//   the unit     with the CAN Triple 2.0 engine in the build (the private tree):
//                the Manager's tables and compiled script run by the unit's own
//                engine, received frames in and the replies the script sends
//                out, and the RAM its SAVE counts equal to what the Manager
//                works out.
#include <QByteArray>
#include <QCoreApplication>
#include <QJsonObject>
#include <QVector>
#include <QtEndian>

#include <cstdio>
#include <cstring>

#include "../src/model/config_report.h"
#include "../src/model/configuration.h"
#include "../src/model/device_mapper.h"
#include "../src/model/plan_budget.h"
#include "../src/model/target_features.h"
#include "../src/model/validation.h"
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
        if (getenv("FRAMES_TRACE"))                                                      \
            std::printf("  check %d (line %d)\n", checks, __LINE__);                    \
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
long v2o_script_run(const void *messages, unsigned nm, const void *channels, unsigned ns,
                    const void *chunks, unsigned nchunks, const V2oFrame *in, unsigned nin,
                    unsigned ticks, V2oFrame *out, unsigned max_out, float *values,
                    uint32_t *need, uint8_t *verdict);
}
#endif

namespace {

// A CAN Triple 2.0 on 2.0.12: the unit's own report where the build has the
// engine, else the numbers that report states.
DeviceCapacity framesTarget()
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
    c.labelBytes = 32;
    c.scriptVersion = 2;
    c.scriptMaxLinks = 16;
    c.scriptMaxDepth = 32;
    c.scriptMaxSends = 8;
    c.scriptFramePool = 8192;
    c.reported = true;
    return c;
}

// The same unit on firmware before 2.0.12.
DeviceCapacity olderTarget()
{
    DeviceCapacity c = framesTarget();
    c.scriptVersion = 1;
    c.scriptMaxLinks = c.scriptMaxDepth = c.scriptMaxSends = c.scriptFramePool = 0;
    return c;
}

void addChannel(Configuration &config, const char *name)
{
    Channel c;
    c.name = QString::fromLatin1(name);
    c.dataType = QStringLiteral("u8");
    c.baseResolution = 1.0;
    c.minValue = 0;
    c.maxValue = 255;
    c.userDefined = true;
    config.catalog().addOrUpdateUserChannel(c);
}

CommsChannelRow row(const char *name, int startBit, int bits = 8)
{
    CommsChannelRow r;
    r.channelName = QString::fromLatin1(name);
    r.startBit = startBit;
    r.bitLength = bits;
    return r;
}

const char kKeypadScript[] = R"(
local keypad = buffer("Keypad Status", 8)
local reply = message("Keypad Reply")

function on_tick()
    while count(keypad) > 0 do
        local cmd = byte(keypad, 0)
        local node = bits(keypad, 8, 7)
        if cmd == 0x40 then
            setByte(reply, 0, 0x43)
            setByte(reply, 1, byte(keypad, 1))
            setSig("Reply Node", node)
            send(reply)
        end
        pop(keypad)
    end
end
)";

// A keypad on CAN 1 asking, a reply on CAN 2 that the script alone sends with
// the node it read in byte 2 (the Reply Node channel), and the script.
void keypadConfig(Configuration &config, const DeviceCapacity &target, bool scriptSent = true)
{
    config.clear();
    config.setCapacity(target);
    addChannel(config, "Keypad Cmd");
    addChannel(config, "Reply Node");
    for (int b = 0; b < 2; ++b)
        config.bus[b].enabled = true;
    CommsSection rx;
    rx.name = QStringLiteral("Keypad Status");
    rx.device = SectionDevice::ReceiveMessage;
    rx.alignment = SectionAlignment::WordSwap;
    rx.baseAddress = 0x123;
    rx.messageLengthBytes = 8;
    rx.rows << row("Keypad Cmd", 0);
    config.bus[0].sections.append(rx);
    CommsSection tx;
    tx.name = QStringLiteral("Keypad Reply");
    tx.device = SectionDevice::TransmitMessage;
    tx.alignment = SectionAlignment::WordSwap;
    tx.baseAddress = 0x456;
    tx.messageLengthBytes = 8;
    tx.transmitRateHz = 100;
    tx.scriptSent = scriptSent;
    tx.rows << row("Reply Node", 16);
    config.bus[1].sections.append(tx);
    config.setScriptSource(QString::fromLatin1(kKeypadScript));
}

const CommsSection *replySection(const Configuration &config)
{
    for (const BusConfig &bus : config.bus)
        for (const CommsSection &s : bus.sections)
            if (s.name == QLatin1String("Keypad Reply"))
                return &s;
    return nullptr;
}

// ---------------------------------------------------------------- tests

void testTarget()
{
    std::printf("the target: version 2 and its limits from the report, through the file\n");
    const DeviceCapacity unit = framesTarget();
#ifdef CT_HAS_V2_ORACLE
    // The unit's own report: version 3 from 2.1.0 (table(), test_script_tables).
    CHECK(unit.scriptFrames() && unit.scriptVersion == 3);
#else
    CHECK(unit.scriptFrames() && unit.scriptVersion == 2);
#endif
    CHECK(unit.scriptMaxLinks == 16 && unit.scriptMaxDepth == 32 && unit.scriptMaxSends == 8
          && unit.scriptFramePool == 8192);
    CHECK(targetHas(unit, TargetFeature::ScriptFrames));
    CHECK(targetLacksText(unit, TargetFeature::ScriptFrames).isEmpty());
#ifdef CT_HAS_V2_ORACLE
    // The frame opcodes' costs at their opcodes, past 1s for the gap.
    CHECK(unit.scriptCosts.size() == SCRIPT_OP_FRAME_FIRST + SCRIPT_FRAME_OP_COUNT);
    if (unit.scriptCosts.size() >= 0x50) {
        CHECK(quint8(unit.scriptCosts[0x30]) == 1 && quint8(unit.scriptCosts[0x3F]) == 1);
        CHECK(quint8(unit.scriptCosts[SCRIPT_OP_TXSEND]) == 32);
        CHECK(quint8(unit.scriptCosts[SCRIPT_OP_RXBITS]) == 3);
    }
#endif
    // Through a .ct3's capacity and back, and part of the target's identity.
    DeviceCapacity back;
    CHECK(DeviceCapacity::fromJson(unit.toJson(), &back));
    CHECK(back.sameScriptFrames(unit) && back.scriptCosts == unit.scriptCosts);
    CHECK(back.sameTarget(unit));
    CHECK(!olderTarget().sameTarget(unit));
    // Elsewhere: the original CAN Triple, and a 2.0 before 2.0.12.
    CHECK(!DeviceCapacity::builtIn().scriptFrames());
    CHECK(targetLacksText(DeviceCapacity::builtIn(), TargetFeature::ScriptFrames)
              .contains(QLatin1String("CAN Triple 2.0")));
    CHECK(targetLacksText(olderTarget(), TargetFeature::ScriptFrames)
              .contains(QLatin1String("2.0.12")));
    // A report that ends before the block runs version 1.
    {
        unsigned size = 0;
#ifdef CT_HAS_V2_ORACLE
        // The call first: in one expression with `size` the order is the
        // compiler's, and an empty array is not the report.
        const unsigned char *raw = v2o_report(&size);
        QByteArray report(reinterpret_cast<const char *>(raw), int(size));
        const int ext = 4 + int(quint8(report.at(1))) * 4;
        CHECK(report.size() == ext + int(sizeof(CapacityExtension)));
        qToLittleEndian<quint16>(308, reinterpret_cast<uchar *>(report.data()) + ext);
        report.truncate(ext + 308);
        DeviceCapacity cut;
        CHECK(parseCapacityReport(report, &cut));
        CHECK(cut.scriptVersion == 1 && !cut.scriptFrames()
              && cut.scriptCosts.size() == CAPACITY_SCRIPT_OPS);
#else
        (void)size;
#endif
    }
}

void testMapper()
{
    std::printf("the mapper: a message the script alone sends, both ways, and refused elsewhere\n");
    Configuration config;
    keypadConfig(config, framesTarget());
    const MappingResult mapped = mapWithScript(config);
    CHECK(mapped.ok());
    if (!mapped.ok()) {
        for (const QString &e : mapped.errors)
            std::printf("    %s\n", qPrintable(e));
        return;
    }
    // The rows' names, whole, for the script to name them by.
    int rxRow = -1, txRow = -1;
    for (auto it = mapped.messageToSection.constBegin(); it != mapped.messageToSection.constEnd();
         ++it) {
        if (it.value() == QLatin1String("Keypad Status"))
            rxRow = it.key();
        if (it.value() == QLatin1String("Keypad Reply"))
            txRow = it.key();
    }
    CHECK(rxRow >= 0 && txRow >= 0);
    if (txRow >= 0) {
        const CanMessageConfig &m = mapped.tables.messages[txRow];
        CHECK((m.flags & MSGFLAG_TRANSMIT) && (m.tx_trigger_flags & MSGTX_SCRIPT_ONLY));
        CHECK(!(m.tx_trigger_flags & TXTRIG_ENABLED));
    }
    // A Get brings it back.
    Configuration back;
    back.clear();
    back.setCapacity(framesTarget());
    QStringList notes;
    mapFromDevice(mapped.tables, back, &notes);
    const CommsSection *s = replySection(back);
    bool found = false;
    for (const BusConfig &bus : back.bus)
        for (const CommsSection &sec : bus.sections)
            if (sec.isTransmit() && sec.baseAddress == 0x456) {
                found = true;
                CHECK(sec.scriptSent);
            }
    CHECK(found);
    (void)s;
    // The file keeps it, and a plain message carries no trace of it.
    {
        const CommsSection *orig = replySection(config);
        CHECK(orig && orig->scriptSent);
        if (orig) {
            const QJsonObject o = orig->toJson();
            CHECK(o.value(QStringLiteral("scriptSent")).toBool());
            const CommsSection again = CommsSection::fromJson(o, configSchemaVersion());
            CHECK(again.scriptSent);
            CommsSection plain = *orig;
            plain.scriptSent = false;
            CHECK(!plain.toJson().contains(QStringLiteral("scriptSent")));
            CHECK(!CommsSection::fromJson(plain.toJson(), configSchemaVersion()).scriptSent);
        }
    }
    // The summary says so.
    CHECK(configSummaryText(config).contains(QLatin1String("sent by the device script")));

    // A target that would send it on its period instead: refused by the mapper
    // and by Check Channels, with the reason.
    Configuration old;
    keypadConfig(old, olderTarget());
    old.setScriptSource(QString());
    const MappingResult refused = mapToDevice(old);
    CHECK(!refused.ok()
          && refused.errors.join(QLatin1Char('\n')).contains(QLatin1String("sent by the device script")));
    bool flagged = false;
    for (const ValidationIssue &i : validateConfiguration(old))
        if (i.severity == ValidationIssue::Error
            && i.message.contains(QLatin1String("sent by the device script")))
            flagged = true;
    CHECK(flagged);
}

void testScript()
{
    std::printf("the script: names from Communications, its RAM counted, refused where it cannot run\n");
    Configuration config;
    keypadConfig(config, framesTarget());
    const MappingResult mapped = mapWithScript(config);
    CHECK(mapped.ok() && !mapped.tables.scriptChunks.isEmpty());
    if (!mapped.ok())
        return;
    const QByteArray image =
        scriptImageFromChunks(mapped.tables.scriptChunks, int(mapped.tables.signalConfigs.size()))
            .image;
    CHECK(image.size() > int(sizeof(ScriptHeader)));
    ScriptHeader h{};
    std::memcpy(&h, image.constData(), sizeof(h));
    CHECK(h.version == 2 && h.links == 2);
    // The buffers' RAM: one buffer of 8 classic frames and one message.
    CHECK(planScriptFrameBytes(mapped.tables) == 8 + 8 * 16 + 8);
    CHECK(planBufferBytes(mapped.tables) == planUdsBytes(mapped.tables) + 144);
    const MemoryUse use = memoryUseOf(mapped.tables);
    if (use.costed) {
        // The same configuration without the script uses 144 bytes less.
        Configuration bare;
        keypadConfig(bare, framesTarget());
        bare.setScriptSource(QString());
        const MemoryUse without = memoryUseOf(mapWithScript(bare).tables);
        CHECK(use.ramUsed - without.ramUsed == 144);
    }

    // The listing names the links and the functions.
    QHash<quint16, QString> messageNames;
    for (auto it = mapped.messageToSection.constBegin(); it != mapped.messageToSection.constEnd();
         ++it)
        messageNames.insert(quint16(it.key()), it.value());
    const ScriptListing listing = disassembleScriptImage(image, {}, messageNames);
    CHECK(listing.valid && listing.version == 2 && listing.links.size() == 2);
    if (!listing.valid)
        std::printf("    the listing refused the image: %s\n", qPrintable(listing.error));
    if (listing.links.size() == 2) {
        CHECK(listing.links[0].contains(QLatin1String("buffer of message"))
              && listing.links[0].contains(QLatin1String("Keypad Status"))
              && listing.links[0].contains(QLatin1String("8 frames")));
        CHECK(listing.links[1].contains(QLatin1String("Keypad Reply"))
              && listing.links[1].contains(QLatin1String("to send")));
    }
    bool sawSend = false, sawBits = false;
    for (const ScriptListingLine &l : listing.lines) {
        sawSend |= l.mnemonic == QLatin1String("TXSEND") && l.operands.contains(QLatin1String("send(L1)"));
        sawBits |= l.mnemonic == QLatin1String("RXBITS")
                   && l.operands.contains(QLatin1String("bits(L0, 8, 7)"));
    }
    CHECK(sawSend && sawBits);
    CHECK(scriptListingSummary(listing).contains(QLatin1String("Frame links")));

    // The reply's own channel, which the unit packs over a send's bytes, from
    // the slot the script's setSig writes (the simulator records its value at
    // each send); the keypad's message, received, packs nothing.
    {
        const ScriptSymbols syms = ScriptSymbols::fromMapping(mapped);
        int replies = 0, statuses = 0;
        for (const ScriptMessage &m : syms.messages) {
            if (m.name == QLatin1String("Keypad Reply")) {
                ++replies;
                CHECK(m.packed.size() == 1);
                if (m.packed.size() == 1)
                    CHECK(m.packed[0].channel == QLatin1String("Reply Node")
                          && m.packed[0].slot
                                 == syms.signalIndex.value(QStringLiteral("Reply Node"), 0xFFFF));
            }
            if (m.name == QLatin1String("Keypad Status")) {
                ++statuses;
                CHECK(m.packed.isEmpty());
            }
        }
        CHECK(replies == 1 && statuses == 1);
    }

    // A target without frame buffers: the compile says why.
    Configuration old;
    keypadConfig(old, olderTarget(), false);
    const MappingResult oldMapped = mapWithScript(old);
    CHECK(!oldMapped.ok()
          && oldMapped.errors.join(QLatin1Char('\n')).contains(QLatin1String("2.0.12")));

    // A kept image (a Get's) whose links no longer name the right messages: the
    // receive and transmit sections swapped places since it was read.
    {
        Configuration kept;
        keypadConfig(kept, framesTarget());
        kept.setScriptSource(QString()); // a retained image never overrides written Lua
        kept.setScriptBytecode(image);
        CHECK(!kept.hasScriptSource());
        CHECK(mapWithScript(kept).ok()); // as read: fine
        std::swap(kept.bus[0].sections, kept.bus[1].sections);
        // Bus 2 now carries the receive message first, and the rows moved.
        const MappingResult moved = mapWithScript(kept);
        CHECK(!moved.ok()
              && moved.errors.join(QLatin1Char('\n')).contains(QLatin1String("messages have changed")));
        // And a kept version-2 image for a target that runs version 1.
        Configuration olderKept;
        keypadConfig(olderKept, olderTarget());
        olderKept.setScriptSource(QString());
        olderKept.setScriptBytecode(image);
        for (BusConfig &bus : olderKept.bus)
            for (CommsSection &sec : bus.sections)
                sec.scriptSent = false;
        const MappingResult oldKept = mapWithScript(olderKept);
        CHECK(!oldKept.ok()
              && oldKept.errors.join(QLatin1Char('\n')).contains(QLatin1String("bytecode version 2")));
    }
}

#ifdef CT_HAS_V2_ORACLE
// The records as a Send writes them to a CAN Triple 2.0 (config_transfer.cpp,
// sliceFor): a message without its label, a channel without its label and
// with its compound identifier's upper halves.
QByteArray unitMessages(const DeviceTables &t)
{
    QByteArray out;
    for (const CanMessageConfig &m : t.messages)
        out.append(reinterpret_cast<const char *>(&m) + V2_MESSAGE_AT, V2_MESSAGE_BYTES);
    return out;
}

QByteArray unitSignals(const DeviceTables &t)
{
    QByteArray out;
    for (int i = 0; i < t.signalConfigs.size(); ++i) {
        const auto *s = reinterpret_cast<const char *>(&t.signalConfigs[i]);
        out.append(s + V2_SIGNAL_AT, V2_SIGNAL_BYTES);
        char high[4];
        qToLittleEndian<quint32>(t.signalMuxHigh.value(i), high);
        out.append(high, 4);
    }
    return out;
}

void testUnit()
{
    std::printf("the unit: the Manager's tables and script on the 2.0's own engine\n");
    const DeviceCapacity target = framesTarget();
    Configuration config;
    keypadConfig(config, target);
    const MappingResult mapped = mapWithScript(config);
    CHECK(mapped.ok());
    if (!mapped.ok())
        return;
    const DeviceTables unit = tablesForUnit(mapped.tables, target);
    if (getenv("FRAMES_TRACE"))
        for (int i = 0; i < unit.signalConfigs.size(); ++i) {
            const CanSignalConfig &s = unit.signalConfigs[i];
            const QString name = i < mapped.tables.signalLabels.size()
                                     ? QString::fromUtf8(mapped.tables.signalLabels[i])
                                     : QString();
            if (sigMsgIdx(s, true) != SIG_MSG_NONE || name.contains(QLatin1String("Reply"))
                || name.contains(QLatin1String("Keypad")))
                std::printf("    signal %d '%s' msg %d active %d tx_source %d start %d len %d\n", i,
                            qPrintable(name), int(sigMsgIdx(s, true)), int(sigIsActive(s)),
                            int(s.tx_source), int(sigStartBit(s)), int(sigBitLength(s)));
        }
    const QByteArray messages = unitMessages(unit);
    const QByteArray channels = unitSignals(unit);
    const int nm = int(unit.messages.size()), ns = int(unit.signalConfigs.size());
    const int nchunks = int(unit.scriptChunks.size());

    V2oFrame in[4] = {};
    auto frame = [&](int k, uint32_t tick, std::initializer_list<int> bytes) {
        in[k].tick = tick;
        in[k].bus = 1;
        in[k].id = 0x123;
        in[k].len = 8;
        int n = 0;
        for (int b : bytes)
            in[k].data[n++] = uint8_t(b);
    };
    frame(0, 1, {0x40, 0x85});
    frame(1, 1, {0x41, 0x22});
    frame(2, 3, {0x40, 0x07});
    frame(3, 3, {0x40, 0x10}); // two asks in one tick: two replies
    V2oFrame out[64] = {};
    QVector<float> values(ns);
    uint32_t need = 0;
    uint8_t verdict = 0xFF;
    const long n = v2o_script_run(messages.constData(), unsigned(nm), channels.constData(),
                                  unsigned(ns), unit.scriptChunks.constData(), unsigned(nchunks),
                                  in, 4, 6, out, 64, values.data(), &need, &verdict);
    CHECK(n >= 0 && verdict == SCRIPT_OK);
    if (n < 0) {
        std::printf("    the unit refused the Send: %ld\n", n);
        return;
    }
    QVector<V2oFrame> replies;
    for (long i = 0; i < n; ++i)
        if (out[i].bus == 2 && out[i].id == 0x456)
            replies.append(out[i]);
    // Sent by the script alone: nothing on its period over six ticks, and a
    // reply for each ask, in order, in the tick it arrived.
    CHECK(replies.size() == 3);
    for (const V2oFrame &f : replies)
        if (getenv("FRAMES_TRACE"))
            std::printf("    tick %u: %02X %02X %02X %02X %02X %02X %02X %02X\n", f.tick, f.data[0],
                        f.data[1], f.data[2], f.data[3], f.data[4], f.data[5], f.data[6],
                        f.data[7]);
    if (replies.size() == 3) {
        CHECK(replies[0].tick == 1 && replies[0].data[0] == 0x43 && replies[0].data[1] == 0x85
              && replies[0].data[2] == 5); // Reply Node: bits 8..14 of 0x85
        CHECK(replies[1].tick == 3 && replies[1].data[1] == 0x07 && replies[1].data[2] == 7);
        CHECK(replies[2].tick == 3 && replies[2].data[1] == 0x10 && replies[2].data[2] == 0x10);
        CHECK(replies[2].len == 8 && replies[2].data[7] == 0);
    }
    // The RAM the unit's SAVE counted is what the Manager works out: the
    // tables' slices, the references, the UDS buffers and the script's frame
    // buffers, and the queues' floors.
    const PlanCostResult cost = target.planCost(planCapacities(tableCountsOf(unit)),
                                                valueNamesOf(unit), notesSlotsOf(unit));
    if (cost.costed) {
        const qint64 manager =
            target.arenaWithReferences(cost.arenaBytes, planReferences(unit), planBufferBytes(unit));
        CHECK(qint64(need) == manager);
        if (qint64(need) != manager)
            std::printf("    the unit counted %u bytes, the Manager %lld\n", need,
                        static_cast<long long>(manager));
    }

    // The same message on its period as well: the script's replies come
    // between its own frames.
    Configuration both;
    keypadConfig(both, target, false);
    const MappingResult bothMapped = mapWithScript(both);
    CHECK(bothMapped.ok());
    if (!bothMapped.ok())
        return;
    const DeviceTables bothUnit = tablesForUnit(bothMapped.tables, target);
    const QByteArray bm = unitMessages(bothUnit), bs = unitSignals(bothUnit);
    const long n2 = v2o_script_run(bm.constData(), unsigned(bothUnit.messages.size()),
                                   bs.constData(), unsigned(bothUnit.signalConfigs.size()),
                                   bothUnit.scriptChunks.constData(),
                                   unsigned(bothUnit.scriptChunks.size()), in, 4, 6, out, 64,
                                   values.data(), &need, &verdict);
    int fromScript = 0, periodic = 0;
    for (long i = 0; i < n2; ++i) {
        if (out[i].bus != 2 || out[i].id != 0x456)
            continue;
        if (out[i].data[0] == 0x43)
            ++fromScript;
        else
            ++periodic;
    }
    CHECK(n2 >= 0 && fromScript == 3 && periodic >= 4);
}
#endif

} // namespace

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0); // a crash still shows how far it got
    QCoreApplication app(argc, argv);
    testTarget();
    testMapper();
    testScript();
#ifdef CT_HAS_V2_ORACLE
    testUnit();
#else
    std::printf("the unit: skipped (this tree has no CAN Triple 2.0 engine)\n");
#endif
    if (fails) {
        std::printf("test_script_frames: %d of %d checks FAILED\n", fails, checks);
        return 1;
    }
    std::printf("test_script_frames: all %d checks passed\n", checks);
    return 0;
}
