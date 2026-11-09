// DBC export (model/dbc_export.*): a bus written as a .dbc reads back, through
// the same parser and conversions Import DBC uses, as the rows it was written
// from — the start bit in both byte orders, a transmit row's offset, a
// compound message's identifiers, value names, a float, the cycle time, an
// extended and an FD identifier — and what cannot be written is left out
// with a note, a Hidden message above all.
//
//   test_dbc_export --write <file>   writes the test configuration's CAN 1,
//                                    for checking with another tool (cantools)

#include <QCoreApplication>
#include <QFile>

#include <cmath>
#include <cstdio>
#include <cstring>

#include "../src/model/configuration.h"
#include "../src/model/dbc_export.h"
#include "../src/model/dbc_import.h"

static int fails = 0;

#define CHECK(cond, what)                                                                  \
    do {                                                                                   \
        if (!(cond)) {                                                                     \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, what);                     \
            ++fails;                                                                       \
        }                                                                                  \
    } while (0)

namespace {

using namespace ct;

CommsChannelRow row(const char *channel, int startBit, int bitLength, double factor = 1.0,
                    double offset = 0.0, DbcType type = DbcType::Unsigned)
{
    CommsChannelRow r;
    r.channelName = QString::fromUtf8(channel);
    r.startBit = startBit;
    r.bitLength = bitLength;
    r.dbcFactor = factor;
    r.dbcOffset = offset;
    r.dbcType = int(type);
    return r;
}

void addChannel(Configuration &config, const char *name, const char *unit, double lo = -1e9,
                double hi = 1e9, QMap<int, QString> labels = {})
{
    Channel c;
    c.name = QString::fromUtf8(name);
    c.unit = QString::fromUtf8(unit);
    c.minValue = lo;
    c.maxValue = hi;
    c.enumLabels = labels;
    c.dataType = QStringLiteral("float");
    c.userDefined = true;
    config.catalog().addOrUpdateUserChannel(c);
}

CommsSection section(const char *name, SectionDevice device, quint32 id, SectionAlignment order)
{
    CommsSection s;
    s.name = QString::fromUtf8(name);
    s.device = device;
    s.baseAddress = id;
    s.alignment = order;
    return s;
}

// Every message kind the exporter meets, on CAN 1.
void buildTestConfiguration(Configuration &config)
{
    addChannel(config, "Engine Speed", "rpm", 0, 16383.75);
    addChannel(config, "Coolant Temp", "C");
    addChannel(config, "Gear", "", -1e9, 1e9,
               { { 0, QStringLiteral("Park") }, { 1, QStringLiteral("Reverse") },
                 { 2, QStringLiteral("Neutral") }, { 3, QStringLiteral("Drive") } });
    addChannel(config, "Lateral G", "m/s/s");
    addChannel(config, "Ratio", "");
    addChannel(config, "Vehicle Speed", "km/h");
    addChannel(config, "Odometer", "km");
    addChannel(config, "Oil Temp", "C");
    addChannel(config, "Page Common", "");
    addChannel(config, "Page One", "");
    addChannel(config, "Page Two", "");
    addChannel(config, "Secret", "");

    BusConfig &bus = config.bus[0];
    bus.enabled = true;

    // Intel: every row type.
    CommsSection intel =
        section("Engine Data", SectionDevice::ReceiveMessage, 0x100, SectionAlignment::WordSwap);
    intel.rows << row("Engine Speed", 0, 16, 0.25) << row("Coolant Temp", 16, 8, 1.0, -40.0)
               << row("Gear", 24, 4) << row("Ratio", 32, 32, 1.0, 0.0, DbcType::IEEE754);
    bus.sections << intel;

    // Motorola, extended: fields that cross bytes.
    CommsSection moto = section("Chassis 2", SectionDevice::ReceiveMessage, 0x18FEF100,
                                SectionAlignment::Normal);
    moto.extended = true;
    moto.rows << row("Vehicle Speed", 8, 16, 1.0 / 256.0) // DBC start 7
              << row("Odometer", 36, 20, 5.0)             // three bytes
              << row("Lateral G", 48, 12, 0.01, 0.0, DbcType::Signed); // DBC start 43
    bus.sections << moto;

    // Transmit: the offset the other way, a cycle time, an alive counter.
    CommsSection tx =
        section("Oil Out", SectionDevice::TransmitMessage, 0x200, SectionAlignment::WordSwap);
    tx.cyclic = true;
    tx.transmitPeriodMs = 100;
    tx.rows << row("Oil Temp", 0, 16, 0.1, 40.0);
    tx.counterEnabled = true;
    tx.counterStartBit = 60;
    tx.counterBits = 4;
    bus.sections << tx;

    // Compound: one selector byte, a row common to both pages.
    CommsSection compound =
        section("Paged", SectionDevice::ReceiveMessage, 0x300, SectionAlignment::WordSwap);
    compound.compound = true;
    for (int page = 1; page <= 2; ++page) {
        CompoundIdentifier id;
        id.byteOffset = 0;
        id.idMask = 0xFF;
        id.id = quint32(page);
        id.configured = true;
        id.rows << row("Page Common", 8, 8)
                << row(page == 1 ? "Page One" : "Page Two", 16, 16);
        compound.identifiers << id;
    }
    bus.sections << compound;

    // FD transmit, 64 bytes.
    CommsSection fd =
        section("Wide", SectionDevice::TransmitMessage, 0x500, SectionAlignment::WordSwap);
    fd.fd = true;
    fd.messageLengthBytes = 64;
    fd.cyclic = true;
    fd.transmitRateHz = 20;
    fd.rows << row("Engine Speed", 480, 16, 0.25);
    bus.sections << fd;

    // Left out, each with a note.
    CommsSection hidden =
        section("Private", SectionDevice::ReceiveMessage, 0x400, SectionAlignment::WordSwap);
    hidden.protection = CommsProtection::Hidden;
    hidden.rows << row("Secret", 0, 8);
    bus.sections << hidden;
    CommsSection uds = section("Ask ECU", SectionDevice::UdsRequest, 0x7E0, SectionAlignment::Normal);
    bus.sections << uds;
    CommsSection again =
        section("Engine Again", SectionDevice::ReceiveMessage, 0x100, SectionAlignment::WordSwap);
    again.rows << row("Gear", 0, 8);
    bus.sections << again;
    CommsSection uneven =
        section("Uneven", SectionDevice::ReceiveMessage, 0x310, SectionAlignment::WordSwap);
    uneven.compound = true;
    for (int i = 0; i < 2; ++i) {
        CompoundIdentifier id;
        id.byteOffset = i;
        id.idMask = 0xFF;
        id.id = 1;
        id.configured = true;
        id.rows << row("Page One", 16, 8);
        uneven.identifiers << id;
    }
    bus.sections << uneven;
    // Silent: a relay, and a message that is Off.
    CommsSection relay = section("Pass", SectionDevice::MessageRelay, 0x600, SectionAlignment::Normal);
    bus.sections << relay;
    CommsSection off = section("Unused", SectionDevice::Off, 0x700, SectionAlignment::Normal);
    bus.sections << off;
}

const DbcMessage *messageWithId(const DbcFile &file, quint32 id)
{
    for (const DbcMessage &m : file.messages)
        if (m.canId == id)
            return &m;
    return nullptr;
}

const DbcSignal *signalNamed(const DbcMessage &m, const char *name)
{
    for (const DbcSignal &s : m.signalList)
        if (s.name == QLatin1String(name))
            return &s;
    return nullptr;
}

// `sig` imported back as a row is `want`.
bool sameRow(const DbcSignal *sig, const CommsChannelRow &want, bool transmit)
{
    if (!sig)
        return false;
    const CommsChannelRow got = transmit ? transmitRowFromDbcSignal(*sig, want.channelName)
                                         : rowFromDbcSignal(*sig, want.channelName);
    return got.startBit == want.startBit && got.bitLength == want.bitLength
           && got.dbcType == want.dbcType && got.dbcFactor == want.dbcFactor
           && got.dbcOffset == want.dbcOffset;
}

void testHelpers()
{
    // The start-bit conversion is the importer's, inverted: every field that
    // fits a 64-byte frame, both byte orders.
    bool inverse = true;
    for (int length = 1; length <= 32; ++length)
        for (int lsb = 0; lsb < 512; ++lsb)
            for (bool big : { false, true }) {
                const int start = lsbToDbcStartBit(lsb, length, big);
                if (start < 0)
                    continue;
                inverse = inverse && dbcStartBitToLsb(start, length, big) == lsb;
            }
    CHECK(inverse, "lsbToDbcStartBit is dbcStartBitToLsb's inverse");
    CHECK(lsbToDbcStartBit(8, 16, true) == 7 && lsbToDbcStartBit(0, 16, false) == 0,
          "a Motorola word's start bit is its most significant bit");
    CHECK(lsbToDbcStartBit(0, 16, true) == -1, "a Motorola field past byte 0 is refused");

    CHECK(dbcIdentifier(QStringLiteral("Engine Speed")) == QLatin1String("Engine_Speed")
              && dbcIdentifier(QStringLiteral("2nd Gear")) == QLatin1String("_2nd_Gear")
              && dbcIdentifier(QStringLiteral("  a-b ")) == QLatin1String("a_b")
              && dbcIdentifier(QString()) == QLatin1String("_"),
          "names as DBC identifiers");
    CHECK(channelNameFromDbcSignal(dbcIdentifier(QStringLiteral("Engine Speed")))
              == QLatin1String("Engine Speed"),
          "a name comes back with its spaces");

    CHECK(dbcNumber(0.1) == QLatin1String("0.1") && dbcNumber(-0.0) == QLatin1String("0")
              && dbcNumber(-40) == QLatin1String("-40") && dbcNumber(0.25) == QLatin1String("0.25"),
          "numbers in their shortest form");
    bool exact = true;
    for (double v : { 1.0 / 256.0, 0.100000001490116, 1e-5, 4294967295.0, -2147483648.0,
                      16383.75, 3.0e38 })
        exact = exact && dbcNumber(v).toDouble() == v;
    CHECK(exact, "every number reads back exactly");
}

void testRoundTrip()
{
    Configuration config;
    buildTestConfiguration(config);
    const DbcExport out = exportDbc(config, 0, QStringLiteral("CAN Triple Device Manager 1.3.0"));
    QStringList warnings;
    const DbcFile file = parseDbc(out.text, &warnings);
    CHECK(warnings.isEmpty(), "the file parses without a warning");
    for (const QString &w : warnings)
        std::printf("  warning: %s\n", qPrintable(w));
    CHECK(out.messages == 5 && file.messages.size() == 5, "five messages written");
    CHECK(out.text.contains(QStringLiteral("\r\n")) && !out.text.contains(QStringLiteral("\n\n")),
          "lines end CR LF");

    // Intel, every row type.
    const DbcMessage *intel = messageWithId(file, 0x100);
    CHECK(intel && intel->name == QLatin1String("Engine_Data") && !intel->extended
              && intel->dlc == 8 && intel->transmitter == QLatin1String("Vector__XXX"),
          "a receive message's BO_");
    if (intel) {
        const CommsSection &s = config.bus[0].sections[0];
        bool rows = true;
        for (const CommsChannelRow &r : s.rows)
            rows = rows
                   && sameRow(signalNamed(*intel, qPrintable(dbcIdentifier(r.channelName))), r,
                              false);
        CHECK(rows, "an Intel message's rows come back");
        const DbcSignal *gear = signalNamed(*intel, "Gear");
        CHECK(gear && gear->valueNames.size() == 4 && gear->valueNames.value(3) == QLatin1String("Drive"),
              "value names as VAL_");
        if (gear) {
            const Channel back = channelFromDbcSignal(*gear, QStringLiteral("Gear"));
            CHECK(back.enumLabels == config.catalog().findByName(QStringLiteral("Gear")).enumLabels,
                  "value names come back as the channel's");
        }
        const DbcSignal *ratio = signalNamed(*intel, "Ratio");
        CHECK(ratio && ratio->valueType == 1, "a float as SIG_VALTYPE_ 1");
        const DbcSignal *speed = signalNamed(*intel, "Engine_Speed");
        CHECK(speed && speed->minValue == 0 && speed->maxValue == 16383.75
                  && speed->unit == QLatin1String("rpm"),
              "a channel's range and unit");
        const DbcSignal *coolant = signalNamed(*intel, "Coolant_Temp");
        CHECK(coolant && coolant->minValue == -40 && coolant->maxValue == 215,
              "a field's span where the channel states none");
    }

    // Motorola, extended.
    const DbcMessage *moto = messageWithId(file, 0x18FEF100);
    CHECK(moto && moto->extended && (moto->rawId & 0x80000000u), "an extended identifier");
    if (moto) {
        const CommsSection &s = config.bus[0].sections[1];
        const DbcSignal *speed = signalNamed(*moto, "Vehicle_Speed");
        CHECK(speed && speed->bigEndian && speed->startBit == 7, "Motorola start bit is the MSB");
        bool rows = true;
        for (const CommsChannelRow &r : s.rows)
            rows = rows
                   && sameRow(signalNamed(*moto, qPrintable(dbcIdentifier(r.channelName))), r,
                              false);
        CHECK(rows, "a Motorola message's rows come back");
        CHECK(speed && alignmentForDbcSignal(*speed) == SectionAlignment::Normal,
              "Motorola imports as the section's byte order");
    }

    // Transmit: the offset negated, the period, the counter.
    const DbcMessage *tx = messageWithId(file, 0x200);
    CHECK(tx && tx->transmitter == QLatin1String("CAN_Triple") && tx->cycleTimeMs == 100,
          "a transmit message: sent by the unit, its period");
    if (tx) {
        const DbcSignal *oil = signalNamed(*tx, "Oil_Temp");
        CHECK(oil && oil->offset == -40.0, "a transmit row's offset, as a receiver decodes it");
        CHECK(sameRow(oil, config.bus[0].sections[2].rows[0], true),
              "a transmit row comes back as one");
        const DbcSignal *counter = signalNamed(*tx, "Alive_Counter");
        CHECK(counter && counter->startBit == 60 && counter->bitLength == 4,
              "the alive counter a receiver checks");
    }

    // Compound.
    const DbcMessage *paged = messageWithId(file, 0x300);
    CHECK(paged && paged->hasMultiplexing() && paged->multiplexor(), "a multiplexor");
    if (paged && paged->multiplexor()) {
        const CommsSection &s = config.bus[0].sections[3];
        const DbcSignal *common = signalNamed(*paged, "Page_Common");
        CHECK(common && !common->isMultiplexed, "a row of every page is one plain signal");
        bool pages = true;
        for (int k = 0; k < 2; ++k) {
            const CompoundIdentifier &id = s.identifiers[k];
            int offset = -1;
            quint32 value = 0, mask = 0;
            pages = pages
                    && muxSelectorForValue(*paged->multiplexor(), int(id.id), &offset, &value,
                                           &mask)
                    && offset == id.byteOffset && mask == id.idMask && value == id.id;
            const DbcSignal *own = signalNamed(*paged, k == 0 ? "Page_One" : "Page_Two");
            pages = pages && own && own->isMultiplexed && own->muxValue == int(id.id)
                    && sameRow(own, id.rows[1], false);
        }
        CHECK(pages, "each identifier comes back as its multiplexor value");
    }

    // FD.
    const DbcMessage *wide = messageWithId(file, 0x500);
    CHECK(wide && wide->dlc == 64 && wide->cycleTimeMs == 50, "an FD message's length and rate");
    CHECK(out.text.contains(QStringLiteral("BA_ \"VFrameFormat\" BO_ 1280 14;"))
              && out.text.contains(QStringLiteral("BA_ \"VFrameFormat\" BO_ 2566844672 1;"))
              && out.text.contains(QStringLiteral("BA_ \"BusType\" \"CAN FD\";")),
          "frame formats and the bus type");

    // Left out, and said.
    CHECK(!messageWithId(file, 0x400) && !out.text.contains(QStringLiteral("Secret")),
          "a Hidden message is not in the file");
    const QString notes = out.notes.join(QLatin1Char('\n'));
    CHECK(notes.contains(QStringLiteral("'Private' is marked Hidden")), "... and is noted");
    CHECK(notes.contains(QStringLiteral("'Ask ECU' is a UDS request")), "a UDS request noted");
    CHECK(notes.contains(QStringLiteral("'Engine Again' has the identifier 0x100")),
          "a repeated identifier noted");
    CHECK(notes.contains(QStringLiteral("'Uneven' is compound")), "an uneven compound noted");
    CHECK(out.notes.size() == 4 && !notes.contains(QStringLiteral("Pass"))
              && !notes.contains(QStringLiteral("Unused")),
          "a relay and an Off message pass without a note");
    CHECK(!messageWithId(file, 0x310) && !messageWithId(file, 0x600) && !messageWithId(file, 0x700),
          "none of them written");
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc == 3 && std::strcmp(argv[1], "--write") == 0) {
        Configuration config;
        buildTestConfiguration(config);
        const DbcExport out = exportDbc(config, 0, QStringLiteral("test_dbc_export"));
        QFile f(QString::fromLocal8Bit(argv[2]));
        if (!f.open(QIODevice::WriteOnly))
            return 2;
        f.write(out.text.toLatin1());
        return 0;
    }
    testHelpers();
    testRoundTrip();
    if (fails) {
        std::printf("%d FAILURES\n", fails);
        return 1;
    }
    std::printf("test_dbc_export: all passed\n");
    return 0;
}
