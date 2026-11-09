// The gateway's functions of a CAN Triple 2.0 from firmware 2.1.0 (store v26),
// in the Manager:
//
//   the report   the unit's own: messages sent on a change, on an event and on
//                receipt, alive counters, received identifiers under a mask,
//                vehicle sleep, the checksum rule, the maths ops with a memory,
//                the message options' table and its ceiling, the event log;
//   the target   each greyed with its reason on a target without it;
//   the file     schema 28's keys round-trip, and an older document reads as it
//                always did;
//   the mapper   the message options, the checksum rule and the bus setup's
//                idle time out, in msg_idx order, and back by a Get; refused, by
//                name, for a target without them;
//   checks       Check Channels on each;
//   the unit     with the CAN Triple 2.0 engine in the build (the private tree):
//                the Manager's tables, in the unit's record forms, run by the
//                unit's own engine (v2_plan_oracle.c, v2o_gateway_run) — a frame
//                forwarded on receipt with its alive counter and a Honda-style
//                checksum, a J1939-style identifier taken under a mask, a message
//                sent on a change, one on an event, the unit asleep once its
//                watched bus is quiet.
#include <QByteArray>
#include <QCoreApplication>
#include <QJsonObject>
#include <QVector>

#include <cmath>
#include <cstdio>
#include <cstring>

#include "../src/model/config_report.h"
#include "../src/model/configuration.h"
#include "../src/model/device_mapper.h"
#include "../src/model/frame_layout.h"
#include "../src/model/obd_answers.h"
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
// engine, else the built-in numbers with what the checks below ask of it.
DeviceCapacity gatewayTarget()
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
    c.tables[int(DeviceTable::Uds)] = TableCapacity{32, int(sizeof(UdsConfig))};
    c.tables[int(DeviceTable::MsgOptions)] = TableCapacity{64, int(sizeof(MessageOptionConfig))};
    c.tables[int(DeviceTable::Crc8)] = TableCapacity{100, V2_CRC8_V26_BYTES};
    c.storeVersion = EXPECTED_STORE_VERSION_2;
    c.canFeatures = CAPACITY_CAN_TX_MODES | CAPACITY_CAN_ALIVE_COUNTERS | CAPACITY_CAN_RX_ID_MASK
                    | CAPACITY_CAN_BUS_SLEEP | CAPACITY_CAN_FD_CLASSIC_DROP
                    | CAPACITY_CAN_SELECTOR_32 | CAPACITY_CAN_BRS_PER_MESSAGE
                    | CAPACITY_CAN_UDS_REQUESTS | CAPACITY_CAN_DIAG_RESPONDER
                    | CAPACITY_CAN_UDS_REQUEST_CHANNELS;
    c.crc8Features = CAPACITY_CRC8_WHOLE_ID | CAPACITY_CRC8_DATA_RUNS | CAPACITY_CRC8_LONG_RULES
                     | CAPACITY_CRC8_ALGORITHMS;
    c.mathOps = MATH_OP_COUNT;
    c.labelBytes = 32;
    c.reported = true;
    return c;
}

// The same unit on 2.0.12: none of the gateway's functions.
DeviceCapacity olderTarget()
{
    DeviceCapacity c = gatewayTarget();
    c.canFeatures &= ~int(CAPACITY_CAN_TX_MODES | CAPACITY_CAN_ALIVE_COUNTERS
                          | CAPACITY_CAN_RX_ID_MASK | CAPACITY_CAN_BUS_SLEEP
                          | CAPACITY_CAN_FD_CLASSIC_DROP | CAPACITY_CAN_DIAG_RESPONDER
                          | CAPACITY_CAN_UDS_REQUEST_CHANNELS);
    c.crc8Features &= ~int(CAPACITY_CRC8_ALGORITHMS);
    c.mathOps = MATH_OP_COUNT_BEFORE_MEMORY;
    c.deviceFeatures = 0;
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

CommsSection receive(const QString &name, quint32 id, bool extended = false)
{
    CommsSection s;
    s.name = name;
    s.device = SectionDevice::ReceiveMessage;
    s.alignment = SectionAlignment::WordSwap; // Intel
    s.baseAddress = id;
    s.extended = extended;
    s.messageLengthBytes = 8;
    s.defaultValueOnTimeout = false;
    return s;
}

CommsSection transmit(const QString &name, quint32 id, int length)
{
    CommsSection s;
    s.name = name;
    s.device = SectionDevice::TransmitMessage;
    s.alignment = SectionAlignment::WordSwap;
    s.baseAddress = id;
    s.messageLengthBytes = length;
    s.transmitRateHz = 10;
    return s;
}

// THE DOCUMENT the mapper and the unit tests share:
//   CAN1  Engine 0x100 (RPM, bits 0..15), Diag 0x18DAF1xx under mask 1FFFFF00
//         (its source address to Diag Source); watched for sleep, 1 s quiet.
//   CAN2  Fwd 0x210, Engine forwarded on receipt, an alive counter in byte 7's
//         low nibble and Honda's checksum in its high one; Status 0x220 sent on
//         a change of RPM, no heartbeat.
//   CAN3  Alarm 0x330, two frames 20 ms apart when RPM High (RPM > 3000) comes
//         true; Beacon 0x331, cyclic every 100 ms.
//   Math  RPM Rate = RATE(RPM).
void document(Configuration &config, const DeviceCapacity &target)
{
    config.setCapacity(target);
    addChannel(config, QStringLiteral("RPM"));
    addChannel(config, QStringLiteral("Diag Source"), QStringLiteral("u8"), 0, 255);
    addChannel(config, QStringLiteral("Fwd Counter"), QStringLiteral("u8"), 0, 255);
    addChannel(config, QStringLiteral("Fwd Checksum"), QStringLiteral("u8"), 0, 255);
    addChannel(config, QStringLiteral("RPM High"), QStringLiteral("boolean"), 0, 1);
    addChannel(config, QStringLiteral("RPM Rate"), QStringLiteral("float"), -1e9, 1e9);
    for (int b = 0; b < 3; ++b) {
        config.bus[b].enabled = true;
        config.bus[b].rateKbps = 500;
    }
    config.bus[0].sleepIdleMs = 1000;

    CommsSection engine = receive(QStringLiteral("Engine"), 0x100);
    engine.rows << row(QStringLiteral("RPM"), 0, 16);
    CommsSection diag = receive(QStringLiteral("Diag"), 0x18DAF100, true);
    diag.rxMasked = true;
    diag.rxIdMask = 0x1FFFFF00;
    diag.rxIdChannel = QStringLiteral("Diag Source");
    config.bus[0].sections << engine << diag;

    CommsSection fwd = transmit(QStringLiteral("Fwd"), 0x210, 8);
    fwd.device = SectionDevice::TransmitCrc8;
    fwd.txMode = CommsSection::TxMode::OnReceipt;
    fwd.txSourceBus = 1;
    fwd.txSourceMessage = QStringLiteral("Engine");
    fwd.counterEnabled = true;
    fwd.counterStartBit = 56;
    fwd.counterBits = 4;
    fwd.counterMin = 0;
    fwd.counterMax = 15;
    fwd.counterChannel = QStringLiteral("Fwd Counter");
    fwd.crcChannel = QStringLiteral("Fwd Checksum");
    fwd.crcAlgorithm = CHKALGO_SUM;
    fwd.crcWidth = 4;
    fwd.crcByteLocation = 7;
    fwd.crcBitOffset = 4;
    fwd.crcNegate = true;
    fwd.crcNibbles = true;
    fwd.crcInitValue = 8; // -(8 + sum) = 8 - sum, mod 16: Honda's
    CommsSection::CrcElement id;
    id.type = CommsSection::CrcElement::IdAll;
    id.value = 0; // by frame: 2 bytes of an 11-bit identifier
    CommsSection::CrcElement run;
    run.type = CommsSection::CrcElement::DataRun;
    run.value = 0;
    run.last = 7;
    fwd.crcElements << id << run;
    CommsSection status = transmit(QStringLiteral("Status"), 0x220, 2);
    status.txMode = CommsSection::TxMode::OnChange;
    status.txHeartbeat = false;
    status.rows << row(QStringLiteral("RPM"), 0, 16);
    config.bus[1].sections << fwd << status;

    CommsSection alarm = transmit(QStringLiteral("Alarm"), 0x330, 1);
    alarm.txMode = CommsSection::TxMode::OnEvent;
    alarm.transmitCondition = QStringLiteral("RPM High");
    alarm.txRepeats = 2;
    alarm.txGapMs = 20;
    CommsSection beacon = transmit(QStringLiteral("Beacon"), 0x331, 1);
    config.bus[2].sections << alarm << beacon;

    ConditionRow high;
    high.mode = ConditionMode::SetReset;
    high.setTerms[0].aChannel = QStringLiteral("RPM");
    high.setTerms[0].op = COND_OP_GT;
    high.setTerms[0].bConst = 3000;
    high.resetTerms[0].aChannel = QStringLiteral("RPM");
    high.resetTerms[0].op = COND_OP_LTE;
    high.resetTerms[0].bConst = 3000;
    high.outputChannel = QStringLiteral("RPM High");
    config.conditionRows << high;

    MathRow rate;
    rate.op = MATH_OP_RATE;
    rate.aIsChannel = true;
    rate.aChannel = QStringLiteral("RPM");
    rate.bIsChannel = false;
    rate.bConst = 0;
    rate.destChannel = QStringLiteral("RPM Rate");
    config.mathRows << rate;
}

bool anyContains(const QStringList &list, const QString &text)
{
    for (const QString &s : list)
        if (s.contains(text))
            return true;
    return false;
}

bool anyIssue(const QList<ValidationIssue> &issues, ValidationIssue::Severity sev, const QString &text)
{
    for (const ValidationIssue &i : issues)
        if (i.severity == sev && i.message.contains(text))
            return true;
    return false;
}

const CommsSection *find(const Configuration &config, int bus, const QString &name)
{
    for (const CommsSection &s : config.bus[bus].sections)
        if (s.name == name)
            return &s;
    return nullptr;
}

// ------------------------------------------------------------- the report
void testReport()
{
    std::printf("the report: the gateway's functions where the unit says so\n");
    const DeviceCapacity unit = gatewayTarget();
    CHECK(unit.storeVersion == EXPECTED_STORE_VERSION_2 && EXPECTED_STORE_VERSION_2 == 26);
    CHECK(unit.txModes() && unit.aliveCounters() && unit.rxIdMask() && unit.busSleep());
    CHECK(unit.fdClassicDrop() && unit.crc8Algorithms() && unit.memoryMaths());
    CHECK(unit.messageOptions() && unit.itemSizeOf(DeviceTable::MsgOptions) == 24);
    CHECK(unit.itemSizeOf(DeviceTable::Crc8) == V2_CRC8_V26_BYTES && V2_CRC8_V26_BYTES == 32);
    CHECK(unit.mathOps == MATH_OP_COUNT && MATH_OP_COUNT == 37);
#ifdef CT_HAS_V2_ORACLE
    CHECK(unit.keepsEventLog());
    CHECK(unit.plansTables() && unit.limitOf(DeviceTable::MsgOptions) > 0);
    // The plan's arithmetic knows the two new measures, or it could not cost one.
    QVector<int> counts(DEVICE_TABLE_COUNT, 0);
    counts[int(DeviceTable::Messages)] = 10;
    counts[int(DeviceTable::Signals)] = 20;
    counts[int(DeviceTable::Math)] = 5;
    counts[int(DeviceTable::MsgOptions)] = 4;
    const PlanCostResult cost = unit.planCost(planCapacities(counts));
    CHECK(cost.costed && cost.fits());
#endif
    // The file keeps what a document's target is.
    DeviceCapacity back;
    CHECK(DeviceCapacity::fromJson(unit.toJson(), &back) && back.sameTarget(unit));
    CHECK(back.deviceFeatures == unit.deviceFeatures);

    const DeviceCapacity older = olderTarget();
    CHECK(!older.txModes() && !older.aliveCounters() && !older.rxIdMask() && !older.busSleep());
    CHECK(!older.crc8Algorithms() && !older.memoryMaths() && !older.messageOptions());
    for (TargetFeature f : {TargetFeature::TxModes, TargetFeature::AliveCounters,
                            TargetFeature::RxIdMask, TargetFeature::BusSleep,
                            TargetFeature::ChecksumAlgorithms, TargetFeature::MemoryMaths}) {
        CHECK(targetHas(unit, f) && targetLacksText(unit, f).isEmpty());
        CHECK(!targetHas(older, f) && targetLacksText(older, f).contains(QStringLiteral("2.1.0")));
        CHECK(!targetHas(DeviceCapacity::builtIn(), f));
    }
}

// --------------------------------------------------------------- the file
void testFile()
{
    std::printf("the file: schema 28's keys round-trip\n");
    Configuration config;
    document(config, gatewayTarget());
    for (int b = 0; b < 3; ++b) {
        const BusConfig back = BusConfig::fromJson(config.bus[b].toJson(), 28);
        CHECK(back.sleepIdleMs == config.bus[b].sleepIdleMs);
        CHECK(back.sections.size() == config.bus[b].sections.size());
        for (int i = 0; i < back.sections.size(); ++i)
            CHECK(back.sections[i].toJson() == config.bus[b].sections[i].toJson());
    }
    const CommsSection fwd = CommsSection::fromJson(find(config, 1, QStringLiteral("Fwd"))->toJson(), 28);
    CHECK(fwd.txMode == CommsSection::TxMode::OnReceipt && fwd.txSourceBus == 1
          && fwd.txSourceMessage == QStringLiteral("Engine"));
    CHECK(fwd.counterEnabled && fwd.counterStartBit == 56 && fwd.counterBits == 4
          && fwd.counterChannel == QStringLiteral("Fwd Counter"));
    CHECK(fwd.crcAlgorithm == CHKALGO_SUM && fwd.crcWidth == 4 && fwd.crcBitOffset == 4
          && fwd.crcNegate && fwd.crcNibbles && fwd.crcInitValue == 8);
    const CommsSection diag = CommsSection::fromJson(find(config, 0, QStringLiteral("Diag"))->toJson(), 28);
    CHECK(diag.rxMasked && diag.rxIdMask == 0x1FFFFF00u && diag.rxIdChannel == QStringLiteral("Diag Source"));
    // A section without any of them writes none of the keys, so an older
    // document is the document it was.
    const QJsonObject plain = transmit(QStringLiteral("Plain"), 0x123, 8).toJson();
    for (const char *key : {"txMode", "txGapMs", "txRepeats", "txHeartbeat", "txSourceBus",
                            "txKeepLength", "counter", "rxIdMask", "rxIdChannel"})
        CHECK(!plain.contains(QLatin1String(key)));
    CHECK(!BusConfig().toJson().contains(QStringLiteral("sleepIdleMs")));
    CHECK(CommsSection::fromJson(plain, 27).txMode == CommsSection::TxMode::Standard);
    // Data IDs and the two new elements.
    CommsSection mqb = transmit(QStringLiteral("MQB"), 0x0FD, 8);
    mqb.device = SectionDevice::TransmitCrc8;
    mqb.crcPolynomial = 0x2F;
    CommsSection::CrcElement len;
    len.type = CommsSection::CrcElement::Length;
    CommsSection::CrcElement did;
    did.type = CommsSection::CrcElement::DataId;
    did.value = 1;
    did.highNibble = true;
    mqb.crcElements << len << did;
    for (int k = 0; k < 16; ++k)
        mqb.crcDataIds << (0x10 + k);
    const CommsSection mqbBack = CommsSection::fromJson(mqb.toJson(), 28);
    CHECK(mqbBack.crcElements.size() == 2
          && mqbBack.crcElements[0].type == CommsSection::CrcElement::Length
          && mqbBack.crcElements[1].type == CommsSection::CrcElement::DataId
          && mqbBack.crcElements[1].value == 1 && mqbBack.crcElements[1].highNibble);
    CHECK(mqbBack.crcDataIds == mqb.crcDataIds);
    // A 16-bit CRC's constants keep their high byte.
    CommsSection crc16 = mqb;
    crc16.crcWidth = 16;
    crc16.crcPolynomial = 0x1021;
    crc16.crcInitValue = 0xFFFF;
    const CommsSection crc16Back = CommsSection::fromJson(crc16.toJson(), 28);
    CHECK(crc16Back.crcWidth == 16 && crc16Back.crcPolynomial == 0x1021
          && crc16Back.crcInitValue == 0xFFFF);
}

// ------------------------------------------------------------- the mapper
void testMapper()
{
    std::printf("the mapper: the options, the checksum rule and the idle time, and back\n");
    Configuration config;
    document(config, gatewayTarget());
    const MappingResult r = mapToDevice(config);
    if (!r.ok())
        std::printf("  errors: %s\n", qPrintable(r.errors.join(QStringLiteral("; "))));
    CHECK(r.ok());
    const DeviceTables &t = r.tables;
    // One options record a message that does more, in msg_idx order.
    CHECK(t.msgOptions.size() == 4);
    for (int i = 1; i < t.msgOptions.size(); ++i)
        CHECK(t.msgOptions[i - 1].msg_idx < t.msgOptions[i].msg_idx);
    const auto messageOf = [&](quint32 id) {
        for (int m = 0; m < t.messages.size(); ++m)
            if (t.messages[m].can_id == id)
                return m;
        return -1;
    };
    const auto optionOf = [&](int m) -> const MessageOptionConfig * {
        for (const MessageOptionConfig &o : t.msgOptions)
            if (o.msg_idx == m)
                return &o;
        return nullptr;
    };
    const int engine = messageOf(0x100), diag = messageOf(0x18DAF100), fwd = messageOf(0x210),
              status = messageOf(0x220), alarm = messageOf(0x330);
    CHECK(engine >= 0 && diag >= 0 && fwd >= 0 && status >= 0 && alarm >= 0);
    const MessageOptionConfig *of = optionOf(fwd);
    CHECK(of && of->tx_mode == TXMODE_ON_RECEIPT && of->source == engine);
    CHECK(of && (of->flags & MSGOPT_COUNTER) && of->counter_start == 56 && of->counter_bits == 4
          && of->counter_max == 15 && !(of->flags & MSGOPT_COUNTER_MOTOROLA));
    CHECK(of && of->dest_signal_idx == r.channelToSignal.value(QStringLiteral("fwd counter")));
    const MessageOptionConfig *od = optionOf(diag);
    CHECK(od && (od->flags & MSGOPT_ID_MASK) && od->id_mask == 0x1FFFFF00u
          && od->dest_signal_idx == r.channelToSignal.value(QStringLiteral("diag source")));
    const MessageOptionConfig *os = optionOf(status);
    CHECK(os && os->tx_mode == TXMODE_ON_CHANGE && t.messages[status].period_ms == 0); // no heartbeat
    const MessageOptionConfig *oa = optionOf(alarm);
    CHECK(oa && oa->tx_mode == TXMODE_ON_EVENT && oa->repeats == 2 && oa->gap_ms == 20
          && oa->source == 0 /* the first condition */);
    // The checksum rule in its six bytes.
    CHECK(t.crc8.size() == 1);
    if (t.crc8.size() == 1) {
        const Crc8Config &cc = t.crc8[0];
        CHECK(cc.msg_idx == fwd && chkAlgo(cc.algo_width) == CHKALGO_SUM && chkWidth(cc.algo_width) == 4);
        CHECK(cc.start_bit == 60 && cc.byte_location == 7);
        CHECK((cc.flags & CHKFLAG_NEGATE) && (cc.flags & CHKFLAG_NIBBLES) && !(cc.flags & CHKFLAG_MOTOROLA));
        CHECK(cc.init_value == 8 && cc.element_count == 2);
    }
    // The maths op and the bus setup.
    CHECK(t.math.size() == 1 && t.math[0].op == MATH_OP_RATE);
    const QVector<ControlCanPayload> setups = busSetupsOf(config.bus);
    CHECK(setups.size() == 3 && setups[0].idle_ms == 1000 && setups[1].idle_ms == 0);

    // A Get brings each back as the document had it.
    Configuration back;
    QStringList notes;
    mapFromDevice(t, back, &notes, setups);
    CHECK(back.bus[0].sleepIdleMs == 1000);
    const CommsSection *bf = find(back, 1, QStringLiteral("Fwd"));
    CHECK(bf && bf->isCrc8() && bf->txMode == CommsSection::TxMode::OnReceipt
          && bf->txSourceBus == 1 && bf->txSourceMessage == QStringLiteral("Engine"));
    CHECK(bf && bf->counterEnabled && bf->counterStartBit == 56 && bf->counterBits == 4
          && bf->counterChannel == QStringLiteral("Fwd Counter"));
    CHECK(bf && bf->crcAlgorithm == CHKALGO_SUM && bf->crcWidth == 4 && bf->crcBitOffset == 4
          && bf->crcNegate && bf->crcNibbles && bf->crcInitValue == 8);
    const CommsSection *bd = find(back, 0, QStringLiteral("Diag"));
    CHECK(bd && bd->rxMasked && bd->rxIdMask == 0x1FFFFF00u && bd->rxIdChannel == QStringLiteral("Diag Source"));
    const CommsSection *bs = find(back, 1, QStringLiteral("Status"));
    CHECK(bs && bs->txMode == CommsSection::TxMode::OnChange && !bs->txHeartbeat);
    const CommsSection *ba = find(back, 2, QStringLiteral("Alarm"));
    CHECK(ba && ba->txMode == CommsSection::TxMode::OnEvent && ba->transmitCondition == QStringLiteral("RPM High")
          && ba->txRepeats == 2 && ba->txGapMs == 20);
    CHECK(back.mathRows.size() == 1 && back.mathRows[0].op == MATH_OP_RATE);
    // Mapped again, the Get's document gives the same tables.
    const MappingResult again = mapToDevice(back);
    CHECK(again.ok() && again.tables.msgOptions.size() == t.msgOptions.size());
    for (int i = 0; i < qMin(again.tables.msgOptions.size(), t.msgOptions.size()); ++i)
        CHECK(std::memcmp(&again.tables.msgOptions[i], &t.msgOptions[i], sizeof(MessageOptionConfig)) == 0);

    // The summary reads them.
    const QString report = configSummaryText(config);
    CHECK(report.contains(QStringLiteral("on receipt of CAN 1 Engine")));
    CHECK(report.contains(QStringLiteral("alive counter 4 bits at bit 56")));
    CHECK(report.contains(QStringLiteral("4-bit sum from byte 7 bit 4")));
    CHECK(report.contains(QStringLiteral("watched for sleep: 1 s quiet")));
    CHECK(report.contains(QStringLiteral("RPM Rate = rate(RPM")));
}

// ---------------------------------------------------- an older target
void testRefusals()
{
    std::printf("an older target: each refused by name, by the mapper and Check Channels\n");
    Configuration config;
    document(config, olderTarget());
    const MappingResult r = mapToDevice(config);
    CHECK(!r.ok());
    CHECK(anyContains(r.errors, QStringLiteral("sending on receipt needs a CAN Triple 2.0 with firmware 2.1.0")));
    CHECK(anyContains(r.errors, QStringLiteral("sending on a change needs")));
    CHECK(anyContains(r.errors, QStringLiteral("receiving a range of identifiers under a mask needs")));
    CHECK(anyContains(r.errors, QStringLiteral("a SUM checksum needs CAN Triple 2.0 firmware 2.1.0")));
    CHECK(anyContains(r.errors, QStringLiteral("RATE, which this configuration's target does not run")));
    const QList<ValidationIssue> issues = validateConfiguration(config);
    CHECK(anyIssue(issues, ValidationIssue::Error, QStringLiteral("watched for vehicle sleep")));
    CHECK(anyIssue(issues, ValidationIssue::Error, QStringLiteral("sent on receipt, which")));
    CHECK(anyIssue(issues, ValidationIssue::Error, QStringLiteral("has an alive counter, which")));
    CHECK(anyIssue(issues, ValidationIssue::Error, QStringLiteral("receives a range of identifiers")));
    CHECK(anyIssue(issues, ValidationIssue::Error, QStringLiteral("RATE, which this configuration's")));
    CHECK(anyIssue(issues, ValidationIssue::Error, QStringLiteral("a checksum other than a CRC-8")));
    // Tables mapped for the 2.1.0 target do not fit a unit without the table.
    Configuration ok;
    document(ok, gatewayTarget());
    const MappingResult good = mapToDevice(ok);
    CHECK(good.ok());
    CHECK(anyContains(tablesExceeding(good.tables, olderTarget()), QStringLiteral("message options")));
    CHECK(anyContains(tablesExceeding(good.tables, olderTarget()), QStringLiteral("RATE, SLEW")));
}

// ------------------------------------------------------ Check Channels
void testChecks()
{
    std::printf("Check Channels on the gateway's functions\n");
    Configuration config;
    document(config, gatewayTarget());
    QList<ValidationIssue> issues = validateConfiguration(config);
    for (const ValidationIssue &i : issues)
        if (i.severity == ValidationIssue::Error)
            std::printf("  unexpected error: %s: %s\n", qPrintable(i.location), qPrintable(i.message));
    CHECK(!anyIssue(issues, ValidationIssue::Error, QString()));

    // A forward naming no message, then a transmit one; a counter off the end of
    // its frame and over its channel; the checksum over the counter.
    CommsSection &fwd = config.bus[1].sections[0];
    fwd.txSourceMessage = QStringLiteral("Nothing");
    issues = validateConfiguration(config);
    CHECK(anyIssue(issues, ValidationIssue::Error, QStringLiteral("which is no message of this configuration")));
    fwd.txSourceBus = 2;
    fwd.txSourceMessage = QStringLiteral("Status");
    issues = validateConfiguration(config);
    CHECK(anyIssue(issues, ValidationIssue::Error, QStringLiteral("which is not a receive message")));
    fwd.txSourceBus = 1;
    fwd.txSourceMessage = QStringLiteral("Engine");
    fwd.counterStartBit = 62;
    issues = validateConfiguration(config);
    CHECK(anyIssue(issues, ValidationIssue::Error, QStringLiteral("runs off the end")));
    fwd.counterStartBit = 60; // the checksum's nibble
    issues = validateConfiguration(config);
    CHECK(anyIssue(issues, ValidationIssue::Error, QStringLiteral("the alive counter and the checksum overlap")));
    fwd.counterStartBit = 56;
    fwd.rows << row(QStringLiteral("RPM"), 56, 4);
    issues = validateConfiguration(config);
    CHECK(anyIssue(issues, ValidationIssue::Error, QStringLiteral("sits under the alive counter")));
    fwd.rows.clear();
    fwd.counterMax = 40;
    issues = validateConfiguration(config);
    CHECK(anyIssue(issues, ValidationIssue::Warning, QStringLiteral("it counts to 15")));
    fwd.counterMax = 15;
    fwd.crcWidth = 12; // past the byte it starts in
    issues = validateConfiguration(config);
    CHECK(anyIssue(issues, ValidationIssue::Error, QStringLiteral("runs off the end of the 8-byte message")));
    fwd.crcWidth = 4;
    fwd.crcAlgorithm = CHKALGO_CRC; // a CRC is 8 or 16 bits
    issues = validateConfiguration(config);
    CHECK(anyIssue(issues, ValidationIssue::Error, QStringLiteral("a CRC is 8 or 16 bits, not 4")));
    fwd.crcAlgorithm = CHKALGO_SUM;
    // The mask with nothing in it.
    config.bus[0].sections[1].rxIdMask = 0;
    issues = validateConfiguration(config);
    CHECK(anyIssue(issues, ValidationIssue::Warning, QStringLiteral("identifier mask 0 takes every")));
    config.bus[0].sections[1].rxIdMask = 0x1FFFFF00;
    // A watched bus switched off.
    config.bus[0].enabled = false;
    issues = validateConfiguration(config);
    CHECK(anyIssue(issues, ValidationIssue::Warning, QStringLiteral("a bus that is off watches nothing")));
    config.bus[0].enabled = true;
    // The frame layout reserves the counter's bits and the checksum's.
    const CommsSection &f = config.bus[1].sections[0];
    const QList<int> counter = counterBitPositions(f), checksum = checksumBitPositions(f);
    CHECK(counter == QList<int>({56, 57, 58, 59}) && checksum == QList<int>({60, 61, 62, 63}));
    CHECK(reservedBits(f).size() == 8);
}

#ifdef CT_HAS_V2_ORACLE
// A table's records in the unit's own form (config_transfer.cpp's sliceFor):
// messages and signals without their labels, the signal's upper halves after
// it, the CRC8 record's three runs; every other table whole.
template <typename T>
QByteArray whole(const QVector<T> &items)
{
    return QByteArray(reinterpret_cast<const char *>(items.constData()),
                      int(items.size() * qsizetype(sizeof(T))));
}

QVector<QByteArray> unitForms(const DeviceTables &t)
{
    QVector<QByteArray> out(DEVICE_TABLE_COUNT);
    for (const CanMessageConfig &m : t.messages)
        out[int(DeviceTable::Messages)].append(reinterpret_cast<const char *>(&m) + V2_MESSAGE_AT,
                                               V2_MESSAGE_BYTES);
    for (int i = 0; i < t.signalConfigs.size(); ++i) {
        const char *sig = reinterpret_cast<const char *>(&t.signalConfigs[i]);
        out[int(DeviceTable::Signals)].append(sig + V2_SIGNAL_AT, V2_SIGNAL_BYTES);
        const quint32 high = t.signalMuxHigh.value(i, 0u);
        out[int(DeviceTable::Signals)].append(reinterpret_cast<const char *>(&high), 4);
    }
    for (const Crc8Config &c : t.crc8) {
        const char *rec = reinterpret_cast<const char *>(&c);
        out[int(DeviceTable::Crc8)].append(rec + V2_CRC8_AT, V2_CRC8_BYTES);
        out[int(DeviceTable::Crc8)].append(rec + V2_CRC8_VALUES_AT, V2_CRC8_VALUES_BYTES);
        out[int(DeviceTable::Crc8)].append(rec + V2_CRC8_RULE_AT, V2_CRC8_RULE_BYTES);
    }
    out[int(DeviceTable::Math)] = whole(t.math);
    out[int(DeviceTable::Conditions)] = whole(t.conditions);
    out[int(DeviceTable::MsgOptions)] = whole(t.msgOptions);
    return out;
}

// Honda's checksum, as written for it: 8 minus the sum of every nibble of the
// identifier's two bytes and of the frame with the checksum's nibble 0.
int hondaNibble(quint32 id, const uint8_t *d)
{
    int s = int((id >> 12) & 0xF) + int((id >> 8) & 0xF) + int((id >> 4) & 0xF) + int(id & 0xF);
    for (int b = 0; b < 8; ++b) {
        const uint8_t x = (b == 7) ? uint8_t(d[b] & 0x0F) : d[b];
        s += (x & 0xF) + (x >> 4);
    }
    return (8 - s) & 0xF;
}

void testUnit()
{
    std::printf("the unit: the Manager's tables run by the 2.0's own engine\n");
    Configuration config;
    document(config, gatewayTarget());
    const MappingResult r = mapToDevice(config);
    CHECK(r.ok());
    if (!r.ok())
        return;
    const DeviceTables unitTables = tablesForUnit(r.tables, gatewayTarget());
    const QVector<QByteArray> forms = unitForms(unitTables);
    const void *tables[DEVICE_TABLE_COUNT] = {};
    unsigned counts[DEVICE_TABLE_COUNT] = {};
    counts[int(DeviceTable::Messages)] = unsigned(unitTables.messages.size());
    counts[int(DeviceTable::Signals)] = unsigned(unitTables.signalConfigs.size());
    counts[int(DeviceTable::Math)] = unsigned(unitTables.math.size());
    counts[int(DeviceTable::Conditions)] = unsigned(unitTables.conditions.size());
    counts[int(DeviceTable::Crc8)] = unsigned(unitTables.crc8.size());
    counts[int(DeviceTable::MsgOptions)] = unsigned(unitTables.msgOptions.size());
    for (int i = 0; i < DEVICE_TABLE_COUNT; ++i)
        tables[i] = forms[i].constData();
    const QVector<ControlCanPayload> setups = busSetupsOf(config.bus);

    // CAN1: Engine at RPM 1000 at once, the Diag group from source 0x3D at 10 ms,
    // Engine at 3500 at 20 ms, then nothing for a second and a half.
    V2oFrame in[3] = {};
    in[0].tick = 0;
    in[0].bus = 1;
    in[0].id = 0x100;
    in[0].len = 8;
    in[0].data[0] = 0xE8;
    in[0].data[1] = 0x03;
    in[1].tick = 2;
    in[1].bus = 1;
    in[1].id = 0x80000000u | 0x18DAF13Du;
    in[1].len = 8;
    in[2] = in[0];
    in[2].tick = 4;
    in[2].data[0] = 0xAC; // 3500
    in[2].data[1] = 0x0D;
    static V2oFrame out[512];
    const int channels = int(r.tables.signalConfigs.size());
    QVector<float> values(channels);
    const long n = v2o_gateway_run(tables, counts, setups.constData(), &unitTables.deviceChannels,
                                   &unitTables.deviceChannelsExt, in, 3, 300, 5, out, 512,
                                   values.data(), unsigned(channels));
    CHECK(n > 0);
    if (n <= 0) {
        std::printf("  v2o_gateway_run: %ld\n", n);
        return;
    }
    QVector<V2oFrame> fwd, status, alarm, beacon;
    for (long k = 0; k < n; ++k) {
        const V2oFrame &f = out[k];
        if (f.bus == 2 && f.id == 0x210)
            fwd << f;
        else if (f.bus == 2 && f.id == 0x220)
            status << f;
        else if (f.bus == 3 && f.id == 0x330)
            alarm << f;
        else if (f.bus == 3 && f.id == 0x331)
            beacon << f;
    }
    // Forwarded at once, each frame the received bytes with the next counter
    // value under Honda's checksum.
    CHECK(fwd.size() == 2);
    for (int k = 0; k < fwd.size(); ++k) {
        const V2oFrame &f = fwd[k];
        CHECK(f.tick == in[k * 2].tick && f.len == 8);
        CHECK(f.data[0] == in[k * 2].data[0] && f.data[1] == in[k * 2].data[1]);
        CHECK((f.data[7] & 0x0F) == k); // the alive counter
        CHECK((f.data[7] >> 4) == hondaNibble(0x210, f.data));
    }
    // On a change of RPM, and only then; no heartbeat.
    CHECK(status.size() == 2);
    if (status.size() == 2) {
        CHECK(status[0].data[0] == 0xE8 && status[1].data[0] == 0xAC && status[1].tick == 4);
    }
    // Two frames 20 ms apart when RPM High came true, then no more.
    CHECK(alarm.size() == 2);
    if (alarm.size() == 2)
        CHECK(alarm[0].tick == 4 && alarm[1].tick == 8);
    // The masked receive told Diag Source the source address.
    CHECK(values.value(r.channelToSignal.value(QStringLiteral("diag source"), 0)) == float(0x3D));
    // Asleep once CAN1 had been quiet a second: the beacon stops.
    CHECK(values.value(r.channelToSignal.value(QStringLiteral("device asleep"), 0)) == 1.0f);
    CHECK(values.value(r.channelToSignal.value(QStringLiteral("device can1 idle time"), 0)) >= 1.0f);
    int late = 0;
    for (const V2oFrame &f : beacon)
        late += f.tick >= 220 ? 1 : 0;
    CHECK(!beacon.isEmpty() && late == 0);
    // The counter's channel and the checksum's say what went last.
    CHECK(values.value(r.channelToSignal.value(QStringLiteral("fwd counter"), 0)) == 1.0f);
    if (fwd.size() == 2)
        CHECK(values.value(r.channelToSignal.value(QStringLiteral("fwd checksum"), 0))
              == float(fwd[1].data[7] >> 4));
    std::printf("  %ld frames: %lld forwarded, %lld on change, %lld on the event, %lld beacons\n", n,
                qlonglong(fwd.size()), qlonglong(status.size()), qlonglong(alarm.size()),
                qlonglong(beacon.size()));
}
#endif

// ------------------------------------------------ the diagnostic responder
// An ECU's answers (On Request, 2.1.0): CAN1 receives the engine speed on
// 0x100; "RPM Answer" answers 01 0C on 0x7E0 and 0x7DF with 41 0C and the speed
// x4, big-endian; "VIN Answer" answers 09 02 with 49 02 01 and the VIN, counted
// in "VIN Answers".
const char kVin[] = "WP0ZZZ99ZTS392124";

void responderDocument(Configuration &config, const DeviceCapacity &target)
{
    config.setCapacity(target);
    addChannel(config, QStringLiteral("RPM"));
    addChannel(config, QStringLiteral("VIN Answers"), QStringLiteral("u16"));
    config.bus[0].enabled = true;
    config.bus[0].rateKbps = 500;
    CommsSection engine = receive(QStringLiteral("Engine"), 0x100);
    engine.rows << row(QStringLiteral("RPM"), 0, 16);
    CommsSection rpm = transmit(QStringLiteral("RPM Answer"), 0x7E8, 2);
    rpm.alignment = SectionAlignment::Normal; // big-endian, as OBD-II is
    rpm.txMode = CommsSection::TxMode::OnRequest;
    rpm.diagRequest = QByteArray::fromHex("010C");
    rpm.diagFixed = QByteArray::fromHex("410C");
    rpm.diagPadByte = 0xAA;
    CommsChannelRow speed = row(QStringLiteral("RPM"), 8, 16); // LSB in byte 1: bytes 0-1, MSB first
    speed.dbcFactor = 0.25;
    rpm.rows << speed;
    CommsSection vin = transmit(QStringLiteral("VIN Answer"), 0x7E8, 0);
    vin.txMode = CommsSection::TxMode::OnRequest;
    vin.diagRequest = QByteArray::fromHex("0902");
    vin.diagFixed = QByteArray::fromHex("490201") + QByteArray(kVin);
    vin.diagPadByte = 0xAA;
    vin.diagCountChannel = QStringLiteral("VIN Answers");
    config.bus[0].sections << engine << rpm << vin;
}

void testResponder()
{
    std::printf("the diagnostic responder: answers mapped, read back and checked\n");
    Configuration config;
    responderDocument(config, gatewayTarget());
    CHECK(gatewayTarget().diagResponder() && targetHas(gatewayTarget(), TargetFeature::DiagResponder));
    CHECK(!targetHas(olderTarget(), TargetFeature::DiagResponder)
          && targetLacksText(olderTarget(), TargetFeature::DiagResponder).contains(QStringLiteral("2.1.0")));
    const QList<ValidationIssue> issues = validateConfiguration(config);
    for (const ValidationIssue &i : issues)
        if (i.severity == ValidationIssue::Error)
            std::printf("  unexpected error: %s: %s\n", qPrintable(i.location), qPrintable(i.message));
    CHECK(!anyIssue(issues, ValidationIssue::Error, QString()));
    CHECK(anyIssue(issues, ValidationIssue::Info, QStringLiteral("answers in 20 bytes")));

    // The file keeps them.
    const CommsSection vinBack =
        CommsSection::fromJson(find(config, 0, QStringLiteral("VIN Answer"))->toJson(), 28);
    CHECK(vinBack.isDiagAnswer() && vinBack.diagRequest == QByteArray::fromHex("0902")
          && vinBack.diagFixed.size() == 20 && vinBack.diagRequestAddress == 0x7E0
          && vinBack.diagFunctional && vinBack.diagFunctionalAddress == 0x7DF
          && vinBack.diagPadByte == 0xAA && vinBack.diagCountChannel == QStringLiteral("VIN Answers"));
    CHECK(!transmit(QStringLiteral("Plain"), 0x123, 8).toJson().contains(QStringLiteral("diag")));

    // The mapper: two answers never due on their own, one receive message for
    // each address however many answers share it, a responder record each.
    const MappingResult r = mapToDevice(config);
    CHECK(r.ok());
    const DeviceTables &t = r.tables;
    int answers = 0, physical = -1, functional = -1, addresses = 0;
    for (int m = 0; m < t.messages.size(); ++m) {
        const CanMessageConfig &msg = t.messages[m];
        if ((msg.flags & MSGFLAG_TRANSMIT) && (msg.tx_trigger_flags & MSGTX_DIAG_RESPONSE))
            ++answers;
        if (!(msg.flags & MSGFLAG_TRANSMIT) && (msg.tx_trigger_flags & MSGRX_DIAG_REQUEST)) {
            ++addresses;
            if (msg.can_id == 0x7E0)
                physical = m;
            if (msg.can_id == 0x7DF)
                functional = m;
        }
    }
    CHECK(answers == 2 && addresses == 2 && physical >= 0 && functional >= 0);
    CHECK(t.uds.size() == 2);
    for (const UdsConfig &uc : t.uds) {
        CHECK((uc.flags & UDSFLAG_RESPONDER) && (uc.flags & UDSFLAG_PAD) && uc.pad_byte == 0xAA);
        CHECK(uc.request_msg == physical && uc.functional_msg == functional);
        CHECK(uc.request_len == 2 && uc.response_msg < t.messages.size()
              && (t.messages[uc.response_msg].tx_trigger_flags & MSGTX_DIAG_RESPONSE));
    }
    if (t.uds.size() == 2) {
        CHECK(t.uds[0].reserved == 2 && t.uds[0].request[2] == 0x41 && t.uds[0].request[3] == 0x0C
              && t.uds[0].status_signal_idx == SIG_MSG_NONE);
        CHECK(t.uds[1].reserved == 20 && std::memcmp(t.uds[1].request + 5, kVin, 17) == 0
              && t.uds[1].status_signal_idx
                     == quint16(r.channelToSignal.value(QStringLiteral("vin answers"))));
    }
    // The buffer the unit carves for the long answer, as the unit counts it.
    CHECK(planUdsBytes(t) == 20);

    // A Get: the answers come back, the addresses as theirs and no sections of
    // their own.
    Configuration back;
    QStringList notes;
    mapFromDevice(t, back, &notes, busSetupsOf(config.bus));
    CHECK(back.bus[0].sections.size() == 3);
    const CommsSection *ra = find(back, 0, QStringLiteral("RPM Answer"));
    CHECK(ra && ra->isDiagAnswer() && ra->diagRequest == QByteArray::fromHex("010C")
          && ra->diagFixed == QByteArray::fromHex("410C") && ra->diagRequestAddress == 0x7E0
          && ra->diagFunctional && ra->diagFunctionalAddress == 0x7DF && ra->diagPadByte == 0xAA
          && ra->rows.size() == 1);
    const CommsSection *va = find(back, 0, QStringLiteral("VIN Answer"));
    CHECK(va && va->isDiagAnswer() && va->diagFixed.mid(3) == QByteArray(kVin)
          && va->diagCountChannel == QStringLiteral("VIN Answers"));
    const MappingResult again = mapToDevice(back);
    CHECK(again.ok() && again.tables.uds.size() == 2
          && std::memcmp(again.tables.uds.constData(), t.uds.constData(),
                         2 * sizeof(UdsConfig)) == 0);
    // The summary reads them.
    CHECK(configSummaryText(config).contains(QStringLiteral("answers 01 0C on 0x7E0 and 0x7DF with 41 0C")));

    // Refusals: a target that does not answer; a request of more than a
    // frame; an address another message receives; an answer twice; compound.
    Configuration older;
    responderDocument(older, olderTarget());
    CHECK(anyContains(mapToDevice(older).errors, QStringLiteral("answering diagnostic requests needs")));
    CHECK(anyIssue(validateConfiguration(older), ValidationIssue::Error,
                   QStringLiteral("answers a diagnostic request, which")));
    Configuration bad;
    responderDocument(bad, gatewayTarget());
    CommsSection &badRpm = bad.bus[0].sections[1];
    badRpm.diagRequest = QByteArray::fromHex("0102030405060708");
    QList<ValidationIssue> found = validateConfiguration(bad);
    CHECK(anyIssue(found, ValidationIssue::Error, QStringLiteral("a request is 1 to 7 bytes")));
    badRpm.diagRequest = QByteArray::fromHex("0902"); // the VIN's
    found = validateConfiguration(bad);
    CHECK(anyIssue(found, ValidationIssue::Warning, QStringLiteral("both answer it")));
    badRpm.diagRequest = QByteArray::fromHex("010C");
    bad.bus[0].sections[0].baseAddress = 0x7DF; // a receive message on the functional address
    found = validateConfiguration(bad);
    CHECK(anyIssue(found, ValidationIssue::Error, QStringLiteral("is also what CAN 1 'Engine' receives")));
    bad.bus[0].sections[0].baseAddress = 0x100;
    badRpm.compound = true;
    found = validateConfiguration(bad);
    CHECK(anyIssue(found, ValidationIssue::Error, QStringLiteral("cannot be compound")));
    badRpm.compound = false;
    badRpm.diagFixed.clear();
    badRpm.messageLengthBytes = 0;
    found = validateConfiguration(bad);
    CHECK(anyIssue(found, ValidationIssue::Error, QStringLiteral("answers with nothing")));
}

// OBD-II answers: the supported-PID bitmaps, the answers made, mapped, and
// Check Channels when a bitmap no longer says what its address answers.
void obdDocument(Configuration &config)
{
    config.setCapacity(gatewayTarget());
    addChannel(config, QStringLiteral("RPM"));
    addChannel(config, QStringLiteral("Coolant"), QStringLiteral("s16"), -40, 215);
    addChannel(config, QStringLiteral("Battery"), QStringLiteral("float"), 0, 65);
    config.bus[0].enabled = true;
    config.bus[0].rateKbps = 500;
    CommsSection engine = receive(QStringLiteral("Engine"), 0x100);
    engine.rows << row(QStringLiteral("RPM"), 0, 16);
    CommsChannelRow coolant = row(QStringLiteral("Coolant"), 16, 8);
    coolant.dbcOffset = -40;
    engine.rows << coolant;
    config.bus[0].sections << engine;
    ObdAnswerSpec spec;
    spec.padByte = 0xAA;
    spec.pids << QPair<int, QString>(0x0C, QStringLiteral("RPM"))
              << QPair<int, QString>(0x05, QStringLiteral("Coolant"))
              << QPair<int, QString>(0x42, QStringLiteral("Battery"));
    spec.vin = QString::fromLatin1(kVin);
    for (const CommsSection &s : buildObdAnswers(spec))
        config.bus[0].sections << s;
}

void testObd()
{
    std::printf("OBD-II answers: the bitmaps, the answers, and their checks\n");
    // PIDs 01, 05, 0C and 42: 01 00 says 01, 05, 0C and that 01 20 is
    // answered; 01 20 that 01 40 is; 01 40 that 42 is, and nothing past it.
    const QList<int> pids = {0x01, 0x05, 0x0C, 0x42};
    CHECK(obdSupportedBits(pids, 0x00) == 0x88100001u);
    CHECK(obdSupportedBits(pids, 0x20) == 0x00000001u);
    CHECK(obdSupportedBits(pids, 0x40) == 0x40000000u);
    CHECK(obdSupportedBits({0x02}, 0x00) == 0x40000000u); // 09 00 for the VIN alone
    const ObdAddresses standard{false, 0}, extended{true, 0x10};
    CHECK(standard.request() == 0x7E0 && standard.answer() == 0x7E8 && standard.functional() == 0x7DF);
    CHECK(extended.request() == 0x18DA10F1u && extended.answer() == 0x18DAF110u
          && extended.functional() == 0x18DB33F1u);

    Configuration config;
    obdDocument(config);
    QStringList names;
    for (const CommsSection &s : config.bus[0].sections)
        names << s.name;
    CHECK(names.contains(QStringLiteral("OBD 01 00 PIDs supported"))
          && names.contains(QStringLiteral("OBD 01 20 PIDs supported"))
          && names.contains(QStringLiteral("OBD 01 40 PIDs supported"))
          && !names.contains(QStringLiteral("OBD 01 60 PIDs supported"))
          && names.contains(QStringLiteral("OBD 01 0C Engine speed"))
          && names.contains(QStringLiteral("OBD 01 01 Monitor status"))
          && names.contains(QStringLiteral("OBD 03 Stored trouble codes"))
          && names.contains(QStringLiteral("OBD 09 00 PIDs supported"))
          && names.contains(QStringLiteral("OBD 09 02 VIN")));
    const CommsSection *speed = find(config, 0, QStringLiteral("OBD 01 0C Engine speed"));
    CHECK(speed && speed->isDiagAnswer() && speed->messageLengthBytes == 2 && speed->rows.size() == 1
          && speed->rows[0].startBit == 8 && speed->rows[0].bitLength == 16
          && speed->rows[0].dbcFactor == 0.25 && speed->alignment == SectionAlignment::Normal
          && speed->diagPadByte == 0xAA && speed->diagFixed == QByteArray::fromHex("410C"));
    // A transmit row adds its offset on the way out: J1979's -40 is +40 here.
    const CommsSection *coolantAnswer = find(config, 0, QStringLiteral("OBD 01 05 Engine coolant temperature"));
    CHECK(coolantAnswer && coolantAnswer->rows.size() == 1 && coolantAnswer->rows[0].dbcOffset == 40.0
          && coolantAnswer->rows[0].startBit == 0 && coolantAnswer->rows[0].bitLength == 8);
    const CommsSection *bitmap = find(config, 0, QStringLiteral("OBD 01 00 PIDs supported"));
    CHECK(bitmap && bitmap->diagFixed == QByteArray::fromHex("410088100001"));
    const QList<ValidationIssue> issues = validateConfiguration(config);
    for (const ValidationIssue &i : issues)
        if (i.severity == ValidationIssue::Error)
            std::printf("  unexpected error: %s: %s\n", qPrintable(i.location), qPrintable(i.message));
    CHECK(!anyIssue(issues, ValidationIssue::Error, QString()));
    CHECK(!anyIssue(issues, ValidationIssue::Warning, QStringLiteral("PIDs")));
    const MappingResult r = mapToDevice(config);
    CHECK(r.ok() && r.tables.uds.size() == 12);

    // A PID taken away: 01 00 now says one too many; a PID with no block's
    // answer is one a scan tool never asks for.
    config.bus[0].sections.removeIf([](const CommsSection &s) {
        return s.name == QStringLiteral("OBD 01 05 Engine coolant temperature");
    });
    QList<ValidationIssue> found = validateConfiguration(config);
    CHECK(anyIssue(found, ValidationIssue::Warning,
                   QStringLiteral("says the PIDs 01 05 0C 20 are supported, but this address "
                                  "answers 01 0C 20")));
    config.bus[0].sections.removeIf([](const CommsSection &s) {
        return s.name == QStringLiteral("OBD 01 40 PIDs supported");
    });
    found = validateConfiguration(config);
    CHECK(anyIssue(found, ValidationIssue::Warning, QStringLiteral("nothing on its address answers 01 40")));
}

// A UDS request carrying a channel (2.1.0): "Write" asks 2E F1 90 and the
// engine speed, big-endian at bytes 3-4, of 0x7E0 every 100 ms.
void udsWriteDocument(Configuration &config, const DeviceCapacity &target)
{
    config.setCapacity(target);
    addChannel(config, QStringLiteral("RPM"));
    config.bus[0].enabled = true;
    config.bus[0].rateKbps = 500;
    CommsSection engine = receive(QStringLiteral("Engine"), 0x100);
    engine.rows << row(QStringLiteral("RPM"), 0, 16);
    CommsSection write;
    write.name = QStringLiteral("Write");
    write.device = SectionDevice::UdsRequest;
    write.alignment = SectionAlignment::Normal;
    write.baseAddress = 0x7E0;
    write.udsResponseAddress = 0x7E8;
    write.udsRequest = QByteArray::fromHex("2EF1900000");
    write.messageLengthBytes = 3;
    write.transmitPeriodMs = 100;
    write.udsPadByte = 0xAA;
    write.udsRequestRows << row(QStringLiteral("RPM"), 32, 16); // LSB in byte 4: bytes 3-4
    config.bus[0].sections << engine << write;
}

void testUdsRequestChannels()
{
    std::printf("a UDS request's channels: mapped, read back and checked\n");
    Configuration config;
    udsWriteDocument(config, gatewayTarget());
    CHECK(targetHas(gatewayTarget(), TargetFeature::UdsRequestChannels)
          && !targetHas(olderTarget(), TargetFeature::UdsRequestChannels));
    const QList<ValidationIssue> issues = validateConfiguration(config);
    for (const ValidationIssue &i : issues)
        if (i.severity == ValidationIssue::Error)
            std::printf("  unexpected error: %s: %s\n", qPrintable(i.location), qPrintable(i.message));
    CHECK(!anyIssue(issues, ValidationIssue::Error, QString()));
    // The file keeps them; a request without them writes no key.
    const CommsSection back = CommsSection::fromJson(config.bus[0].sections[1].toJson(), 28);
    CHECK(back.udsRequestRows.size() == 1 && back.udsRequestRows[0].channelName == QStringLiteral("RPM")
          && back.udsRequestRows[0].startBit == 32);
    CommsSection plain = config.bus[0].sections[1];
    plain.udsRequestRows.clear();
    CHECK(!plain.toJson().contains(QStringLiteral("udsRequestChannels")));
    // The channel is read, not written, by the request: a rename follows it.
    CHECK(config.bus[0].sections[1].mentionsChannel(QStringLiteral("rpm")));

    const MappingResult r = mapToDevice(config);
    CHECK(r.ok());
    int request = -1;
    for (int m = 0; m < r.tables.messages.size(); ++m)
        if (r.tables.messages[m].tx_trigger_flags & MSGTX_UDS_REQUEST)
            request = m;
    CHECK(request >= 0);
    if (request < 0)
        return;
    int bound = 0;
    for (const CanSignalConfig &sig : r.tables.signalConfigs)
        if (sigMsgIdx(sig, true) == request) {
            ++bound;
            CHECK(sig.tx_source == quint16(r.channelToSignal.value(QStringLiteral("rpm")) + 1));
        }
    CHECK(bound == 1);
    Configuration got;
    QStringList notes;
    mapFromDevice(r.tables, got, &notes, busSetupsOf(config.bus));
    const CommsSection *w = find(got, 0, QStringLiteral("Write"));
    CHECK(w && w->isUds() && w->udsRequestRows.size() == 1
          && w->udsRequestRows[0].channelName == QStringLiteral("RPM")
          && w->udsRequestRows[0].startBit == 32 && w->udsRequestRows[0].bitLength == 16
          && w->rows.isEmpty());
    CHECK(configSummaryText(config).contains(QStringLiteral("request carries RPM at bit 32")));

    // Refused for a target without them, and checked inside the request.
    Configuration older;
    udsWriteDocument(older, olderTarget());
    CHECK(anyIssue(validateConfiguration(older), ValidationIssue::Error,
                   QStringLiteral("carries channels in its request")));
    CHECK(anyContains(mapToDevice(older).errors, QStringLiteral("channels in a UDS request need")));
    Configuration bad;
    udsWriteDocument(bad, gatewayTarget());
    bad.bus[0].sections[1].udsRequestRows[0].startBit = 48; // past the 5 bytes
    CHECK(anyIssue(validateConfiguration(bad), ValidationIssue::Error, QStringLiteral("in the request:")));
    bad.bus[0].sections[1].udsRequestRows[0].startBit = 32;
    bad.bus[0].sections[1].udsRequestRows << row(QStringLiteral("RPM"), 24, 16); // over the first
    CHECK(anyIssue(validateConfiguration(bad), ValidationIssue::Error, QStringLiteral("overlap")));
}

#ifdef CT_HAS_V2_ORACLE
void testUdsRequestChannelsUnit()
{
    std::printf("a UDS request's channels: the value in the request the unit sends\n");
    Configuration config;
    udsWriteDocument(config, gatewayTarget());
    const MappingResult r = mapToDevice(config);
    CHECK(r.ok());
    if (!r.ok())
        return;
    const DeviceTables unitTables = tablesForUnit(r.tables, gatewayTarget());
    QVector<QByteArray> all = unitForms(unitTables);
    all[int(DeviceTable::Uds)] = whole(unitTables.uds);
    const void *tables[DEVICE_TABLE_COUNT] = {};
    unsigned counts[DEVICE_TABLE_COUNT] = {};
    counts[int(DeviceTable::Messages)] = unsigned(unitTables.messages.size());
    counts[int(DeviceTable::Signals)] = unsigned(unitTables.signalConfigs.size());
    counts[int(DeviceTable::Uds)] = unsigned(unitTables.uds.size());
    for (int i = 0; i < DEVICE_TABLE_COUNT; ++i)
        tables[i] = all[i].constData();
    const QVector<ControlCanPayload> setups = busSetupsOf(config.bus);
    V2oFrame in[1] = {};
    in[0].tick = 0;
    in[0].bus = 1;
    in[0].id = 0x100;
    in[0].len = 8;
    in[0].data[0] = 0xB8; // 3000
    in[0].data[1] = 0x0B;
    static V2oFrame out[32];
    QVector<float> values(int(r.tables.signalConfigs.size()));
    const long n = v2o_gateway_run(tables, counts, setups.constData(), &unitTables.deviceChannels,
                                   &unitTables.deviceChannelsExt, in, 1, 30, 5, out, 32,
                                   values.data(), unsigned(values.size()));
    const uint8_t want[8] = {0x05, 0x2E, 0xF1, 0x90, 0x0B, 0xB8, 0xAA, 0xAA};
    bool seen = false;
    for (long k = 0; k < n; ++k)
        if (out[k].id == 0x7E0)
            seen = seen || std::memcmp(out[k].data, want, 8) == 0;
    CHECK(n > 0 && seen);
}

void testObdUnit()
{
    std::printf("OBD-II answers: a scan tool's first questions, answered by the unit's engine\n");
    Configuration config;
    obdDocument(config);
    const MappingResult r = mapToDevice(config);
    CHECK(r.ok());
    if (!r.ok())
        return;
    const DeviceTables unitTables = tablesForUnit(r.tables, gatewayTarget());
    QVector<QByteArray> all = unitForms(unitTables);
    all[int(DeviceTable::Uds)] = whole(unitTables.uds);
    const void *tables[DEVICE_TABLE_COUNT] = {};
    unsigned counts[DEVICE_TABLE_COUNT] = {};
    counts[int(DeviceTable::Messages)] = unsigned(unitTables.messages.size());
    counts[int(DeviceTable::Signals)] = unsigned(unitTables.signalConfigs.size());
    counts[int(DeviceTable::Uds)] = unsigned(unitTables.uds.size());
    for (int i = 0; i < DEVICE_TABLE_COUNT; ++i)
        tables[i] = all[i].constData();
    const QVector<ControlCanPayload> setups = busSetupsOf(config.bus);
    // The engine at 2000 rpm and 90 °C; then 01 00, 01 0C and 01 05 on 7DF,
    // and 03, as an ELM327 asks on connecting.
    V2oFrame in[5] = {};
    in[0].tick = 0;
    in[0].bus = 1;
    in[0].id = 0x100;
    in[0].len = 8;
    in[0].data[0] = 0xD0; // 2000
    in[0].data[1] = 0x07;
    in[0].data[2] = 130; // 90 °C, offset -40
    const auto request = [](V2oFrame &f, unsigned tick, std::initializer_list<int> b) {
        f.tick = tick;
        f.bus = 1;
        f.id = 0x7DF;
        f.len = 8;
        std::memset(f.data, 0x00, 8);
        f.data[0] = uint8_t(b.size());
        int k = 1;
        for (int x : b)
            f.data[k++] = uint8_t(x);
    };
    request(in[1], 2, {0x01, 0x00});
    request(in[2], 3, {0x01, 0x0C});
    request(in[3], 4, {0x01, 0x05});
    request(in[4], 5, {0x03});
    static V2oFrame out[16];
    QVector<float> values(int(r.tables.signalConfigs.size()));
    const long n = v2o_gateway_run(tables, counts, setups.constData(), &unitTables.deviceChannels,
                                   &unitTables.deviceChannelsExt, in, 5, 10, 5, out, 16,
                                   values.data(), unsigned(values.size()));
    CHECK(n == 4);
    if (n != 4)
        return;
    const uint8_t supported[8] = {0x06, 0x41, 0x00, 0x88, 0x10, 0x00, 0x01, 0xAA};
    const uint8_t rpm[8] = {0x04, 0x41, 0x0C, 0x1F, 0x40, 0xAA, 0xAA, 0xAA};   // 8000
    const uint8_t temp[8] = {0x03, 0x41, 0x05, 0x82, 0xAA, 0xAA, 0xAA, 0xAA};  // 130
    const uint8_t codes[8] = {0x02, 0x43, 0x00, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA};
    for (long k = 0; k < n; ++k)
        CHECK(out[k].id == 0x7E8 && out[k].len == 8);
    CHECK(std::memcmp(out[0].data, supported, 8) == 0);
    CHECK(std::memcmp(out[1].data, rpm, 8) == 0);
    CHECK(std::memcmp(out[2].data, temp, 8) == 0);
    CHECK(std::memcmp(out[3].data, codes, 8) == 0);
}

void testResponderUnit()
{
    std::printf("the diagnostic responder: the Manager's tables answering on the unit's engine\n");
    Configuration config;
    responderDocument(config, gatewayTarget());
    const MappingResult r = mapToDevice(config);
    CHECK(r.ok());
    if (!r.ok())
        return;
    const DeviceTables unitTables = tablesForUnit(r.tables, gatewayTarget());
    const QVector<QByteArray> forms = unitForms(unitTables);
    QVector<QByteArray> all = forms;
    all[int(DeviceTable::Uds)] = whole(unitTables.uds);
    const void *tables[DEVICE_TABLE_COUNT] = {};
    unsigned counts[DEVICE_TABLE_COUNT] = {};
    counts[int(DeviceTable::Messages)] = unsigned(unitTables.messages.size());
    counts[int(DeviceTable::Signals)] = unsigned(unitTables.signalConfigs.size());
    counts[int(DeviceTable::Uds)] = unsigned(unitTables.uds.size());
    for (int i = 0; i < DEVICE_TABLE_COUNT; ++i)
        tables[i] = all[i].constData();
    const QVector<ControlCanPayload> setups = busSetupsOf(config.bus);
    // The engine speed at 3000 at once; 01 0C on the functional address at
    // 10 ms; 09 02 on the physical one at 20 ms, the tool's flow control at
    // 30 ms; 01 0D (not answered) at 40 ms.
    V2oFrame in[5] = {};
    in[0].tick = 0;
    in[0].bus = 1;
    in[0].id = 0x100;
    in[0].len = 8;
    in[0].data[0] = 0xB8; // 3000
    in[0].data[1] = 0x0B;
    const auto request = [](V2oFrame &f, unsigned tick, quint32 id, std::initializer_list<int> b) {
        f.tick = tick;
        f.bus = 1;
        f.id = id;
        f.len = 8;
        std::memset(f.data, 0x55, 8);
        f.data[0] = uint8_t(b.size());
        int k = 1;
        for (int x : b)
            f.data[k++] = uint8_t(x);
    };
    request(in[1], 2, 0x7DF, {0x01, 0x0C});
    request(in[2], 4, 0x7E0, {0x09, 0x02});
    in[3].tick = 6;
    in[3].bus = 1;
    in[3].id = 0x7E0;
    in[3].len = 8;
    in[3].data[0] = 0x30; // clear to send, all, no gap
    request(in[4], 8, 0x7E0, {0x01, 0x0D});
    static V2oFrame out[64];
    const int channels = int(r.tables.signalConfigs.size());
    QVector<float> values(channels);
    const long n = v2o_gateway_run(tables, counts, setups.constData(), &unitTables.deviceChannels,
                                   &unitTables.deviceChannelsExt, in, 5, 20, 5, out, 64,
                                   values.data(), unsigned(channels));
    CHECK(n == 1 + 3);
    if (n != 4) {
        std::printf("  v2o_gateway_run: %ld\n", n);
        return;
    }
    // 01 0C: one frame, the speed x4 = 12000 = 0x2EE0, MSB first, padded.
    const uint8_t rpm[8] = {0x04, 0x41, 0x0C, 0x2E, 0xE0, 0xAA, 0xAA, 0xAA};
    CHECK(out[0].id == 0x7E8 && out[0].tick == 2 && out[0].len == 8
          && std::memcmp(out[0].data, rpm, 8) == 0);
    // 09 02: a first frame of 20 bytes, then two consecutive frames after the
    // tool's flow control.
    CHECK(out[1].id == 0x7E8 && out[1].tick == 4 && out[1].data[0] == 0x10 && out[1].data[1] == 20);
    CHECK(out[2].data[0] == 0x21 && out[3].data[0] == 0x22 && out[2].tick >= 6 && out[3].tick >= 6);
    QByteArray vin;
    vin.append(reinterpret_cast<const char *>(out[1].data + 2), 6);
    vin.append(reinterpret_cast<const char *>(out[2].data + 1), 7);
    vin.append(reinterpret_cast<const char *>(out[3].data + 1), 7);
    CHECK(vin == QByteArray::fromHex("490201") + QByteArray(kVin));
    CHECK(values.value(r.channelToSignal.value(QStringLiteral("vin answers"), 0)) == 1.0f);
}
#endif

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    testReport();
    testFile();
    testMapper();
    testRefusals();
    testChecks();
    testResponder();
    testObd();
    testUdsRequestChannels();
#ifdef CT_HAS_V2_ORACLE
    testUnit();
    testResponderUnit();
    testObdUnit();
    testUdsRequestChannelsUnit();
#else
    std::printf("(no CAN Triple 2.0 engine in this build: the unit's part is skipped)\n");
#endif
    if (fails) {
        std::printf("test_gateway_v2: %d of %d checks FAILED\n", fails, checks);
        return 1;
    }
    std::printf("test_gateway_v2: all %d checks passed\n", checks);
    return 0;
}
