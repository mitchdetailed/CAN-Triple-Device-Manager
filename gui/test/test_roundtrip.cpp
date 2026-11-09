// Console self-test: protocol framing, COBS, CRC, extraction mapping, document
// JSON round-trips, the access passwords and the .ct3s secure container.
// Exits 0 on success, 1 on first failure.
#include <QCoreApplication>
#include <QEventLoop>
#include <QHash>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QTemporaryFile>

#include <cmath>
#include <QElapsedTimer>

#include <cstdio>
#include <cstring>

#include <QDateTime>
#include <QMessageAuthenticationCode>
#include <QPasswordDigestor>

#include <QSet>

#include "../src/model/access_keys.h"
#include "../src/model/channel_catalog.h"
#include "../src/model/config_lock.h"
#include "../src/model/config_report.h"
#include "../src/model/configuration.h"
#include "../src/model/dbc_import.h"
#include "../src/model/device_mapper.h"
#include "../src/model/frame_layout.h" // identifierBitPositions
#include "../src/model/plan_budget.h"
#include "../src/model/config_file.h"
#include "../src/model/secure_file.h"
#include "../src/model/sealed_stream.h"
#include "../src/model/unit_target.h"
#include "seal.h"
#include "../src/model/validation.h"
#include "../src/protocol/asc_log.h"
#include "../src/protocol/can_log_export.h"
#include "../src/protocol/cobs.h"
#include "../src/protocol/config_transfer.h"
#include "../src/protocol/crc16.h"
#include "../src/protocol/device_link.h"
#include "../src/protocol/framer.h"
#include "../src/protocol/stored_project.h"
#include "fake_device_link.h"

// The bytecode format a retained script image is written in, so this file can
// build one the DEVICE's own verifier accepts rather than a blob that only
// proves base64 survives a round trip.
extern "C" {
#include "script_vm.h"
}

static int failures = 0;

// The schema this build writes — kConfigSchemaVersion in configuration.cpp,
// which is file-static there. Every CommsSection::fromJson call below that is
// re-reading something this build just WROTE passes it: the pre-14 legacy
// protection keys migrate only when the file actually predates 14, so handing
// such a call a stale number would ratchet a Read Only section into Hidden.
static constexpr int kCurrentSchemaVersion = 28;
// A .ct3 fileVersion this build has never heard of, for checking that a file
// from a NEWER release is refused rather than half-read. DERIVED, not typed:
// it was the literal 14 until 2.3.0, the 13 -> 14 schema bump caught it up, and
// the test then asserted that the CURRENT version is rejected — precisely the
// failure the previous comment predicted here and did not prevent.
static constexpr int kFutureSchemaProbe = kCurrentSchemaVersion + 1;


#define CHECK(cond)                                                                              \
    do {                                                                                         \
        if (!(cond)) {                                                                           \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                          \
            ++failures;                                                                          \
        }                                                                                        \
    } while (0)

// CHECK that returns. Some cases below dereference what they have just checked
// for, and a soft CHECK would carry straight on into the crash.
#define RT_REQUIRE(cond)                                                                         \
    do {                                                                                         \
        if (!(cond)) {                                                                           \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                          \
            ++failures;                                                                          \
            return;                                                                              \
        }                                                                                        \
    } while (0)

// The body of a format-2 .ct3, for the checks that assert on what the writer
// PUT IN THE FILE rather than on what a reload produces. Reading the file as
// JSON is what these used to do and it no longer works: the body is sealed, and
// going through the container is the only honest way to look at it. A round
// trip through Configuration would prove something weaker — it cannot tell a
// key that was written from one the loader defaulted.
static QJsonObject configBodyOf(const QString &path)
{
    QByteArray plain;
    if (!ct::readBinaryConfigFile(path, &plain, nullptr, nullptr))
        return QJsonObject();
    return QJsonDocument::fromJson(plain).object();
}

// Give a condition the Reset that makes it behave like the level these tests
// were written against: the exact inverse of its Set, which is also what the
// migration writes into every configuration loaded from an older file.
static void giveInverseReset(ct::ConditionRow &c)
{
    CHECK(ct::invertConditionExpr(c.setTerms, c.setJoiners, &c.resetTerms, &c.resetJoiners));
}

using namespace ct;

static void testCrc()
{
    // CRC16-CCITT-FALSE reference vector
    const char *digits = "123456789";
    CHECK(crc16(reinterpret_cast<const uint8_t *>(digits), 9) == 0x29B1);
}

static void testCobs()
{
    const QList<QByteArray> cases = {
        QByteArray(),
        QByteArray("\x00", 1),
        QByteArray("\x00\x00", 2),
        QByteArray("\x11\x22\x00\x33", 4),
        QByteArray("\x11\x22\x33\x44", 4),
        QByteArray(253, 'x'),
        QByteArray(254, 'x'),
        QByteArray(255, 'x'),
        QByteArray(300, 'x') + QByteArray(1, '\0') + QByteArray(300, 'y'),
    };
    for (const QByteArray &input : cases) {
        const QByteArray encoded = cobsEncode(input);
        CHECK(!encoded.contains('\0'));
        const QByteArray decoded = cobsDecode(encoded);
        CHECK(decoded == input);
    }
}

static void testFramer()
{
    const QByteArray payload("\x01\x02\x03\x00\xFF", 5);
    const QByteArray frame = buildFrame(CMD_WRITE_MSG_CFG, payload);
    CHECK(frame.startsWith('\0'));
    CHECK(frame.endsWith('\0'));

    FrameSplitter splitter;
    // Split the frame across two feeds, with printf noise in front.
    QList<Packet> packets = splitter.feed("Bus1 RX id=0x640 dlc=8\r\n" + frame.left(3));
    CHECK(packets.isEmpty());
    packets = splitter.feed(frame.mid(3));
    CHECK(packets.size() == 1);
    if (packets.size() == 1) {
        CHECK(packets[0].cmd == CMD_WRITE_MSG_CFG);
        CHECK(packets[0].payload == payload);
    }

    // Two frames back-to-back plus garbage chunk between them.
    packets = splitter.feed(frame + QByteArray("garbage") + QByteArray(1, '\0') + frame);
    CHECK(packets.size() == 2);

    // A multi-kilobyte run of delimiter-free garbage — a wrong baud rate, or a
    // hostile device — must be handled cheaply and drop nothing valid. This is
    // the O(n^2) resync trap: the splitter used to try every suffix of the
    // chunk from offset 1, each an O(n) decode, so 8 KB of noise was ~30M
    // byte-operations that froze the UI thread. The window fix bounds it. Timed
    // so a regression to O(n^2) blows the budget rather than merely slowing.
    {
        QByteArray flood(8000, '\x5A'); // no 0x00 anywhere, so one giant chunk
        QElapsedTimer t;
        t.start();
        packets = splitter.feed(flood + QByteArray(1, '\0'));
        const qint64 ms = t.elapsed();
        CHECK(packets.isEmpty());
        CHECK(ms < 200); // O(n^2) here is seconds; the window keeps it well under
        // And a real frame arriving right after the flood is still recovered —
        // the garbage must not have wedged or mis-synced the splitter.
        packets = splitter.feed(frame);
        CHECK(packets.size() == 1);
        // A valid frame carrying noise glued to its front INSIDE an
        // over-window chunk: the frame is a suffix, so the bounded search must
        // still find it.
        QByteArray noisyBig = QByteArray(6000, '\x5A') + frame.mid(1);
        packets = splitter.feed(noisyBig);
        CHECK(packets.size() == 1);
        if (packets.size() == 1)
            CHECK(packets[0].payload == payload);
    }

    // Corrupted CRC must be dropped silently.
    QByteArray bad = frame;
    bad[bad.size() - 3] = char(bad[bad.size() - 3] ^ 0x01);
    packets = splitter.feed(bad);
    CHECK(packets.isEmpty());

    // Firmware frames carry only a TRAILING delimiter, so printf noise glues
    // onto the front of the encoded bytes — the splitter must resync.
    const QByteArray firmwareStyle = frame.mid(1); // strip the leading 0x00
    packets = splitter.feed(QByteArray("Bus2 RX id=0x1A0 dlc=8\r\n") + firmwareStyle);
    CHECK(packets.size() == 1);
    if (packets.size() == 1)
        CHECK(packets[0].payload == payload);

    // Wire limit. This used to read "under the firmware's 128-byte hazard" —
    // the v1 RX-DMA fault that set MAX_TX_PAYLOAD at 112 in the first place.
    // That fault has been fixed since circular DMA landed (FIRMWARE-NOTES #5),
    // and the cap is now 496 payload bytes inside a 512-byte wire frame,
    // matched by a 1 KB rxBuffer on the device. What the limit protects is no
    // longer a hardware bug but the receive buffer's real size, which makes it
    // no less worth asserting: a frame past it is not rejected, it is lapped.
    const QByteArray maxPayload(MAX_TX_PAYLOAD, '\xAA');
    // A worst-case frame is 4 header + 496 payload + 2 CRC = 502 raw bytes;
    // COBS adds one code byte per block (at most ceil(502/254) = 2) and the two
    // delimiters bring it to 506, six under the 512-byte cap. Both delimiters
    // count toward MAX_TX_WIRE_BYTES, which is why there is no slack term here.
    CHECK(buildFrame(CMD_WRITE_SIG_CFG, maxPayload).size() <= 506);
    CHECK(buildFrame(CMD_WRITE_SIG_CFG, maxPayload).size() <= MAX_TX_WIRE_BYTES);
    CHECK(4 + MAX_TX_PAYLOAD + 2 /* raw */ + 2 /* COBS */ + 2 /* delimiters */
          <= MAX_TX_WIRE_BYTES);
    // Nothing this host sends can exceed that, because every write chunk is
    // sized against MAX_TX_PAYLOAD. (test_firmware_link checks all of them, and
    // checks that each is maximal as well as legal; this is the one that keeps
    // the framer's own limit honest against the record that grew.)
    CHECK(4 + WRITE_CHUNK_SIGNALS * int(sizeof(CanSignalConfig)) <= MAX_TX_PAYLOAD);
}

static void testExtraction()
{
    // Intel (Word Swap): 16-bit unsigned at start bit 16
    CommsChannelRow row;
    row.startBit = 16;
    row.bitLength = 16;
    row.dbcType = int(DbcType::Unsigned);
    ExtractionFields f;
    QString reason;
    CHECK(computeExtraction(row, SectionAlignment::WordSwap, 8, &f, &reason));
    CHECK(f.byteOrder == 0);
    CHECK(f.startBit == 16);
    CHECK(f.bitLength == 16);
    CHECK(f.valueType == SIGNAL_TYPE_UINT16);

    // Signed narrows to the smallest int that fits
    row.startBit = 0;
    row.bitLength = 8;
    row.dbcType = int(DbcType::Signed);
    CHECK(computeExtraction(row, SectionAlignment::WordSwap, 8, &f, &reason));
    CHECK(f.valueType == SIGNAL_TYPE_INT8);
    CHECK(f.bitLength == 8);

    // IEEE754 forces a 32-bit float regardless of the requested bit length
    row.startBit = 0;
    row.bitLength = 16; // ignored
    row.dbcType = int(DbcType::IEEE754);
    CHECK(computeExtraction(row, SectionAlignment::WordSwap, 8, &f, &reason));
    CHECK(f.bitLength == 32);
    CHECK(f.valueType == SIGNAL_TYPE_FLOAT);

    // Motorola (Normal): the start bit is the signal's LSB. A 16-bit field
    // over bytes 2..3 (value = data[2]<<8 | data[3]) has its LSB at byte 3
    // bit 0 = start bit 24; the walk ascends data[3] then steps to byte 2.
    row.startBit = 24;
    row.bitLength = 16;
    row.dbcType = int(DbcType::Unsigned);
    CHECK(computeExtraction(row, SectionAlignment::Normal, 8, &f, &reason));
    CHECK(f.byteOrder == 1);
    CHECK(f.startBit == 24);
    CHECK(f.bitLength == 16);

    // The classic top-of-frame Motorola field (value = data[0]<<8 | data[1]):
    // LSB at byte 1 bit 0 = start bit 8, walking bytes 1 then 0.
    row.startBit = 8;
    row.bitLength = 16;
    CHECK(computeExtraction(row, SectionAlignment::Normal, 8, &f, &reason));
    CHECK(f.startBit == 8);

    // Intel field past DLC rejected
    row.startBit = 56;
    row.bitLength = 16;
    row.dbcType = int(DbcType::Unsigned);
    CHECK(!computeExtraction(row, SectionAlignment::WordSwap, 8, &f, &reason));

    // Motorola field that underflows past byte 0 rejected: from byte 0 bit 7
    // one more bit would step to byte -1.
    row.startBit = 7;
    row.bitLength = 16;
    CHECK(!computeExtraction(row, SectionAlignment::Normal, 8, &f, &reason));

    // Start byte outside the frame rejected outright.
    row.startBit = 80;
    row.bitLength = 8;
    CHECK(!computeExtraction(row, SectionAlignment::Normal, 8, &f, &reason));

    // Negative start bit rejected
    row.startBit = -1;
    row.bitLength = 8;
    CHECK(!computeExtraction(row, SectionAlignment::WordSwap, 8, &f, &reason));
}

static void testMapper()
{
    Configuration config;
    config.bus[0].enabled = true; // buses default Off; messages on an Off bus
                                  // upload deactivated
    CommsSection section;
    section.name = QStringLiteral("Test RX");
    section.device = SectionDevice::ReceiveMessage;
    section.alignment = SectionAlignment::WordSwap;
    section.baseAddress = 0x640;
    section.messageLengthBytes = 8;
    CommsChannelRow row;
    row.channelName = QStringLiteral("Engine RPM");
    row.startBit = 0;
    row.bitLength = 16;
    row.dbcType = int(DbcType::Unsigned);
    row.dbcFactor = 1.0;
    section.rows.append(row);
    config.bus[0].sections.append(section);

    MathRow math;
    math.op = MATH_OP_MUL;
    math.aIsChannel = true;
    math.aChannel = QStringLiteral("Engine RPM");
    math.bIsChannel = false;
    math.bConst = 2.0;
    math.destChannel = QStringLiteral("GP Raw 1");
    config.mathRows.append(math);

    // Forward reference: row 0 may read the destination of row 1.
    MathRow forward;
    forward.op = MATH_OP_ADD;
    forward.aIsChannel = true;
    forward.aChannel = QStringLiteral("GP Raw 2");
    forward.bIsChannel = false;
    forward.bConst = 1.0;
    forward.destChannel = QStringLiteral("GP Raw 3");
    config.mathRows.prepend(forward);
    MathRow producer;
    producer.op = MATH_OP_ADD;
    producer.aIsChannel = true;
    producer.aChannel = QStringLiteral("Engine RPM");
    producer.bIsChannel = false;
    producer.bConst = 0.0;
    producer.destChannel = QStringLiteral("GP Raw 2");
    config.mathRows.append(producer);

    const MappingResult mapped = mapToDevice(config);
    CHECK(mapped.ok());
    CHECK(mapped.tables.messages.size() == 1);
    if (!mapped.tables.messages.isEmpty()) {
        CHECK(mapped.tables.messages[0].can_id == 0x640);
        CHECK(mapped.tables.messages[0].src_bus == 1);
        CHECK(mapped.tables.messages[0].flags & MSGFLAG_ACTIVE);
    }
    // RPM + three virtual math destinations (GP Raw 1/2/3), and then the device
    // channels, which every Send carries whether or not the document reads one.
    // They are allocated LAST, so the document's own indices checked below do
    // not move — which is the property that makes the change invisible here
    // beyond this count. This is a CAN Triple configuration, so the device
    // channels are the CAN Triple's: every id before the supply block.
    const int kDocSignals = 4;
    CHECK(mapped.tables.signalConfigs.size() == kDocSignals + DEVCH_SUPPLY);
    if (mapped.tables.signalConfigs.size() >= kDocSignals) {
        const CanSignalConfig &sig = mapped.tables.signalConfigs[0];
        CHECK(sigMsgIdx(sig) == 0);
        CHECK(sigBitLength(sig) == 16);
        CHECK(std::strcmp(sig.label, "Engine RPM") == 0);
        CHECK(sigMsgIdx(mapped.tables.signalConfigs[1]) == SIG_MSG_NONE);
    }
    CHECK(mapped.tables.math.size() == 3);
    if (mapped.tables.math.size() == 3) {
        // Row 0 forward-references row 2's destination — must resolve.
        CHECK(mapped.tables.math[0].input_a_type == 1);
        CHECK(mapped.tables.math[0].input_a_idx
              == mapped.tables.math[2].dest_signal_idx);
    }

    // Validation runs clean on this config (info entries only)
    const auto issues = validateConfiguration(config);
    for (const auto &issue : issues)
        CHECK(issue.severity != ValidationIssue::Error);

    // Reverse mapping produces a section with one row again
    Configuration roundTrip;
    mapFromDevice(mapped.tables, roundTrip, nullptr);
    CHECK(roundTrip.bus[0].sections.size() == 1);
    if (!roundTrip.bus[0].sections.isEmpty())
        CHECK(roundTrip.bus[0].sections[0].rows.size() == 1);
}

// Advanced Math: the C operand across every representation it crosses — the
// document (.ct3 JSON), the 24-byte wire record (where C rides in four raw
// bytes) and back through Get. Both C modes (constant and channel) must
// survive each hop byte-for-byte, legacy pad bytes must normalise instead of
// decoding as garbage, and a schema <= 9 row (no c* keys) must default.
static void testAdvancedMath()
{
    Configuration config;
    config.bus[0].enabled = true;

    CommsSection section;
    section.name = QStringLiteral("Adv RX");
    section.device = SectionDevice::ReceiveMessage;
    section.alignment = SectionAlignment::WordSwap;
    section.baseAddress = 0x300;
    section.messageLengthBytes = 8;
    CommsChannelRow row;
    row.channelName = QStringLiteral("Heading Raw");
    row.startBit = 0;
    row.bitLength = 16;
    row.dbcType = int(DbcType::Unsigned);
    row.dbcFactor = 1.0;
    section.rows.append(row);
    CommsChannelRow trim = row;
    trim.channelName = QStringLiteral("Trim");
    trim.startBit = 16;
    section.rows.append(trim);
    config.bus[0].sections.append(section);

    // C as a CONSTANT: wrap a running heading into [0, 360).
    MathRow wrap;
    wrap.op = MATH_OP_WRAP;
    wrap.aIsChannel = true;
    wrap.aChannel = QStringLiteral("Heading Raw");
    wrap.bIsChannel = false;
    wrap.bConst = 0.0;
    wrap.cIsChannel = false;
    wrap.cConst = 360.0;
    wrap.destChannel = QStringLiteral("Heading");
    config.mathRows.append(wrap);

    // C as a CHANNEL: the offset rides in a live channel.
    MathRow muladd;
    muladd.op = MATH_OP_MULADD;
    muladd.aIsChannel = true;
    muladd.aChannel = QStringLiteral("Heading Raw");
    muladd.bIsChannel = false;
    muladd.bConst = 0.1;
    muladd.cIsChannel = true;
    muladd.cChannel = QStringLiteral("Trim");
    muladd.destChannel = QStringLiteral("Corrected");
    config.mathRows.append(muladd);

    // A binary op rides along to prove arity-2 rows never carry C.
    MathRow plain;
    plain.op = MATH_OP_ADD;
    plain.aIsChannel = true;
    plain.aChannel = QStringLiteral("Heading Raw");
    plain.bIsChannel = false;
    plain.bConst = 1.0;
    plain.destChannel = QStringLiteral("Plus One");
    config.mathRows.append(plain);

    const MappingResult mapped = mapToDevice(config);
    CHECK(mapped.ok());
    CHECK(mapped.tables.math.size() == 3);
    if (mapped.tables.math.size() == 3) {
        const MathConfig &w = mapped.tables.math[0];
        CHECK(w.op == MATH_OP_WRAP);
        CHECK(w.input_c_type == 0);
        CHECK(mathInputCConst(w) == 360.0f);
        CHECK(w.reserved0 == 0);

        const MathConfig &ma = mapped.tables.math[1];
        CHECK(ma.op == MATH_OP_MULADD);
        CHECK(ma.input_c_type == 1);
        CHECK(int(mathInputCIdx(ma))
              == mapped.channelToSignal.value(QStringLiteral("trim"), -1));
        CHECK(ma.input_c_val[2] == 0 && ma.input_c_val[3] == 0);

        // Arity 2: C stays at the wire defaults, all zero.
        const MathConfig &pl = mapped.tables.math[2];
        CHECK(pl.op == MATH_OP_ADD);
        CHECK(pl.input_c_type == 0);
        CHECK(pl.input_c_val[0] == 0 && pl.input_c_val[1] == 0 && pl.input_c_val[2] == 0
              && pl.input_c_val[3] == 0);
        CHECK(pl.reserved0 == 0);
    }

    // Get: the rows come back with both C modes intact...
    Configuration back;
    mapFromDevice(mapped.tables, back, nullptr);
    CHECK(back.mathRows.size() == 3);
    if (back.mathRows.size() == 3) {
        CHECK(back.mathRows[0].op == MATH_OP_WRAP);
        CHECK(!back.mathRows[0].cIsChannel);
        CHECK(back.mathRows[0].cConst == 360.0);
        CHECK(back.mathRows[1].cIsChannel);
        CHECK(back.mathRows[1].cChannel == QStringLiteral("Trim"));
        CHECK(!back.mathRows[2].cIsChannel);
        CHECK(back.mathRows[2].cConst == 0.0);
        CHECK(back.mathRows[2].cChannel.isEmpty());
    }

    // ...and re-mapping the round-tripped document reproduces the SAME wire
    // records byte-for-byte — map/unmap is lossless where the device looks.
    const MappingResult again = mapToDevice(back);
    CHECK(again.ok());
    CHECK(again.tables.math.size() == mapped.tables.math.size());
    for (int i = 0; i < qMin(again.tables.math.size(), mapped.tables.math.size()); ++i)
        CHECK(std::memcmp(&again.tables.math[i], &mapped.tables.math[i], sizeof(MathConfig))
              == 0);

    // Legacy pad: a slot written before the 24-byte format leaves 0xFF where
    // C now lives. On an arity-2 op a Get must normalise that to "unused
    // const 0" — never decode it (0xFFFF is not a channel, and four 0xFF
    // bytes are a NaN, not a constant the user wrote).
    {
        DeviceTables padded = mapped.tables;
        MathConfig &pl = padded.math[2];
        pl.input_c_type = 0xFF;
        pl.input_c_val[0] = pl.input_c_val[1] = 0xFF;
        pl.input_c_val[2] = pl.input_c_val[3] = 0xFF;
        pl.reserved0 = 0xFF;
        Configuration fromPad;
        mapFromDevice(padded, fromPad, nullptr);
        CHECK(fromPad.mathRows.size() == 3);
        if (fromPad.mathRows.size() == 3) {
            CHECK(!fromPad.mathRows[2].cIsChannel);
            CHECK(fromPad.mathRows[2].cConst == 0.0);
            CHECK(fromPad.mathRows[2].cChannel.isEmpty());
        }
    }

    // .ct3 save/load: both C modes survive the JSON round-trip, and the
    // reloaded document still maps to the original wire bytes.
    {
        QTemporaryFile file;
        CHECK(file.open());
        const QString path = file.fileName();
        file.close();
        QString error;
        CHECK(config.saveToFile(path, &error));
        Configuration loaded;
        CHECK(loaded.loadFromFile(path, &error));
        CHECK(loaded.mathRows.size() == 3);
        if (loaded.mathRows.size() == 3) {
            CHECK(!loaded.mathRows[0].cIsChannel);
            CHECK(loaded.mathRows[0].cConst == 360.0);
            CHECK(loaded.mathRows[1].cIsChannel);
            CHECK(loaded.mathRows[1].cChannel == QStringLiteral("Trim"));
        }
        const MappingResult remapped = mapToDevice(loaded);
        CHECK(remapped.ok());
        CHECK(remapped.tables.math.size() == mapped.tables.math.size());
        for (int i = 0; i < qMin(remapped.tables.math.size(), mapped.tables.math.size()); ++i)
            CHECK(std::memcmp(&remapped.tables.math[i], &mapped.tables.math[i],
                              sizeof(MathConfig))
                  == 0);
    }

    // A schema <= 9 row carries no c* keys at all: they must default to an
    // unused const-0 operand (this is what "older files keep loading" means).
    {
        QJsonObject legacy;
        legacy["op"] = int(MATH_OP_ADD);
        legacy["aIsChannel"] = true;
        legacy["aChannel"] = QStringLiteral("Heading Raw");
        legacy["bIsChannel"] = false;
        legacy["bConst"] = 3.0;
        legacy["dest"] = QStringLiteral("Plus Three");
        legacy["active"] = true;
        const MathRow lr = MathRow::fromJson(legacy);
        CHECK(!lr.cIsChannel);
        CHECK(lr.cChannel.isEmpty());
        CHECK(lr.cConst == 0.0);
    }
}

// The per-file device lock was REMOVED, and this pins the removal.
//
// It was the only guard against sending a configuration to the wrong unit, and
// it failed at that in the cases that mattered: absent from both dealer-facing
// send paths, and discarded entirely by File > New before a Get \u2014 because the
// lock never travelled to the device, so it could never be recovered from one.
// The replacement is an upload policy keyed on the OTP hardware serial, which is
// per-chip and cannot be discarded by opening a new document.
//
// WHAT THIS CAN AND CANNOT CHECK. buildBody()/loadBody() are private and a .ct3
// is a sealed container, so a test cannot reach the JSON to inject a stale
// "deviceLock" object and watch it be ignored. What it can check is that the
// public path still works end to end on a configuration that would once have
// carried one \u2014 and the removal of the accessors is itself pinned by the
// compiler, since anything still calling them would not build.
static void testDeviceLockRemoved()
{
    Configuration config;
    config.clear();
    config.setConfigTitle(QStringLiteral("Was Locked"));

    QTemporaryFile file;
    file.setFileTemplate(QDir::tempPath() + QStringLiteral("/ct_oldlock_XXXXXX.ct3"));
    CHECK(file.open());
    const QString path = file.fileName();
    file.close();

    QString error;
    CHECK(config.saveToFile(path, &error));

    Configuration reloaded;
    CHECK(reloaded.loadFromFile(path, &error));
    CHECK(reloaded.configTitle() == QStringLiteral("Was Locked"));
    // A freshly loaded document is not dirty. Worth pinning here because the
    // lock's loader used to run through setDeviceLock(), which called setDirty()
    // \u2014 so every locked file opened already modified. Removing the field
    // removed that too, and nothing should put it back.
    CHECK(!reloaded.isDirty());
}

static void testConfigJson()
{
    Configuration config;
    CommsSection section;
    section.name = QStringLiteral("Json RX");
    section.baseAddress = 0x7DF;
    section.compound = true;
    CompoundIdentifier ident;
    ident.byteOffset = 1;
    ident.id = 0x41;
    CommsChannelRow row;
    row.channelName = QStringLiteral("Engine RPM");
    ident.rows.append(row);
    section.identifiers.append(ident);
    config.bus[1].sections.append(section);

    // Per-bus settings incl. the v9 termination flag round-trip through JSON.
    config.bus[1].enabled = true;
    config.bus[1].rateKbps = 500;
    config.bus[1].dataRateKbps = 2000;
    config.bus[1].termination = true;
    config.bus[0].termination = false;

    Channel user;
    user.name = QStringLiteral("My Channel");
    user.baseResolution = 0.25;
    config.catalog().addOrUpdateUserChannel(user);

    config.setConfigTitle(QStringLiteral("Race Setup 3"));

    QTemporaryFile file;
    CHECK(file.open());
    const QString path = file.fileName();
    file.close();
    QString error;
    CHECK(config.saveToFile(path, &error));

    Configuration loaded;
    CHECK(loaded.loadFromFile(path, &error));
    CHECK(loaded.bus[1].sections.size() == 1);
    if (!loaded.bus[1].sections.isEmpty()) {
        const CommsSection &s = loaded.bus[1].sections[0];
        CHECK(s.compound);
        CHECK(s.identifiers.size() == 1);
        CHECK(s.baseAddress == 0x7DF);
        if (!s.identifiers.isEmpty())
            CHECK(s.identifiers[0].rows.size() == 1);
    }
    CHECK(loaded.catalog().findByName(QStringLiteral("My Channel")).baseResolution == 0.25);
    CHECK(loaded.configTitle() == QStringLiteral("Race Setup 3"));

    // ---- v13 file compatibility: a pre-v13 document stores its 1-axis tables
    // under "tables2x8" with at most 8 sites. It must still load (into the wider
    // row), and re-saving must emit only the new "tables2x16" key. ----
    {
        QTemporaryFile legacyFile;
        CHECK(legacyFile.open());
        const QString legacyPath = legacyFile.fileName();
        legacyFile.close();

        QJsonObject legacyTable;
        legacyTable["output"] = QStringLiteral("LegacyOut");
        legacyTable["dataType"] = QStringLiteral("u8");
        legacyTable["decimals"] = 0;
        legacyTable["xChannel"] = QStringLiteral("LegacyAxis");
        legacyTable["xInterp"] = true;
        QJsonArray lSites, lOuts;
        for (int k = 0; k < 8; ++k) { // the old maximum width
            lSites.append(k * 10);
            lOuts.append(k * 5);
        }
        legacyTable["xSites"] = lSites;
        legacyTable["outputs"] = lOuts;
        legacyTable["active"] = true;
        QJsonObject legacyRoot;
        legacyRoot["fileType"] = QStringLiteral("CANTripleConfig");
        legacyRoot["fileVersion"] = 2;
        legacyRoot["tables2x8"] = QJsonArray{legacyTable};
        QFile lf(legacyPath);
        CHECK(lf.open(QIODevice::WriteOnly));
        lf.write(QJsonDocument(legacyRoot).toJson());
        lf.close();

        Configuration legacy;
        CHECK(legacy.loadFromFile(legacyPath, &error));
        CHECK(legacy.tables.size() == 1);
        if (legacy.tables.size() == 1) {
            const LookupTable &lt = legacy.tables[0];
            CHECK(lt.axes == 1);
            CHECK(lt.outputChannel == QStringLiteral("LegacyOut"));
            CHECK(lt.x.sites.size() == 8); // 8 sites, not padded to 16
            CHECK(lt.values.size() == 8);
            CHECK(qFuzzyCompare(lt.x.sites.last(), 70.0));
            // Its channel is not in the document: the axis stays the float it
            // came in as, shown at the decimals its sites need.
            CHECK(!lt.x.channelType && lt.x.dataType == QStringLiteral("float")
                  && lt.x.decimalPlaces == 0);
        }

        // Re-save (schema 26): the one key carries the data, and neither older
        // key is written again.
        QTemporaryFile resavedFile;
        CHECK(resavedFile.open());
        const QString resavedPath = resavedFile.fileName();
        resavedFile.close();
        CHECK(legacy.saveToFile(resavedPath, &error));
        const QJsonObject resaved = configBodyOf(resavedPath);
        CHECK(resaved.contains(QStringLiteral("tables")));
        CHECK(!resaved.contains(QStringLiteral("tables2x8")));
        CHECK(!resaved.contains(QStringLiteral("tables2x16")));
        CHECK(resaved["tables"].toArray().size() == 1);

        // An intentionally EMPTY new-format array must not fall back to a
        // legacy key that happens to still be present.
        QJsonObject bothRoot = legacyRoot;
        bothRoot["tables2x16"] = QJsonArray{};
        QTemporaryFile bothFile;
        CHECK(bothFile.open());
        const QString bothPath = bothFile.fileName();
        bothFile.close();
        QFile bf(bothPath);
        CHECK(bf.open(QIODevice::WriteOnly));
        bf.write(QJsonDocument(bothRoot).toJson());
        bf.close();
        Configuration both;
        CHECK(both.loadFromFile(bothPath, &error));
        CHECK(both.tables.isEmpty());
    }

    // ---- schema 12: the two-axis table is an 8x8, and a schema-11 file's 4x4
    // tables MUST LOAD rather than be refused.
    //
    // This is the migration that decides whether the capacity expansion costs
    // anyone their saved work. The two document forms are field for field
    // identical — a 4x4 row always carried variable-length site lists and an
    // `outputs` grid strided by xSites.size(), never a fixed 4 — so a saved 4x4
    // already IS an 8x8 whose sites stop early. What has to be proved is that
    // the loader believes that: the counts survive, the cells survive in order,
    // and the table lands in the TOP-LEFT of the wider grid rather than being
    // stretched, re-strided or dropped. ----
    {
        QJsonObject legacy4x4;
        legacy4x4["output"] = QStringLiteral("Ignition");
        legacy4x4["dataType"] = QStringLiteral("float");
        legacy4x4["decimals"] = 1;
        legacy4x4["xChannel"] = QStringLiteral("LoadAxis");
        legacy4x4["yChannel"] = QStringLiteral("RpmAxis");
        legacy4x4["xInterp"] = true;
        legacy4x4["yInterp"] = false;
        // A PARTIAL 4x4 — 4 X sites by 3 Y sites — because a full one cannot
        // tell a correct migration from one that assumed a 4-wide stride.
        legacy4x4["xSites"] = QJsonArray{10, 20, 30, 40};
        legacy4x4["ySites"] = QJsonArray{1000, 2000, 3000};
        // Row-major over the X width of 4: cell(x, y) = outputs[y*4 + x].
        QJsonArray legacyOuts;
        for (int y = 0; y < 3; ++y)
            for (int x = 0; x < 4; ++x)
                legacyOuts.append(x + 10 * y);
        legacy4x4["outputs"] = legacyOuts;
        legacy4x4["active"] = true;

        QJsonObject root11;
        root11["fileType"] = QStringLiteral("CANTripleConfig");
        root11["fileVersion"] = 11; // the last schema that spoke 4x4
        root11["tables4x4"] = QJsonArray{legacy4x4};

        QTemporaryFile f11;
        CHECK(f11.open());
        const QString p11 = f11.fileName();
        f11.close();
        QFile w11(p11);
        CHECK(w11.open(QIODevice::WriteOnly));
        w11.write(QJsonDocument(root11).toJson());
        w11.close();

        Configuration migrated;
        CHECK(migrated.loadFromFile(p11, &error));
        CHECK(migrated.tables.size() == 1);
        if (migrated.tables.size() == 1) {
            const LookupTable &t = migrated.tables[0];
            CHECK(t.axes == 2);
            CHECK(t.outputChannel == QStringLiteral("Ignition"));
            CHECK(t.x.channel == QStringLiteral("LoadAxis"));
            CHECK(t.y.channel == QStringLiteral("RpmAxis"));
            CHECK(t.x.interp && !t.y.interp);
            CHECK(t.decimalPlaces == 1);
            // Counts preserved: 4 and 3, NOT widened to 8 and not clipped.
            CHECK(t.x.sites.size() == 4);
            CHECK(t.y.sites.size() == 3);
            CHECK(t.values.size() == 12);
            CHECK(qFuzzyCompare(t.x.sites.value(3), 40.0));
            CHECK(qFuzzyCompare(t.y.sites.value(2), 3000.0));
            // Cells in order, still strided by the row's own X width.
            CHECK(t.values.value(0) == 0.0);                       // cell(0,0)
            CHECK(qFuzzyCompare(t.values.value(2 * 4 + 3), 23.0)); // cell(3,2)
        }

        // ...and it lands in the TOP-LEFT of the wire's fixed 8-wide grid: the
        // 4x3 corner holds the cells, the counts say 4 and 3, and everything
        // outside is zero. This is where the two strides actually differ — the
        // document packs at 4, the device reads at 8 — so a straight copy of
        // the outputs array would shear the grid diagonally.
        {
            ConstantRow lx, ly;
            lx.name = QStringLiteral("LoadAxis");
            lx.dataType = QStringLiteral("u16");
            ly.name = QStringLiteral("RpmAxis");
            ly.dataType = QStringLiteral("u16");
            migrated.constantRows.append(lx);
            migrated.constantRows.append(ly);
            const MappingResult mmr = mapToDevice(migrated);
            CHECK(mmr.ok());
            CHECK(mmr.tables.tables8x8Def.size() == 1);
            CHECK(mmr.tables.tables8x8Row.size() == TABLE_8X8_SITES);
            if (mmr.tables.tables8x8Def.size() == 1
                && mmr.tables.tables8x8Row.size() == TABLE_8X8_SITES) {
                CHECK(mmr.tables.tables8x8Def[0].x_count == 4);
                CHECK(mmr.tables.tables8x8Def[0].y_count == 3);
                CHECK(mmr.tables.tables8x8Def[0].flags & TABLEFLAG_X_INTERP);
                CHECK(!(mmr.tables.tables8x8Def[0].flags & TABLEFLAG_Y_INTERP));
                CHECK(qFuzzyCompare(mmr.tables.tables8x8Def[0].x_sites[3], 40.0f));
                CHECK(mmr.tables.tables8x8Def[0].x_sites[4] == 0.0f); // unused
                CHECK(mmr.tables.tables8x8Row[0].v[0] == 0.0f);       // cell(0,0)
                CHECK(qFuzzyCompare(mmr.tables.tables8x8Row[2].v[3], 23.0f)); // cell(3,2)
                CHECK(mmr.tables.tables8x8Row[0].v[4] == 0.0f); // past the used width
                CHECK(mmr.tables.tables8x8Row[3].v[0] == 0.0f); // past the used height
            }
        }

        // Re-saving writes the CURRENT schema under the new key, and the old key
        // is gone — a file cannot carry both, so nothing downstream has to
        // decide which one wins. The version itself is not the subject here, so
        // it is compared against the constant rather than a literal; typing the
        // number in was what turned the 13 -> 14 bump into a test failure in a
        // function about lookup tables.
        QTemporaryFile f12;
        CHECK(f12.open());
        const QString p12 = f12.fileName();
        f12.close();
        CHECK(migrated.saveToFile(p12, &error));
        const QJsonObject saved = configBodyOf(p12);
        CHECK(saved["fileVersion"].toInt() == kCurrentSchemaVersion);
        CHECK(saved.contains(QStringLiteral("tables")));
        CHECK(!saved.contains(QStringLiteral("tables8x8")));
        CHECK(!saved.contains(QStringLiteral("tables4x4")));
        CHECK(saved["tables"].toArray().size() == 1);

        // Full round trip: everything above survives save and reload,
        // including the widths only an 8x8 could hold.
        Configuration wide;
        LookupTable full;
        full.axes = 2;
        full.outputChannel = QStringLiteral("Wide");
        full.x.channel = QStringLiteral("LoadAxis");
        full.y.channel = QStringLiteral("RpmAxis");
        for (int k = 0; k < TABLE_8X8_SITES; ++k) {
            full.x.sites.append(k * 10);
            full.y.sites.append(k * 100);
        }
        for (int y = 0; y < TABLE_8X8_SITES; ++y)
            for (int x = 0; x < TABLE_8X8_SITES; ++x)
                full.values.append(x + 10 * y);
        wide.tables.append(full);

        QTemporaryFile fw;
        CHECK(fw.open());
        const QString pw = fw.fileName();
        fw.close();
        CHECK(wide.saveToFile(pw, &error));
        Configuration wideBack;
        CHECK(wideBack.loadFromFile(pw, &error));
        CHECK(wideBack.tables.size() == 1);
        if (wideBack.tables.size() == 1) {
            const LookupTable &t = wideBack.tables[0];
            CHECK(t.axes == 2);
            CHECK(t.x.sites.size() == TABLE_8X8_SITES);
            CHECK(t.y.sites.size() == TABLE_8X8_SITES);
            CHECK(t.values.size() == 64);
            CHECK(qFuzzyCompare(t.x.sites.value(7), 70.0));
            CHECK(qFuzzyCompare(t.y.sites.value(7), 700.0));
            CHECK(qFuzzyCompare(t.values.value(63), 77.0)); // cell(7,7)
            // Saved on Default, its axes come back on Default.
            CHECK(t.x.channelType && t.y.channelType);
        }

        // A file from a build that does not exist yet is still refused — the
        // schema bump has to keep meaning something.
        QJsonObject future = root11;
        // One past the current schema, so this keeps testing the guard rather
        // than a version that has since become real.
        future["fileVersion"] = kFutureSchemaProbe;
        QTemporaryFile ff;
        CHECK(ff.open());
        const QString pf = ff.fileName();
        ff.close();
        QFile wf(pf);
        CHECK(wf.open(QIODevice::WriteOnly));
        wf.write(QJsonDocument(future).toJson());
        wf.close();
        Configuration refused;
        CHECK(!refused.loadFromFile(pf, &error));
    }
    CHECK(loaded.effectiveTitle() == QStringLiteral("Race Setup 3"));
    CHECK(loaded.bus[1].termination == true);
    CHECK(loaded.bus[1].rateKbps == 500 && loaded.bus[1].dataRateKbps == 2000);
    CHECK(loaded.bus[0].termination == false);

    // Unit taxonomy: defaults (which often differ from the first listed unit)
    // and a couple of unit lists match the spec.
    CHECK(ChannelCatalog::defaultUnitForQuantity(QStringLiteral("Pressure and Stress"))
          == QStringLiteral("kPa"));
    CHECK(ChannelCatalog::defaultUnitForQuantity(QStringLiteral("Speed")) == QStringLiteral("km/h"));
    CHECK(ChannelCatalog::defaultUnitForQuantity(QStringLiteral("Weight & Force"))
          == QStringLiteral("kg"));
    CHECK(ChannelCatalog::defaultUnitForQuantity(QStringLiteral("Fuel Economy"))
          == QStringLiteral("l/mi")); // no explicit default -> first listed
    CHECK(ChannelCatalog::unitsForQuantity(QStringLiteral("Temperature"))
          == (QStringList{"C", "F", "K"}));
    CHECK(ChannelCatalog::quantities().contains(QStringLiteral("Rotational Acceleration")));

    // Any-order search. Existing word-prefix habits keep working (a term that
    // prefixes a word is also a substring of the name)...
    CHECK(ChannelCatalog::matchesSearch(QStringLiteral("Engine Oil Temp"), QStringLiteral("temp eng oil")));
    CHECK(ChannelCatalog::matchesSearch(QStringLiteral("Engine Oil Temp"), QStringLiteral("e o t")));
    CHECK(!ChannelCatalog::matchesSearch(QStringLiteral("Engine Oil Temp"), QStringLiteral("water")));
    // ...and a term may now match mid-word, which is the only way to find a
    // run-together name like CruiseSetSpeed by one of its inner words.
    CHECK(ChannelCatalog::matchesSearch(QStringLiteral("CruiseSetSpeed"), QStringLiteral("set")));
    CHECK(ChannelCatalog::matchesSearch(QStringLiteral("CruiseSetSpeed"), QStringLiteral("SET")));
    CHECK(ChannelCatalog::matchesSearch(QStringLiteral("CruiseSetSpeed"), QStringLiteral("speed")));
    CHECK(ChannelCatalog::matchesSearch(QStringLiteral("CruiseSetSpeed"), QStringLiteral("cruise speed")));
    CHECK(!ChannelCatalog::matchesSearch(QStringLiteral("CruiseSetSpeed"), QStringLiteral("brake")));
    // Every term still has to appear — the terms are ANDed, not ORed.
    CHECK(!ChannelCatalog::matchesSearch(QStringLiteral("CruiseSetSpeed"), QStringLiteral("set brake")));
    // Regex when the text carries metacharacters.
    CHECK(ChannelCatalog::matchesSearch(QStringLiteral("CruiseSetSpeed"), QStringLiteral("^Cruise")));
    CHECK(ChannelCatalog::matchesSearch(QStringLiteral("CruiseSetSpeed"), QStringLiteral("Speed$")));
    CHECK(ChannelCatalog::matchesSearch(QStringLiteral("CruiseSetSpeed"), QStringLiteral("set|limit")));
    CHECK(ChannelCatalog::matchesSearch(QStringLiteral("Wheel Speed FL"), QStringLiteral("F[LR]$")));
    CHECK(!ChannelCatalog::matchesSearch(QStringLiteral("CruiseSetSpeed"), QStringLiteral("^Speed")));
    // A half-typed pattern must not throw away the list: an invalid regex falls
    // back to plain substring matching so the box stays usable while typing.
    CHECK(ChannelCatalog::matchesSearch(QStringLiteral("Brake(Front)"), QStringLiteral("Brake(")));
    // Empty / whitespace-only search matches everything.
    CHECK(ChannelCatalog::matchesSearch(QStringLiteral("Anything"), QString()));
    CHECK(ChannelCatalog::matchesSearch(QStringLiteral("Anything"), QStringLiteral("   ")));

    // v10 compound transmit: the cadence mode round-trips through JSON and maps
    // to the MSGFLAG_TX_SEQUENTIAL wire flag + a gated transmit signal.
    {
        Configuration txCfg;
        txCfg.bus[0].enabled = true;
        Channel gen;
        gen.name = QStringLiteral("Src");
        gen.userDefined = true;
        txCfg.catalog().addOrUpdateUserChannel(gen);
        MathRow m; // generates Src so the transmit source exists
        m.op = MATH_OP_ADD;
        m.aIsChannel = false;
        m.aConst = 3;
        m.bIsChannel = false;
        m.bConst = 0;
        m.destChannel = QStringLiteral("Src");
        txCfg.mathRows.append(m);
        CommsSection tx;
        tx.name = QStringLiteral("Compound Tx");
        tx.device = SectionDevice::TransmitMessage;
        tx.alignment = SectionAlignment::WordSwap;
        tx.baseAddress = 0x321;
        tx.messageLengthBytes = 8;
        tx.transmitRateHz = 50;
        tx.compound = true;
        tx.compoundTxMode = CompoundTxMode::Sequential;
        CompoundIdentifier ci;
        ci.byteOffset = 0;
        ci.id = 3;
        ci.idMask = 0xFF;
        ci.configured = true;
        CommsChannelRow cr;
        cr.channelName = QStringLiteral("Src");
        cr.startBit = 8;
        cr.bitLength = 8;
        cr.defaultValue = 5.0; // must survive Send→Get too
        ci.rows.append(cr);
        tx.identifiers.append(ci);
        txCfg.bus[0].sections.append(tx);

        QTemporaryFile f2;
        CHECK(f2.open());
        const QString p2 = f2.fileName();
        f2.close();
        CHECK(txCfg.saveToFile(p2, &error));
        Configuration l2;
        CHECK(l2.loadFromFile(p2, &error));
        CHECK(l2.bus[0].sections.size() == 1);
        if (!l2.bus[0].sections.isEmpty()) {
            CHECK(l2.bus[0].sections[0].compound);
            CHECK(l2.bus[0].sections[0].compoundTxMode == CompoundTxMode::Sequential);
        }

        const MappingResult tmr = mapToDevice(txCfg);
        CHECK(tmr.ok());
        CHECK(tmr.tables.messages.size() == 1);
        if (!tmr.tables.messages.isEmpty())
            CHECK(tmr.tables.messages[0].flags & MSGFLAG_TX_SEQUENTIAL);
        bool sawGatedTx = false;
        for (const CanSignalConfig &s : tmr.tables.signalConfigs)
            if (sigMsgIdx(s) == 0 && s.mux_mask == 0xFFu && s.mux_id == 3u)
                sawGatedTx = true;
        CHECK(sawGatedTx);

        // Send→Get fidelity: a transmit row's defaultValue survives the mapper
        // round-trip (it is emitted onto the wire signal and read back).
        Configuration back;
        mapFromDevice(tmr.tables, back);
        bool sawDefault = false;
        for (int bi = 0; bi < 3; ++bi)
            for (const CommsSection &sec : back.bus[bi].sections)
                if (sec.baseAddress == 0x321)
                    for (const CompoundIdentifier &ident : sec.identifiers)
                        for (const CommsChannelRow &row : ident.rows)
                            if (qAbs(row.defaultValue - 5.0) < 1e-6)
                                sawDefault = true;
        CHECK(sawDefault);

        // A compound transmit with always-present rows but no populated
        // identifiers warns (the pre-created empty identifier slots don't count).
        Configuration warnCfg;
        warnCfg.bus[0].enabled = true;
        Channel g2;
        g2.name = QStringLiteral("Always Src");
        g2.userDefined = true;
        warnCfg.catalog().addOrUpdateUserChannel(g2);
        MathRow m2;
        m2.op = MATH_OP_ADD;
        m2.destChannel = QStringLiteral("Always Src");
        warnCfg.mathRows.append(m2);
        CommsSection tx2;
        tx2.name = QStringLiteral("Empty Compound Tx");
        tx2.device = SectionDevice::TransmitMessage;
        tx2.baseAddress = 0x322;
        tx2.messageLengthBytes = 8;
        tx2.transmitRateHz = 50;
        tx2.compound = true;
        CommsChannelRow always;
        always.channelName = QStringLiteral("Always Src");
        always.startBit = 0;
        always.bitLength = 8;
        tx2.rows.append(always);
        for (int i = 0; i < 16; ++i)
            tx2.identifiers.append(CompoundIdentifier{}); // pre-created empty slots
        warnCfg.bus[0].sections.append(tx2);
        bool warned = false;
        for (const ValidationIssue &issue : validateConfiguration(warnCfg))
            if (issue.severity == ValidationIssue::Warning
                && issue.message.contains(QStringLiteral("no identifier channels")))
                warned = true;
        CHECK(warned);
    }
}

static MonitorStreamPayload makeFrame(quint32 ms, quint8 bus, quint8 dir, quint32 id,
                                      quint8 flags, std::initializer_list<uint8_t> data)
{
    MonitorStreamPayload f{};
    f.timestamp_ms = ms;
    f.bus_idx = bus;
    f.direction = dir;
    f.can_id = id;
    f.flags = flags;
    f.data_len = quint8(data.size());
    int i = 0;
    for (uint8_t b : data)
        f.data[i++] = b;
    return f;
}

// The CAN Viewer's two newer export formats, beside the .asc one below, and
// the format choice the save dialog makes.
static void testCanLogExportFormats()
{
    // SocketCAN candump log: "(secs.usecs) canN id#data", seconds padded to
    // ten digits, no separators in the data, the bus as the device numbers it.
    const auto rx = makeFrame(54, 2, 0, 0xF3, 0x00,
                              {0x7E, 0x0D, 0x00, 0x00, 0xF0, 0xC4, 0x00, 0xF0});
    CHECK(socketCanLogLine(rx, 0) == QStringLiteral("(0000000000.054000) can2 0F3#7E0D0000F0C400F0"));
    const auto tx = makeFrame(1500, 3, 1, 0x18DAF110, 0x01, {0x01, 0x02});
    CHECK(socketCanLogLine(tx, 500) == QStringLiteral("(0000000001.000000) can3 18DAF110#0102"));
    // No data: the line ends at the '#', as candump writes it.
    const auto empty = makeFrame(0, 1, 0, 0x100, 0x00, {});
    CHECK(socketCanLogLine(empty, 0) == QStringLiteral("(0000000000.000000) can1 100#"));
    // A timestamp before the first frame (device reboot) clamps to zero.
    CHECK(socketCanLogLine(rx, 1000).startsWith(QStringLiteral("(0000000000.000000)")));
    // CAN FD: "##" then one hex digit of flags (bit 0 BRS, bit 1 ESI).
    ct::MonitorStreamPayload fd{};
    fd.timestamp_ms = 2000;
    fd.bus_idx = 2;
    fd.can_id = 0x1FF;
    fd.data_len = 16;
    for (int i = 0; i < 16; ++i)
        fd.data[i] = quint8(i + 1);
    fd.flags = ct::MONFLAG_FD | ct::MONFLAG_BRS;
    CHECK(socketCanLogLine(fd, 0)
          == QStringLiteral("(0000000002.000000) can2 1FF##1") + QStringLiteral("0102030405060708090A0B0C0D0E0F10"));
    fd.flags = ct::MONFLAG_FD | ct::MONFLAG_ESI;
    CHECK(socketCanLogLine(fd, 0).contains(QStringLiteral("1FF##2")));
    fd.flags = ct::MONFLAG_FD | ct::MONFLAG_BRS | ct::MONFLAG_ESI;
    CHECK(socketCanLogLine(fd, 0).contains(QStringLiteral("1FF##3")));
    fd.flags = ct::MONFLAG_FD;
    CHECK(socketCanLogLine(fd, 0).contains(QStringLiteral("1FF##0")));

    // PEAK TRC 3.0 header: the version, the Delphi serial start time, the
    // column declaration, and the start time spelled PEAK's way.
    const QDateTime when(QDate(2025, 7, 8), QTime(7, 39, 10, 500));
    const QString header = trcHeader(when);
    CHECK(header.startsWith(QStringLiteral(";$FILEVERSION=3.0\n;$STARTTIME=")));
    const qint64 days = QDate(1899, 12, 30).daysTo(QDate(2025, 7, 8));
    CHECK(days == 45846);
    const double serial = double(days) + ((7 * 3600 + 39 * 60 + 10) * 1000 + 500) / 86400000.0;
    CHECK(header.contains(QStringLiteral(";$STARTTIME=") + QString::number(serial, 'f', 10)
                          + QLatin1Char('\n')));
    CHECK(header.contains(QStringLiteral(";$COLUMNS=N,O,T,B,I,d,R,L,D\n")));
    CHECK(header.contains(QStringLiteral(";   Start time: 08.07.2025 07:39:10.500.000\n")));
    // Every header line is a comment.
    for (const QString &line : header.split(QLatin1Char('\n'), Qt::SkipEmptyParts))
        CHECK(line.startsWith(QLatin1Char(';')));

    // TRC records: index, offset in ms, type, bus, id, direction, '-', DLC, data.
    CHECK(trcFrameLine(rx, 0, 1)
          == QStringLiteral("       1         54.000 DT 2        0F3 Rx - 8    7E 0D 00 00 F0 C4 00 F0"));
    CHECK(trcFrameLine(tx, 500, 2)
          == QStringLiteral("       2       1000.000 DT 3   18DAF110 Tx - 2    01 02"));
    CHECK(trcFrameLine(empty, 0, 3) == QStringLiteral("       3          0.000 DT 1        100 Rx - 0"));
    // CAN FD types by flag, and the DLC code rather than the byte count.
    fd.flags = ct::MONFLAG_FD | ct::MONFLAG_BRS;
    QStringList tok = trcFrameLine(fd, 0, 4).split(QLatin1Char(' '), Qt::SkipEmptyParts);
    CHECK(tok.size() == 8 + 16);
    CHECK(tok[0] == QStringLiteral("4"));
    CHECK(tok[1] == QStringLiteral("2000.000"));
    CHECK(tok[2] == QStringLiteral("FB"));
    CHECK(tok[3] == QStringLiteral("2"));
    CHECK(tok[4] == QStringLiteral("1FF"));
    CHECK(tok[5] == QStringLiteral("Rx"));
    CHECK(tok[6] == QStringLiteral("-"));
    CHECK(tok[7] == QStringLiteral("10")); // 16 bytes -> DLC 10
    CHECK(tok[8] == QStringLiteral("01") && tok[23] == QStringLiteral("10"));
    fd.flags = ct::MONFLAG_FD | ct::MONFLAG_ESI;
    CHECK(trcFrameLine(fd, 0, 5).split(QLatin1Char(' '), Qt::SkipEmptyParts)[2] == QStringLiteral("FE"));
    fd.flags = ct::MONFLAG_FD | ct::MONFLAG_BRS | ct::MONFLAG_ESI;
    CHECK(trcFrameLine(fd, 0, 6).split(QLatin1Char(' '), Qt::SkipEmptyParts)[2] == QStringLiteral("BI"));
    fd.flags = ct::MONFLAG_FD;
    CHECK(trcFrameLine(fd, 0, 7).split(QLatin1Char(' '), Qt::SkipEmptyParts)[2] == QStringLiteral("FD"));

    // The dialog's choice: a typed extension wins, then the selected filter,
    // then Vector ASCII.
    const QString ascFilter = canLogFormatInfo(CanLogFormat::VectorAsc).filter();
    const QString logFilter = canLogFormatInfo(CanLogFormat::SocketCanLog).filter();
    const QString trcFilter = canLogFormatInfo(CanLogFormat::PeakTrc).filter();
    CHECK(ascFilter == QStringLiteral("Vector ASCII log (*.asc)"));
    CHECK(canLogFilterString().split(QStringLiteral(";;")).size() == 3);
    CHECK(canLogFilterString().startsWith(ascFilter)); // Vector ASCII first, as before
    CHECK(canLogFormatFor(QString(), QStringLiteral("x.log")) == CanLogFormat::SocketCanLog);
    CHECK(canLogFormatFor(QString(), QStringLiteral("x.TRC")) == CanLogFormat::PeakTrc);
    CHECK(canLogFormatFor(trcFilter, QStringLiteral("x")) == CanLogFormat::PeakTrc);
    CHECK(canLogFormatFor(logFilter, QStringLiteral("x.asc")) == CanLogFormat::VectorAsc);
    CHECK(canLogFormatFor(QString(), QStringLiteral("x.bin")) == CanLogFormat::VectorAsc);
    CHECK(canLogFormatInfo(CanLogFormat::PeakTrc).suffix == QStringLiteral("trc"));

    // The suggested file name: "Logged Msgs yyMMdd - HHmm" plus the extension
    // of the type on offer.
    const QDateTime named(QDate(2026, 9, 15), QTime(11, 27, 42));
    CHECK(canLogSuggestedName(CanLogFormat::VectorAsc, named)
          == QStringLiteral("Logged Msgs 260915 - 1127.asc"));
    CHECK(canLogSuggestedName(CanLogFormat::SocketCanLog, named)
          == QStringLiteral("Logged Msgs 260915 - 1127.log"));
    CHECK(canLogSuggestedName(CanLogFormat::PeakTrc, named)
          == QStringLiteral("Logged Msgs 260915 - 1127.trc"));
    // Single-digit fields are zero-padded so names sort chronologically.
    CHECK(canLogSuggestedName(CanLogFormat::VectorAsc, QDateTime(QDate(2026, 1, 5), QTime(7, 3)))
          == QStringLiteral("Logged Msgs 260105 - 0703.asc"));

    // Line endings and the dispatchers.
    CHECK(canLogLineEnding(CanLogFormat::SocketCanLog) == QStringLiteral("\n"));
    CHECK(canLogLineEnding(CanLogFormat::VectorAsc) == QStringLiteral("\r\n"));
    CHECK(canLogLineEnding(CanLogFormat::PeakTrc) == QStringLiteral("\r\n"));
    CHECK(canLogHeader(CanLogFormat::SocketCanLog, when).isEmpty());
    CHECK(canLogHeader(CanLogFormat::VectorAsc, when) == ascHeader(when));
    CHECK(canLogHeader(CanLogFormat::PeakTrc, when) == trcHeader(when));
    CHECK(canLogFrameLine(CanLogFormat::VectorAsc, rx, 0, 1) == ascFrameLine(rx, 0));
    CHECK(canLogFrameLine(CanLogFormat::SocketCanLog, rx, 0, 1) == socketCanLogLine(rx, 0));
    CHECK(canLogFrameLine(CanLogFormat::PeakTrc, rx, 0, 1) == trcFrameLine(rx, 0, 1));
}

static void testAscLog()
{
    // Header matches the reference layout, in the C locale.
    const QDateTime when(QDate(2025, 7, 8), QTime(7, 39, 10));
    const QString header = ascHeader(when);
    CHECK(header == QStringLiteral(
        "date 20250708 07:39:10\n"
        "base hex  timestamps absolute\n"
        "Begin Triggerblock Tue Jul 08 07:39:10 AM 2025\n"
        "     0.000000 Start of measurement\n"
        "// Generated by CAN Triple Device Manager\n"
        "// Timestamp  Bus     CANId Rx/Tx d Length Data\n"));

    // Standard 8-byte Rx frame — id zero-padded to %03X ("0F3"), reference
    // column alignment otherwise (with our millisecond timestamp).
    const auto rx = makeFrame(54, 2, 0, 0xF3, 0x00,
                              {0x7E, 0x0D, 0x00, 0x00, 0xF0, 0xC4, 0x00, 0xF0});
    CHECK(ascFrameLine(rx, 0) == QStringLiteral(
        "     0.054000   2       0F3    Rx d      8 7E 0D 00 00 F0 C4 00 F0"));

    // 3-digit id, 5-byte payload — verifies right-justified id/length columns.
    const auto rx3 = makeFrame(58481, 2, 0, 0x1A1, 0x00, {0x14, 0xC4, 0x00, 0x00, 0x8A});
    CHECK(ascFrameLine(rx3, 0) == QStringLiteral(
        "    58.481000   2       1A1    Rx d      5 14 C4 00 00 8A"));

    // Extended id as %08X with an 'x' suffix; Tx direction; relative timestamp.
    const auto tx = makeFrame(1500, 3, 1, 0x18DAF110, 0x01, {0x01, 0x02});
    CHECK(ascFrameLine(tx, 500) == QStringLiteral(
        "     1.000000   3 18DAF110x    Tx d      2 01 02"));

    // Zero-length frame still formats (no data bytes, length 0).
    const auto empty = makeFrame(0, 1, 0, 0x100, 0x00, {});
    CHECK(ascFrameLine(empty, 0) == QStringLiteral(
        "     0.000000   1       100    Rx d      0 "));

    // CAN FD frame -> Vector "CANFD" line. Verify field values by tokenizing
    // (the format has wide padded columns; whitespace split is robust).
    ct::MonitorStreamPayload fd{};
    fd.timestamp_ms = 2000;
    fd.bus_idx = 2;
    fd.direction = 0; // Rx
    fd.can_id = 0x1FF; // standard
    fd.flags = ct::MONFLAG_FD | ct::MONFLAG_BRS; // FD, BRS on, ESI off
    fd.data_len = 16;
    for (int i = 0; i < 16; ++i)
        fd.data[i] = quint8(i + 1);
    const QStringList tokFd = ascFrameLine(fd, 0).split(QLatin1Char(' '), Qt::SkipEmptyParts);
    CHECK(tokFd.size() == 9 + 16 + 8); // header(9) + 16 data + trailer(8) = 33
    if (tokFd.size() == 33) {
        CHECK(tokFd[0] == QStringLiteral("2.000000"));
        CHECK(tokFd[1] == QStringLiteral("CANFD"));
        CHECK(tokFd[2] == QStringLiteral("2"));    // channel
        CHECK(tokFd[3] == QStringLiteral("Rx"));   // direction
        CHECK(tokFd[4] == QStringLiteral("1FF"));  // id (standard, %03X)
        CHECK(tokFd[5] == QStringLiteral("1"));    // BRS
        CHECK(tokFd[6] == QStringLiteral("0"));    // ESI
        CHECK(tokFd[7] == QStringLiteral("a"));    // DLC nibble for 16 bytes (=10)
        CHECK(tokFd[8] == QStringLiteral("16"));   // data length
        CHECK(tokFd[9] == QStringLiteral("01") && tokFd[24] == QStringLiteral("10")); // 1st/last
        CHECK(tokFd[27] == QStringLiteral("3000")); // flags: FD(bit12) | BRS(bit13)
        CHECK(tokFd[32] == QStringLiteral("0"));   // last bit-timing field
    }

    // Extended FD, ESI set, 64 bytes, Tx -> id gets %08X + 'x', DLC 'f', ESI 1.
    ct::MonitorStreamPayload fdx{};
    fdx.timestamp_ms = 3000;
    fdx.bus_idx = 3;
    fdx.direction = 1; // Tx
    fdx.can_id = 0x18DAF110;
    fdx.flags = ct::MONFLAG_FD | ct::MONFLAG_BRS | ct::MONFLAG_ESI | ct::MONFLAG_EXTENDED;
    fdx.data_len = 64;
    for (int i = 0; i < 64; ++i)
        fdx.data[i] = quint8(i);
    const QStringList tokFdx = ascFrameLine(fdx, 0).split(QLatin1Char(' '), Qt::SkipEmptyParts);
    CHECK(tokFdx.size() == 9 + 64 + 8); // = 81
    if (tokFdx.size() == 81) {
        CHECK(tokFdx[3] == QStringLiteral("Tx"));
        CHECK(tokFdx[4] == QStringLiteral("18DAF110x")); // extended %08X + 'x'
        CHECK(tokFdx[5] == QStringLiteral("1"));         // BRS
        CHECK(tokFdx[6] == QStringLiteral("1"));         // ESI
        CHECK(tokFdx[7] == QStringLiteral("f"));         // DLC nibble for 64 bytes (=15)
        CHECK(tokFdx[8] == QStringLiteral("64"));        // data length
        CHECK(tokFdx[9 + 64 + 2] == QStringLiteral("7000")); // flags: FD | BRS | ESI
    }
}

static void testConstants()
{
    Configuration config;
    ConstantRow k;
    k.name = QStringLiteral("Boost Target");
    k.dataType = QStringLiteral("float");
    k.decimalPlaces = 1;
    k.value = 12.5;
    config.constantRows.append(k);

    // Constants are generated channels and drive a dedicated wire table.
    CHECK(config.generatedChannelNames().contains(QStringLiteral("Boost Target")));
    const MappingResult mapped = mapToDevice(config);
    CHECK(mapped.ok());
    CHECK(mapped.tables.constants.size() == 1);
    if (mapped.tables.constants.size() == 1) {
        const ConstantConfig &cc = mapped.tables.constants[0];
        CHECK(cc.is_active == 1);
        CHECK(qAbs(cc.value - 12.5f) < 1e-6f);
        CHECK(cc.dest_signal_idx < mapped.tables.signalConfigs.size());
        // Its value slot describes the data type so Get can reconstruct it.
        const CanSignalConfig &sig = mapped.tables.signalConfigs[cc.dest_signal_idx];
        CHECK(sigValueType(sig) == SIGNAL_TYPE_FLOAT);
        CHECK(std::strcmp(sig.label, "Boost Target") == 0);
    }

    // Get reconstructs the constant row from the tables.
    Configuration roundTrip;
    mapFromDevice(mapped.tables, roundTrip, nullptr);
    CHECK(roundTrip.constantRows.size() == 1);
    if (roundTrip.constantRows.size() == 1) {
        const ConstantRow &r = roundTrip.constantRows[0];
        CHECK(r.name == QStringLiteral("Boost Target"));
        CHECK(r.dataType == QStringLiteral("float"));
        CHECK(qAbs(r.value - 12.5) < 1e-6);
    }

    // JSON persistence round-trip.
    QTemporaryFile file;
    CHECK(file.open());
    const QString path = file.fileName();
    file.close();
    QString error;
    CHECK(config.saveToFile(path, &error));
    Configuration loaded;
    CHECK(loaded.loadFromFile(path, &error));
    CHECK(loaded.constantRows.size() == 1);
    if (loaded.constantRows.size() == 1) {
        CHECK(loaded.constantRows[0].name == QStringLiteral("Boost Target"));
        CHECK(loaded.constantRows[0].decimalPlaces == 1);
        CHECK(qAbs(loaded.constantRows[0].value - 12.5) < 1e-6);
    }

    // A constant whose name collides with a communications signal is a mapping
    // error — it must not silently overwrite that signal's slot/extraction.
    {
        Configuration bad;
        bad.bus[0].enabled = true;
        CommsSection rx;
        rx.device = SectionDevice::ReceiveMessage;
        rx.alignment = SectionAlignment::WordSwap;
        rx.baseAddress = 0x321;
        rx.messageLengthBytes = 8;
        CommsChannelRow row;
        row.channelName = QStringLiteral("Shared");
        row.startBit = 0;
        row.bitLength = 16;
        rx.rows.append(row);
        bad.bus[0].sections.append(rx);
        ConstantRow clash;
        clash.name = QStringLiteral("Shared");
        clash.dataType = QStringLiteral("u16");
        clash.value = 5;
        bad.constantRows.append(clash);
        CHECK(!mapToDevice(bad).ok());
    }
}

// v16 integrators: document -> wire -> document, plus the guard rails that stop
// a row the device could not run from ever being sent.
static void testIntegrators()
{
    Configuration config;
    config.bus[0].enabled = true;

    // A receive row supplies the channel being accumulated and the two boolean
    // triggers — an integrator input must be something the config generates.
    CommsSection rx;
    rx.name = QStringLiteral("Receive 0x400");
    rx.device = SectionDevice::ReceiveMessage;
    rx.alignment = SectionAlignment::WordSwap;
    rx.baseAddress = 0x400;
    rx.messageLengthBytes = 8;
    for (const auto &spec : {std::make_pair(QStringLiteral("Fuel Flow"), 0),
                             std::make_pair(QStringLiteral("Engine Run"), 16),
                             std::make_pair(QStringLiteral("Trip Clear"), 32)}) {
        Channel c;
        c.name = spec.first;
        c.userDefined = true;
        config.catalog().addOrUpdateUserChannel(c);
        CommsChannelRow row;
        row.channelName = spec.first;
        row.startBit = spec.second;
        row.bitLength = 16;
        rx.rows.append(row);
    }
    config.bus[0].sections.append(rx);

    IntegratorRow g;
    g.outputChannel = QStringLiteral("Fuel Used");
    g.inputChannel = QStringLiteral("Fuel Flow");
    g.enableChannel = QStringLiteral("Engine Run");
    g.resetChannel = QStringLiteral("Trip Clear");
    g.rateHz = 20;
    g.resetValue = 0;
    g.minValue = 0;
    g.maxValue = 500;
    config.integratorRows.append(g);

    // A second integrator on a fixed value — a configurable ramp, no channel.
    IntegratorRow ramp;
    ramp.outputChannel = QStringLiteral("Ramp");
    ramp.inputIsChannel = false;
    ramp.inputValue = 0.5;
    ramp.rateHz = 4;
    config.integratorRows.append(ramp);

    // A third as a DECREMENTOR: counts down from a peak and is retained across
    // power cycles. Start and reset are deliberately different numbers so a
    // mapper that conflated the two fields would fail here.
    IntegratorRow dec;
    dec.outputChannel = QStringLiteral("Fuel Left");
    dec.inputChannel = QStringLiteral("Fuel Flow");
    dec.resetChannel = QStringLiteral("Trip Clear");
    dec.countDown = true;
    dec.startValue = 60;
    dec.resetValue = 55;
    dec.minValue = 0;
    dec.maxValue = 60;
    dec.rateHz = 20;
    dec.preserveValue = true;
    dec.rollover = true;
    config.integratorRows.append(dec);

    CHECK(config.generatedChannelNames().contains(QStringLiteral("Fuel Used")));
    const MappingResult mapped = mapToDevice(config);
    CHECK(mapped.ok());
    CHECK(mapped.tables.integrators.size() == 3);
    if (mapped.tables.integrators.size() == 3) {
        const IntegratorConfig &ic = mapped.tables.integrators[0];
        CHECK(ic.flags & INTEGFLAG_ACTIVE);
        CHECK(!(ic.flags & INTEGFLAG_CONST_INPUT));
        CHECK(ic.rate_hz == 20);
        CHECK(qAbs(ic.max_value - 500.0f) < 1e-6f);
        CHECK(ic.input_signal_idx == mapped.channelToSignal.value(QStringLiteral("fuel flow")));
        CHECK(ic.enable_signal_idx == mapped.channelToSignal.value(QStringLiteral("engine run")));
        CHECK(ic.reset_signal_idx == mapped.channelToSignal.value(QStringLiteral("trip clear")));
        CHECK(ic.dest_signal_idx == mapped.channelToSignal.value(QStringLiteral("fuel used")));

        const IntegratorConfig &rc = mapped.tables.integrators[1];
        CHECK(rc.flags & INTEGFLAG_CONST_INPUT);
        CHECK(qAbs(rc.input_const - 0.5f) < 1e-6f);
        CHECK(rc.rate_hz == 4);
        // Unused inputs must be the "none" sentinel, not slot 0 — slot 0 is a
        // real channel, and a stray 0 would gate the integrator on it.
        CHECK(rc.enable_signal_idx == SIG_MSG_NONE);
        CHECK(rc.reset_signal_idx == SIG_MSG_NONE);
        CHECK(!(rc.flags & INTEGFLAG_COUNT_DOWN));
        CHECK(!(rc.flags & INTEGFLAG_PRESERVE));

        // The decrementor: direction, preserve, and two DISTINCT value fields.
        const IntegratorConfig &dc = mapped.tables.integrators[2];
        CHECK(dc.flags & INTEGFLAG_COUNT_DOWN);
        CHECK(dc.flags & INTEGFLAG_PRESERVE);
        CHECK(qAbs(dc.start_value - 60.0f) < 1e-6f);
        CHECK(qAbs(dc.reset_value - 55.0f) < 1e-6f);
    }

    // Get reconstructs every row, including which input mode each used.
    Configuration roundTrip;
    mapFromDevice(mapped.tables, roundTrip, nullptr);
    CHECK(roundTrip.integratorRows.size() == 3);
    if (roundTrip.integratorRows.size() == 3) {
        const IntegratorRow &back = roundTrip.integratorRows[2];
        CHECK(back.countDown);
        CHECK(back.preserveValue);
        CHECK(back.rollover);            // v21, through mapToDevice + mapFromDevice
        CHECK(qAbs(back.startValue - 60.0) < 1e-4);
        CHECK(qAbs(back.resetValue - 55.0) < 1e-4);
        CHECK(!roundTrip.integratorRows[0].countDown);
        CHECK(!roundTrip.integratorRows[0].preserveValue);
        CHECK(!roundTrip.integratorRows[0].rollover);   // and stays clear where unset
    }
    if (roundTrip.integratorRows.size() == 3) {
        const IntegratorRow &r = roundTrip.integratorRows[0];
        CHECK(r.outputChannel == QStringLiteral("Fuel Used"));
        CHECK(r.inputIsChannel);
        CHECK(r.inputChannel == QStringLiteral("Fuel Flow"));
        CHECK(r.enableChannel == QStringLiteral("Engine Run"));
        CHECK(r.resetChannel == QStringLiteral("Trip Clear"));
        CHECK(r.rateHz == 20);
        CHECK(qAbs(r.maxValue - 500.0) < 1e-4);

        const IntegratorRow &r2 = roundTrip.integratorRows[1];
        CHECK(!r2.inputIsChannel);
        CHECK(qAbs(r2.inputValue - 0.5) < 1e-6);
        CHECK(r2.enableChannel.isEmpty());
        CHECK(r2.resetChannel.isEmpty());
    }

    // JSON persistence round-trip.
    {
        QTemporaryFile file;
        CHECK(file.open());
        const QString path = file.fileName();
        file.close();
        QString error;
        CHECK(config.saveToFile(path, &error));
        Configuration loaded;
        CHECK(loaded.loadFromFile(path, &error));
        CHECK(loaded.integratorRows.size() == 3);
        if (loaded.integratorRows.size() == 3) {
            CHECK(loaded.integratorRows[0].inputChannel == QStringLiteral("Fuel Flow"));
            CHECK(loaded.integratorRows[0].rateHz == 20);
            CHECK(loaded.integratorRows[1].inputIsChannel == false);
            CHECK(qAbs(loaded.integratorRows[1].inputValue - 0.5) < 1e-6);
            CHECK(loaded.integratorRows[2].countDown);
            CHECK(loaded.integratorRows[2].preserveValue);
            CHECK(loaded.integratorRows[2].rollover);      // v21, through the file
            CHECK(qAbs(loaded.integratorRows[2].startValue - 60.0) < 1e-6);
            CHECK(qAbs(loaded.integratorRows[2].resetValue - 55.0) < 1e-6);
        }
    }

    // A renamed channel has to follow every one of the four references.
    {
        Configuration renamed;
        config.copyContentTo(renamed);
        CHECK(renamed.renameChannelReferences(QStringLiteral("Fuel Flow"),
                                              QStringLiteral("Flow")) > 0);
        CHECK(renamed.integratorRows[0].inputChannel == QStringLiteral("Flow"));
    }

    // An input channel nothing writes YET still maps: reading a channel is
    // always expressible, so the input resolves to a virtual value slot holding
    // the default. It must NOT collapse to the constant-input path, which would
    // accumulate input_const forever and read back as a different row.
    {
        Configuration open;
        IntegratorRow orphan;
        orphan.outputChannel = QStringLiteral("Total");
        orphan.inputChannel = QStringLiteral("Nothing Writes This");
        open.integratorRows.append(orphan);
        const MappingResult m = mapToDevice(open);
        CHECK(m.ok());
        CHECK(m.tables.integrators.size() == 1);
        if (m.tables.integrators.size() == 1) {
            const IntegratorConfig &ic = m.tables.integrators[0];
            CHECK(!(ic.flags & INTEGFLAG_CONST_INPUT)); // still a channel input
            CHECK(ic.input_signal_idx != SIG_MSG_NONE);
            CHECK(m.signalToChannel.value(ic.input_signal_idx)
                  == QStringLiteral("Nothing Writes This"));
        }
    }

    // A BLANK channel input is still an error: there is nothing to read, and it
    // must not be mistaken for the constant-input mode.
    {
        Configuration bad;
        IntegratorRow blank;
        blank.outputChannel = QStringLiteral("Total");
        blank.inputIsChannel = true; // no inputChannel
        bad.integratorRows.append(blank);
        const MappingResult m = mapToDevice(bad);
        CHECK(!m.ok());
        CHECK(m.tables.integrators.isEmpty());
    }

    // More rows than the device has slots is an error, not a silent truncation.
    {
        Configuration full;
        for (int i = 0; i < MAX_INTEGRATORS + 1; ++i) {
            IntegratorRow r;
            r.outputChannel = QStringLiteral("Total %1").arg(i);
            r.inputIsChannel = false;
            r.inputValue = 1;
            full.integratorRows.append(r);
        }
        const MappingResult m = mapToDevice(full);
        CHECK(!m.ok());
        CHECK(m.tables.integrators.size() == MAX_INTEGRATORS);
    }

    // Feeding an integrator its own output doubles it every step instead of
    // accumulating; validation must call that out rather than let it diverge.
    // A Warning, not an Error: one row reading and writing its own slot is the
    // user's call, and errors block Send.
    {
        Configuration loop;
        IntegratorRow self;
        self.outputChannel = QStringLiteral("Total");
        self.inputChannel = QStringLiteral("Total");
        loop.integratorRows.append(self);
        bool flagged = false;
        for (const ValidationIssue &v : validateConfiguration(loop)) {
            if (v.severity == ValidationIssue::Warning
                && v.message.contains(QStringLiteral("same channel")))
                flagged = true;
            CHECK(v.severity != ValidationIssue::Error);
        }
        CHECK(flagged);
    }

    // v17: counters and integrators share ONE 20-entry preserve ring, so the
    // budget has to be counted across both. 18 counters + 8 integrators is
    // under the limit for each table alone but over it together — the case a
    // per-table check would wave through and the device would silently trim.
    {
        const auto preservedCount = [](int counters, int integrators,
                                       const DeviceCapacity &target = DeviceCapacity::builtIn()) {
            Configuration cfg;
            cfg.setCapacity(target);
            for (int i = 0; i < counters; ++i) {
                CounterRow c;
                c.outputChannel = QStringLiteral("C%1").arg(i);
                c.preserveValue = true;
                cfg.counterRows.append(c);
            }
            for (int i = 0; i < integrators; ++i) {
                IntegratorRow g;
                g.outputChannel = QStringLiteral("I%1").arg(i);
                g.inputIsChannel = false;
                g.inputValue = 1;
                g.preserveValue = true;
                cfg.integratorRows.append(g);
            }
            int errors = 0;
            for (const ValidationIssue &v : validateConfiguration(cfg))
                if (v.severity == ValidationIssue::Error
                    && v.message.contains(QStringLiteral("Preserve value enabled")))
                    ++errors;
            return errors;
        };
        CHECK(preservedCount(18, 8) == 1); // 26 total — over the shared ring
        CHECK(preservedCount(18, 2) == 0); // 20 total — exactly the limit
        CHECK(preservedCount(0, 8) == 0);  // integrators alone always fit

        // A CAN Triple 2.0 target states its own figures (capacity report
        // format 2): every counter and integrator, written every 0.1 s, in
        // memory with no wear. The same documents fit it.
        DeviceCapacity two = DeviceCapacity::builtIn();
        two.reported = true;
        two.retainedValues = MAX_COUNTERS + MAX_INTEGRATORS;
        two.retainedIntervalMs = 100;
        two.retainedNoWear = true;
        CHECK(preservedCount(18, 8, two) == 0);
        CHECK(preservedCount(MAX_COUNTERS, MAX_INTEGRATORS, two) == 0);
        DeviceCapacity tight = two;
        tight.retainedValues = 10;
        CHECK(preservedCount(10, 1, tight) == 1); // the limit is whatever the target states

        // The wear note is about flash erases: said for a flash target, not for FRAM.
        const auto wearNotes = [](const DeviceCapacity &target) {
            Configuration cfg;
            cfg.setCapacity(target);
            IntegratorRow g;
            g.outputChannel = QStringLiteral("Distance");
            g.inputIsChannel = false;
            g.inputValue = 1;
            g.preserveValue = true;
            cfg.integratorRows.append(g);
            int notes = 0;
            for (const ValidationIssue &v : validateConfiguration(cfg))
                if (v.message.contains(QStringLiteral("flash erase")))
                    ++notes;
            return notes;
        };
        CHECK(wearNotes(DeviceCapacity::builtIn()) == 1);
        CHECK(wearNotes(two) == 0);

        // The figures travel with the document's target, and a changed figure
        // is a changed target (the file has something to save).
        DeviceCapacity back;
        CHECK(DeviceCapacity::fromJson(two.toJson(), &back));
        CHECK(back.retainedValues == two.retainedValues && back.retainedIntervalMs == 100
              && back.retainedNoWear);
        CHECK(back.sameLayout(DeviceCapacity::builtIn())); // no table moved for them
        DeviceCapacity plain;
        CHECK(DeviceCapacity::fromJson(DeviceCapacity::builtIn().toJson(), &plain));
        CHECK(plain.retainedValues == 0 && plain.retainedLimit() == kRetainedValuesBuiltIn
              && plain.retainedWearLimited());
        Configuration doc;
        doc.setCapacity(DeviceCapacity::builtIn());
        doc.setDirty(false);
        doc.setCapacity(two);
        CHECK(doc.isDirty());

        // At Send, against the unit on the cable: preserved rows past what it
        // keeps are refused before anything is sent.
        DeviceTables tables;
        for (int i = 0; i < 26; ++i) {
            CounterConfig c{};
            c.flags = COUNTERFLAG_ACTIVE | COUNTERFLAG_PRESERVE;
            tables.counters.append(c);
        }
        const QStringList over = tablesExceeding(tables, DeviceCapacity::builtIn());
        CHECK(over.size() == 1
              && over.first() == QStringLiteral("26 counters and integrators set to Preserve "
                                                "their value, but this device keeps 20"));
        CHECK(tablesExceeding(tables, two).isEmpty());
        tables.counters[0].flags = COUNTERFLAG_PRESERVE; // an inactive row keeps nothing
        CHECK(tablesExceeding(tables, DeviceCapacity::builtIn()).size() == 1);
        for (int i = 1; i < 6; ++i)
            tables.counters[i].flags = COUNTERFLAG_ACTIVE;
        CHECK(tablesExceeding(tables, DeviceCapacity::builtIn()).isEmpty()); // 20 left
    }

    // A preserved integrator with no reset input can never be cleared at all —
    // a power cycle no longer helps, which is worth saying differently.
    {
        Configuration cfg;
        IntegratorRow g;
        g.outputChannel = QStringLiteral("Odometer");
        g.inputIsChannel = false;
        g.inputValue = 1;
        g.preserveValue = true;
        cfg.integratorRows.append(g);
        bool flagged = false;
        for (const ValidationIssue &v : validateConfiguration(cfg))
            if (v.message.contains(QStringLiteral("nothing can ever clear")))
                flagged = true;
        CHECK(flagged);
    }

    // A count-down integrator starting at or below its floor is finished before
    // it begins — the "forgot to set the peak" mistake.
    {
        Configuration cfg;
        IntegratorRow g;
        g.outputChannel = QStringLiteral("Fuel Left");
        g.inputIsChannel = false;
        g.inputValue = 1;
        g.countDown = true;
        g.startValue = 0; // never set
        g.minValue = 0;
        g.maxValue = 60;
        cfg.integratorRows.append(g);
        bool flagged = false;
        for (const ValidationIssue &v : validateConfiguration(cfg))
            if (v.message.contains(QStringLiteral("already at or below")))
                flagged = true;
        CHECK(flagged);
    }
}

static void testDbcImport()
{
    const QString dbc = QStringLiteral(R"DBC(VERSION "unit-test"

BO_ 1600 EngineData: 8 ECU
 SG_ EngineRPM : 0|16@1+ (1,0) [0|20000] "rpm" Dash
 SG_ EngineTemp : 23|16@0- (0.1,-40) [-40|215] "degC" Dash
 SG_ BoostF : 32|32@1+ (1,0) [0|500] "kPa" Dash

BO_ 2147483939 ExtMsg: 8 ECU
 SG_ Foo : 8|8@1+ (1,0) [0|255] "" Vector__XXX

BO_ 512 MuxMsg: 8 ECU
 SG_ Selector M : 0|8@1+ (1,0) [0|255] "" Vector__XXX
 SG_ ValA m0 : 8|16@1+ (1,0) [0|65535] "" Vector__XXX
 SG_ ValB m1 : 8|16@1+ (1,0) [0|65535] "" Vector__XXX

SIG_VALTYPE_ 1600 BoostF : 1;
)DBC");

    QStringList warnings;
    const DbcFile file = parseDbc(dbc, &warnings);
    CHECK(file.version == QStringLiteral("unit-test"));
    CHECK(file.messages.size() == 3);

    // --- Messages come back in arbitration-id order, lowest first ---
    // The file lists them 1600, 2147483939, 512; the import sorts them. Note
    // which one lands FIRST: ExtMsg's raw id is 0x80000123, whose top bit is
    // only the extended-frame flag, so its actual arbitration id is 0x123 —
    // the lowest of the three. Sorting on the raw id instead would file it
    // last, which is exactly the mistake this pins.
    CHECK(file.messages[0].name == QStringLiteral("ExtMsg"));      // 0x123
    CHECK(file.messages[1].name == QStringLiteral("MuxMsg"));      // 0x200
    CHECK(file.messages[2].name == QStringLiteral("EngineData"));  // 0x640
    for (int i = 0; i + 1 < file.messages.size(); ++i)
        CHECK(file.messages[i].canId <= file.messages[i + 1].canId);

    // Everything below looks messages up BY NAME, so these assertions test the
    // parsing rather than the ordering and do not have to move if the sort ever
    // changes again.
    const auto byName = [&file](const char *name) -> const DbcMessage & {
        for (const DbcMessage &m : file.messages)
            if (m.name == QLatin1String(name))
                return m;
        static const DbcMessage none;
        return none;
    };

    // --- Message + signal parsing ---
    const DbcMessage &eng = byName("EngineData");
    CHECK(eng.name == QStringLiteral("EngineData"));
    CHECK(eng.canId == 0x640u);
    CHECK(!eng.extended);
    CHECK(eng.dlc == 8);
    CHECK(eng.signalList.size() == 3);
    const DbcSignal &rpm = eng.signalList[0];
    CHECK(rpm.name == QStringLiteral("EngineRPM"));
    CHECK(rpm.startBit == 0 && rpm.bitLength == 16);
    CHECK(!rpm.bigEndian && !rpm.isSigned);
    CHECK(qAbs(rpm.factor - 1.0) < 1e-9);
    CHECK(rpm.valueType == 0); // no SIG_VALTYPE_ marker — plain integer
    const DbcSignal &temp = eng.signalList[1];
    CHECK(temp.bigEndian && temp.isSigned);
    CHECK(temp.startBit == 23 && temp.bitLength == 16);
    CHECK(qAbs(temp.factor - 0.1) < 1e-9 && qAbs(temp.offset + 40.0) < 1e-9);

    // --- SIG_VALTYPE_ float marker -> IEEE754 comms row + float channel ---
    const DbcSignal &boost = eng.signalList[2];
    CHECK(boost.valueType == 1);
    {
        const CommsChannelRow r = rowFromDbcSignal(boost, QStringLiteral("Boost"));
        CHECK(r.dbcType == int(DbcType::IEEE754));
        CHECK(r.bitLength == 32);
        const Channel c = channelFromDbcSignal(boost, QStringLiteral("Boost"));
        CHECK(c.dataType == QStringLiteral("float"));
    }

    const DbcMessage &ext = byName("ExtMsg");
    CHECK(ext.extended);
    CHECK(ext.canId == 0x123u); // 2147483939 = 0x80000123, bit31 = extended flag

    // --- Motorola MSB -> LSB start-bit conversion (the crux) ---
    // Intel is identity.
    CHECK(dbcStartBitToLsb(16, 16, false) == 16);
    // Motorola 16-bit whose MSB is byte 0 bit 7 (DBC start 7) has its LSB at
    // byte 1 bit 0 = app start 8 (value = data[0]<<8 | data[1]).
    CHECK(dbcStartBitToLsb(7, 16, true) == 8);
    // MSB at byte 2 bit 7 (DBC start 23) -> LSB at byte 3 bit 0 = 24.
    CHECK(dbcStartBitToLsb(23, 16, true) == 24);
    // MSB at byte 1 bit 7 (DBC start 15) -> LSB at byte 2 bit 0 = 16.
    CHECK(dbcStartBitToLsb(15, 16, true) == 16);

    // Converted rows must satisfy computeExtraction with the right byte order.
    {
        const CommsChannelRow r = rowFromDbcSignal(temp, QStringLiteral("Engine Temp"));
        CHECK(r.startBit == 24); // 23 (MSB) -> 24 (LSB)
        CHECK(r.dbcType == int(DbcType::Signed));
        ExtractionFields f;
        QString reason;
        CHECK(computeExtraction(r, alignmentForDbcSignal(temp), 8, &f, &reason));
        CHECK(f.byteOrder == 1 && f.startBit == 24 && f.valueType == SIGNAL_TYPE_INT16);
    }
    {
        const CommsChannelRow r = rowFromDbcSignal(rpm, QStringLiteral("Engine RPM"));
        CHECK(r.startBit == 0);
        ExtractionFields f;
        QString reason;
        CHECK(computeExtraction(r, alignmentForDbcSignal(rpm), 8, &f, &reason));
        CHECK(f.byteOrder == 0 && f.startBit == 0);
    }

    // --- Channel derivation ---
    const Channel tch = channelFromDbcSignal(temp, QStringLiteral("Engine Temp"));
    CHECK(tch.quantity == QStringLiteral("Temperature")); // "degC"
    CHECK(tch.dataType == QStringLiteral("s16"));
    CHECK(tch.decimalPlaces == 1); // factor 0.1
    CHECK(quantityForUnit(QStringLiteral("rpm")) == QStringLiteral("Rotational Speed"));
    CHECK(quantityForUnit(QStringLiteral("kPa")) == QStringLiteral("Pressure and Stress"));
    CHECK(quantityForUnit(QString()) == QStringLiteral("Unitless"));

    // --- v14 multi-term conditions: JSON, back-compat, and the shared fold ---
    {
        // The bracketing helper is what the report and the editor both render,
        // so it has to spell out the LEFT-TO-RIGHT grouping.
        CHECK(joinConditionTerms({QStringLiteral("A")}, {}, QStringLiteral("AND"),
                                 QStringLiteral("OR"))
              == QStringLiteral("A"));
        CHECK(joinConditionTerms({QStringLiteral("A"), QStringLiteral("B")},
                                 {int(COND_JOIN_AND)}, QStringLiteral("AND"),
                                 QStringLiteral("OR"))
              == QStringLiteral("A AND B"));
        CHECK(joinConditionTerms({QStringLiteral("A"), QStringLiteral("B"), QStringLiteral("C")},
                                 {int(COND_JOIN_AND), int(COND_JOIN_OR)}, QStringLiteral("AND"),
                                 QStringLiteral("OR"))
              == QStringLiteral("(A AND B) OR C"));
        // The case where left-to-right and C precedence differ must render with
        // the brackets that show which one this app means.
        CHECK(joinConditionTerms({QStringLiteral("A"), QStringLiteral("B"), QStringLiteral("C")},
                                 {int(COND_JOIN_OR), int(COND_JOIN_AND)}, QStringLiteral("AND"),
                                 QStringLiteral("OR"))
              == QStringLiteral("(A OR B) AND C"));

        // A pre-modes file holds one expression and no mode, and MIGRATES to a
        // Set/Reset whose Reset is the logical inverse of its Set. That pairing
        // is what makes the migrated condition behave exactly like the level it
        // used to be — it sets whenever the expression holds and resets whenever
        // it does not — and testMigratedResetIsTheExactInverse proves the
        // inversion itself over every operator and joiner combination.
        QJsonObject legacy;
        legacy["aChannel"] = QStringLiteral("Engine RPM");
        legacy["op"] = int(COND_OP_GT);
        legacy["bIsChannel"] = false;
        legacy["bConst"] = 5000.0;
        legacy["outputChannel"] = QStringLiteral("RPM High");
        legacy["active"] = true;
        const ConditionRow fromOld = ConditionRow::fromJson(legacy);
        CHECK(fromOld.mode == ConditionMode::SetReset);
        CHECK(fromOld.setTerms.size() == 1);
        CHECK(fromOld.setJoiners.isEmpty());
        CHECK(fromOld.setTerms[0].aChannel == QStringLiteral("Engine RPM"));
        CHECK(fromOld.setTerms[0].op == int(COND_OP_GT));
        CHECK(qFuzzyCompare(fromOld.setTerms[0].bConst, 5000.0));
        // > inverts to <=, on the same operands.
        CHECK(fromOld.resetTerms.size() == 1);
        CHECK(fromOld.resetTerms[0].op == int(COND_OP_LTE));
        CHECK(fromOld.resetTerms[0].aChannel == QStringLiteral("Engine RPM"));
        CHECK(qFuzzyCompare(fromOld.resetTerms[0].bConst, 5000.0));
        CHECK(fromOld.outputChannel == QStringLiteral("RPM High"));

        // A modes row round-trips through JSON with both expressions intact.
        ConditionRow multi;
        ConditionTermRow t1, t2, t3;
        t1.aChannel = QStringLiteral("RPM");
        t1.op = int(COND_OP_LT);
        t1.bConst = 1500;
        t2.aChannel = QStringLiteral("RPM");
        t2.op = int(COND_OP_GT);
        t2.bConst = 100;
        t3.aChannel = QStringLiteral("TPS");
        t3.op = int(COND_OP_LT);
        t3.bConst = 1;
        multi.setTerms = {t1, t2, t3};
        multi.setJoiners = {int(COND_JOIN_AND), int(COND_JOIN_OR)};
        multi.resetTerms = {t3};
        multi.resetJoiners = {};
        multi.outputChannel = QStringLiteral("InBand");
        const ConditionRow back = ConditionRow::fromJson(multi.toJson());
        CHECK(back.mode == ConditionMode::SetReset);
        CHECK(back.setTerms.size() == 3);
        CHECK(back.setJoiners == multi.setJoiners);
        CHECK(back.setTerms[2].aChannel == QStringLiteral("TPS"));
        CHECK(back.resetTerms.size() == 1);
        CHECK(back.resetTerms[0].aChannel == QStringLiteral("TPS"));
        CHECK(back.inputChannels().contains(QStringLiteral("TPS")));

        // A Momentary carries its latch frequency, clamped to what the device
        // can spend against its 10 ms pass.
        ConditionRow mom;
        mom.mode = ConditionMode::Momentary;
        mom.latchHz = 20;
        mom.setTerms = {t1};
        mom.outputChannel = QStringLiteral("Pulse");
        const ConditionRow momBack = ConditionRow::fromJson(mom.toJson());
        CHECK(momBack.mode == ConditionMode::Momentary);
        CHECK(momBack.latchHz == 20);
        QJsonObject silly = mom.toJson();
        silly["latchHz"] = 5000;
        CHECK(ConditionRow::fromJson(silly).latchHz == int(COND_LATCH_MAX_HZ));

        // The joiner-per-gap invariant is repaired on load, so a hand-edited or
        // truncated file can't produce an expression the mapper can't emit.
        QJsonObject ragged = multi.toJson();
        QJsonObject raggedSet = ragged["set"].toObject();
        raggedSet["joiners"] = QJsonArray{}; // gaps with no joiners
        ragged["set"] = raggedSet;
        const ConditionRow fixed = ConditionRow::fromJson(ragged);
        CHECK(fixed.setTerms.size() == 3);
        CHECK(fixed.setJoiners.size() == 2);
        CHECK(fixed.setJoiners[0] == int(COND_JOIN_AND)); // defaults to AND

        // Renaming a channel reaches every comparison of BOTH expressions, not
        // just the first, and not just the Set.
        Configuration rn;
        rn.conditionRows.append(multi);
        rn.renameChannelReferences(QStringLiteral("TPS"), QStringLiteral("Throttle"));
        CHECK(rn.conditionRows[0].setTerms[2].aChannel == QStringLiteral("Throttle"));
        CHECK(rn.conditionRows[0].resetTerms[0].aChannel == QStringLiteral("Throttle"));
        rn.renameChannelReferences(QStringLiteral("RPM"), QStringLiteral("EngineSpeed"));
        CHECK(rn.conditionRows[0].setTerms[0].aChannel == QStringLiteral("EngineSpeed"));
        CHECK(rn.conditionRows[0].setTerms[1].aChannel == QStringLiteral("EngineSpeed"));
    }

    // --- Storage type is sized from the PHYSICAL range, not the bit width ---
    // Picking by raw width silently truncates a scaled channel: the firmware
    // clamps every reading to the channel's min/max, so a too-small type caps
    // the signal far below what it can actually carry.
    {
        // The real-world case: 16-bit raw at 0.036 km/h per bit spans
        // 0..2359.26 and needs 3 dp. u16 at 3 dp reaches only 65.535, so the
        // type must widen to u32 (which reaches 4294967.295).
        DbcSignal speed;
        speed.name = QStringLiteral("WheelSpeed");
        speed.startBit = 0;
        speed.bitLength = 16;
        speed.isSigned = false;
        speed.factor = 0.036;
        speed.offset = 0.0;
        speed.unit = QStringLiteral("km/h");
        double lo = 0, hi = 0;
        dbcPhysicalRange(speed, &lo, &hi);
        CHECK(qAbs(lo) < 1e-9);
        CHECK(qAbs(hi - 2359.26) < 1e-6);
        const Channel sc = channelFromDbcSignal(speed, QStringLiteral("Wheel Speed"));
        CHECK(sc.decimalPlaces == 3);
        CHECK(sc.dataType == QStringLiteral("u32"));
        CHECK(qAbs(sc.maxValue - 2359.26) < 1e-6); // NOT clamped to 65.535
        // The chosen type really can represent the whole range at 3 dp.
        CHECK(sc.maxValue <= 4294967295.0 * sc.baseResolution + 1e-6);

        // An UNSIGNED field with a negative offset is a signed channel: the
        // classic temperature signal spans -40..215, which no u8 can hold and
        // which s8 (max 127) cannot either — s16 is the smallest that fits.
        DbcSignal temp;
        temp.bitLength = 8;
        temp.isSigned = false;
        temp.factor = 1.0;
        temp.offset = -40.0;
        dbcPhysicalRange(temp, &lo, &hi);
        CHECK(qAbs(lo + 40.0) < 1e-9 && qAbs(hi - 215.0) < 1e-9);
        const Channel tc = channelFromDbcSignal(temp, QStringLiteral("Coolant Temp"));
        CHECK(tc.dataType == QStringLiteral("s16"));
        CHECK(qAbs(tc.minValue + 40.0) < 1e-9);

        // A plain 8-bit counter still lands on the smallest type.
        DbcSignal small;
        small.bitLength = 8;
        small.isSigned = false;
        small.factor = 1.0;
        CHECK(channelFromDbcSignal(small, QStringLiteral("Ctr")).dataType
              == QStringLiteral("u8"));

        // A declared [min|max] is the author's intent and still drives sizing:
        // a narrower declared range can legitimately fit a smaller type than
        // the field's full encodable span would need.
        DbcSignal declared = speed;
        declared.minValue = 0.0;
        declared.maxValue = 60.0; // 60000 counts at 3 dp — inside u16's 65535
        const Channel dc = channelFromDbcSignal(declared, QStringLiteral("Decl"));
        CHECK(qAbs(dc.maxValue - 60.0) < 1e-9);
        CHECK(dc.dataType == QStringLiteral("u16"));
        DbcSignal declaredWide = speed;
        declaredWide.minValue = 0.0;
        declaredWide.maxValue = 100.0; // 100000 counts at 3 dp — needs u32
        CHECK(channelFromDbcSignal(declaredWide, QStringLiteral("DeclW")).dataType
              == QStringLiteral("u32"));

        // A 1-bit flag stays boolean; a range no integer type can hold is float.
        DbcSignal flag;
        flag.bitLength = 1;
        flag.isSigned = false;
        flag.factor = 1.0;
        CHECK(channelFromDbcSignal(flag, QStringLiteral("Flag")).dataType
              == QStringLiteral("boolean"));

        // An IEEE754 signal's raw bits ARE the value, so the integer-span
        // derivation must NOT be applied to it — doing so would hand the
        // firmware a 0..4.29e9 clamp and pin every negative reading to 0.
        DbcSignal fsig;
        fsig.bitLength = 32;
        fsig.isSigned = false;
        fsig.factor = 1.0;
        fsig.valueType = 1; // SIG_VALTYPE_ float
        const Channel fc = channelFromDbcSignal(fsig, QStringLiteral("FloatSig"));
        CHECK(fc.dataType == QStringLiteral("float"));
        CHECK(fc.minValue < 0.0); // negative values must survive the clamp
        CHECK(qAbs(fc.minValue + 1e9) < 1.0 && qAbs(fc.maxValue - 1e9) < 1.0);

        // A span too wide for any integer type falls back to float, and the
        // range is kept INTACT: the dialogs' +/-1e9 float span is a display
        // convention, not a storage limit (min_val/max_val reach the device as
        // float32), so trimming to it would clamp away most of a wide signal —
        // the very failure this sizing work removes.
        DbcSignal odo;
        odo.bitLength = 32;
        odo.isSigned = false;
        odo.factor = 0.125; // 0..536870911.875 at 3 dp — past u32's reach
        const Channel oc = channelFromDbcSignal(odo, QStringLiteral("Odo"));
        CHECK(oc.dataType == QStringLiteral("float"));
        CHECK(qAbs(oc.maxValue - 536870911.875) < 1e-3);

        // J1939 High Resolution Total Vehicle Distance: 32-bit at 5 m/bit spans
        // 0..2.1e10 — an order of magnitude past the nominal float span. It must
        // survive whole, and its endpoints must stay correctly ordered (an
        // inverted pair makes the firmware pin every reading to max_val,
        // because it applies the min clamp first and the max clamp second).
        DbcSignal dist;
        dist.bitLength = 32;
        dist.isSigned = false;
        dist.factor = 5.0;
        const Channel dch = channelFromDbcSignal(dist, QStringLiteral("Distance"));
        CHECK(dch.dataType == QStringLiteral("float"));
        CHECK(dch.minValue < dch.maxValue);
        CHECK(dch.maxValue > 2.1e10);
        CHECK(storageTypeHoldsRange(dch.dataType, dch.minValue, dch.maxValue,
                                    dch.decimalPlaces)); // not falsely flagged

        // A span lying WHOLLY above the nominal float range (an epoch-second
        // base offset) must also come out well-ordered rather than inverted.
        DbcSignal epoch;
        epoch.bitLength = 32;
        epoch.isSigned = false;
        epoch.factor = 1.0;
        epoch.offset = 1500000000.0;
        const Channel ech = channelFromDbcSignal(epoch, QStringLiteral("AbsTime"));
        CHECK(ech.minValue < ech.maxValue);
        CHECK(ech.minValue >= 1.5e9);
        CHECK(storageTypeForRange(0.0, 1e12, 0) == QStringLiteral("float"));
        // Precision beyond a type's cap disqualifies it even when the range fits:
        // 0..2 at 4 dp is 20000 counts, past u8/s8's 2-dp cap, so u16 wins.
        CHECK(storageTypeForRange(0.0, 2.0, 4) == QStringLiteral("u16"));
        // Exact boundary: u16 at 3 dp reaches exactly 65.535.
        CHECK(storageTypeForRange(0.0, 65.535, 3) == QStringLiteral("u16"));
        CHECK(storageTypeForRange(0.0, 65.536, 3) == QStringLiteral("u32"));

        // End-to-end: the channel's range becomes the firmware's clamp
        // (CanSignalConfig::min_val/max_val, applied in applySignalScaling), so
        // the whole point of the sizing fix is that this reaches the device as
        // the signal's real span and not 65.535.
        Configuration scfg;
        scfg.bus[0].enabled = true;
        scfg.catalog().addOrUpdateUserChannel(sc);
        CommsSection srx;
        srx.name = QStringLiteral("Speed");
        srx.device = SectionDevice::ReceiveMessage;
        srx.alignment = SectionAlignment::WordSwap;
        srx.baseAddress = 0x200;
        srx.messageLengthBytes = 8;
        srx.rows.append(rowFromDbcSignal(speed, sc.name));
        scfg.bus[0].sections.append(srx);
        const MappingResult smr = mapToDevice(scfg);
        CHECK(smr.ok());
        const int sIdx = smr.channelToSignal.value(sc.name.toLower(), -1);
        CHECK(sIdx >= 0);
        if (sIdx >= 0) {
            const CanSignalConfig &ss = smr.tables.signalConfigs[sIdx];
            CHECK(qAbs(ss.factor - 0.036f) < 1e-6f);
            CHECK(ss.max_val > 2359.0f);  // was 65.535 before the sizing fix
            CHECK(qAbs(ss.min_val) < 1e-6f);
            // The top raw code must survive the clamp: 65535 * 0.036 = 2359.26.
            CHECK(65535.0f * ss.factor + ss.offset <= ss.max_val);
        }

        // The range became the USER'S to declare (the editor's two fields are
        // editable now), so a narrowed plausibility range - tighter than the
        // type span - must reach the device exactly as typed, not re-derived
        // back to what the type can carry.
        {
            DbcSignal rpmSig;
            rpmSig.bitLength = 16;
            rpmSig.isSigned = false;
            rpmSig.factor = 1.0;
            Channel rpm = channelFromDbcSignal(rpmSig, QStringLiteral("Engine RPM"));
            rpm.minValue = 0.0;    // the user's declared range,
            rpm.maxValue = 8000.0; // far inside u16's 0..65535
            Configuration ncfg;
            ncfg.bus[0].enabled = true;
            ncfg.catalog().addOrUpdateUserChannel(rpm);
            CommsSection nrx;
            nrx.name = QStringLiteral("RPM Rx");
            nrx.device = SectionDevice::ReceiveMessage;
            nrx.alignment = SectionAlignment::WordSwap; // the DBC row is Intel-coded
            nrx.baseAddress = 0x201;
            nrx.messageLengthBytes = 8;
            nrx.rows.append(rowFromDbcSignal(rpmSig, rpm.name));
            ncfg.bus[0].sections.append(nrx);
            const MappingResult nmr = mapToDevice(ncfg);
            CHECK(nmr.ok());
            const int nIdx = nmr.channelToSignal.value(rpm.name.toLower(), -1);
            CHECK(nIdx >= 0);
            if (nIdx >= 0) {
                const CanSignalConfig &ns = nmr.tables.signalConfigs[nIdx];
                CHECK(qAbs(ns.min_val) < 1e-6f);
                CHECK(qAbs(ns.max_val - 8000.0f) < 1e-3f);
            }

            // And an INVERTED range on a used channel is an Error before it
            // reaches hardware: the firmware applies the min clamp first and
            // the max clamp second, so min >= max pins every reading to max.
            rpm.minValue = 8000.0;
            rpm.maxValue = 0.0;
            ncfg.catalog().addOrUpdateUserChannel(rpm);
            bool rangeFlagged = false;
            for (const ValidationIssue &v : validateConfiguration(ncfg))
                if (v.severity == ValidationIssue::Error
                    && v.message.contains(QStringLiteral("pin every reading")))
                    rangeFlagged = true;
            CHECK(rangeFlagged);

            // An unused channel with the same inverted pair clamps nothing and
            // is not an Error - it reaches no signal row.
            Configuration ucfg;
            ucfg.bus[0].enabled = true;
            ucfg.catalog().addOrUpdateUserChannel(rpm);
            bool unusedFlagged = false;
            for (const ValidationIssue &v : validateConfiguration(ucfg))
                if (v.severity == ValidationIssue::Error
                    && v.message.contains(QStringLiteral("pin every reading")))
                    unusedFlagged = true;
            CHECK(!unusedFlagged);
        }

        // Get-from-device must size the reconstructed channel the same way, or
        // a Get would overwrite the catalogue with a bit-width guess that
        // contradicts the range it is paired with (and re-introduce the clamp
        // the next time the channel is edited).
        Configuration tcfg;
        tcfg.bus[0].enabled = true;
        tcfg.catalog().addOrUpdateUserChannel(tc); // Coolant Temp, -40..215
        CommsSection trx;
        trx.name = QStringLiteral("Temp");
        trx.device = SectionDevice::ReceiveMessage;
        trx.alignment = SectionAlignment::WordSwap;
        trx.baseAddress = 0x201;
        trx.messageLengthBytes = 8;
        trx.rows.append(rowFromDbcSignal(temp, tc.name));
        tcfg.bus[0].sections.append(trx);
        const MappingResult tmr = mapToDevice(tcfg);
        CHECK(tmr.ok());
        Configuration tback;
        mapFromDevice(tmr.tables, tback);
        const Channel rt = tback.catalog().findByName(tc.name);
        CHECK(rt.isValid());
        CHECK(rt.minValue < -39.0); // the negative range survived
        // Whatever type it came back as must be able to hold that range.
        CHECK(storageTypeForRange(rt.minValue, rt.maxValue, 0) == rt.dataType);
        CHECK(rt.dataType != QStringLiteral("u8")); // the old width guess

        // The Channel Editor flags an existing mis-sized channel using this
        // predicate, so it has to agree with the sizing rule in both
        // directions: what storageTypeForRange picks always holds the range,
        // and the too-small types it rejected never do.
        CHECK(storageTypeHoldsRange(QStringLiteral("u32"), 0.0, 2359.26, 3));
        CHECK(!storageTypeHoldsRange(QStringLiteral("u16"), 0.0, 2359.26, 3)); // the reported bug
        CHECK(!storageTypeHoldsRange(QStringLiteral("u8"), -40.0, 215.0, 0));  // negative offset
        CHECK(!storageTypeHoldsRange(QStringLiteral("u8"), 0.0, 102.0, 1));    // throttle 0.4%
        CHECK(storageTypeHoldsRange(QStringLiteral("u16"), 0.0, 65.535, 3));   // exact boundary
        CHECK(storageTypeHoldsRange(QStringLiteral("u16"), 0.0, 2.0, 4));      // 4 dp is u16's cap
        CHECK(!storageTypeHoldsRange(QStringLiteral("u8"), 0.0, 2.0, 4));      // past u8's 2 dp cap
        CHECK(storageTypeHoldsRange(QString(), 0.0, 1e9, 0));  // type not chosen yet: no warning
        CHECK(storageTypeHoldsRange(QStringLiteral("float"), -1e9, 1e9, 0));
        CHECK(storageTypeHoldsRange(QStringLiteral("boolean"), 0.0, 1.0, 0));
        CHECK(!storageTypeHoldsRange(QStringLiteral("boolean"), 0.0, 5.0, 0));
    }

    // --- Multiplexor selectors ---
    const DbcMessage &mux = byName("MuxMsg");
    CHECK(mux.hasMultiplexing());
    CHECK(mux.multiplexor() != nullptr);
    CHECK(mux.multiplexor()->name == QStringLiteral("Selector"));
    {
        int off = -1;
        quint32 id = 0, mask = 0;
        QString reason;
        CHECK(muxSelectorForValue(*mux.multiplexor(), 1, &off, &id, &mask, &reason));
        CHECK(off == 0 && mask == 0xFFu && id == 1u); // byte-0, full-byte selector
    }
    {
        // Sub-byte Intel multiplexor: bits 4..7 of byte 0.
        DbcSignal m;
        m.startBit = 4;
        m.bitLength = 4;
        m.bigEndian = false;
        int off = -1;
        quint32 id = 0, mask = 0;
        CHECK(muxSelectorForValue(m, 3, &off, &id, &mask, nullptr));
        CHECK(off == 0 && mask == 0xF0u && id == 0x30u); // 3 << 4
    }
    {
        // A Motorola multiplexor over two bytes: its most significant byte
        // first in the frame, so the value 0x1234 is the bytes 12 34, which
        // the unit's window (low byte first) reads as 0x3412.
        DbcSignal m;
        m.startBit = 7;
        m.bitLength = 16;
        m.bigEndian = true;
        int off = -1;
        quint32 id = 0, mask = 0;
        CHECK(muxSelectorForValue(m, 0x1234, &off, &id, &mask, nullptr));
        CHECK(off == 0 && mask == 0xFFFFu && id == 0x3412u);
    }
    {
        // Past the 4-byte window: an Intel field of 32 bits from bit 4 needs a
        // fifth byte.
        DbcSignal m;
        m.startBit = 4;
        m.bitLength = 32;
        m.bigEndian = false;
        int off = -1;
        quint32 id = 0, mask = 0;
        CHECK(!muxSelectorForValue(m, 0, &off, &id, &mask, nullptr));
        // And 32 bits from a byte's start fill it exactly.
        m.startBit = 8;
        CHECK(muxSelectorForValue(m, 0x11223344, &off, &id, &mask, nullptr));
        CHECK(off == 1 && mask == 0xFFFFFFFFu && id == 0x11223344u);
    }

    // --- Full DBC multiplexed message -> compound section -> device tables ---
    Configuration cfg;
    cfg.bus[0].enabled = true;
    CommsSection cs;
    cs.name = QStringLiteral("MuxMsg");
    cs.device = SectionDevice::ReceiveMessage;
    cs.alignment = SectionAlignment::WordSwap; // Intel
    cs.baseAddress = mux.canId;
    cs.messageLengthBytes = mux.dlc;
    cs.compound = true;
    // Compound has no always-present set: the non-muxed multiplexor "Selector"
    // is replicated into every identifier (each decodes under its own selector).
    QList<CommsChannelRow> commonRows;
    for (const DbcSignal &s : mux.signalList) {
        cfg.catalog().addOrUpdateUserChannel(channelFromDbcSignal(s, s.name));
        if (!s.isMultiplexed)
            commonRows.append(rowFromDbcSignal(s, s.name));
    }
    for (const DbcSignal &s : mux.signalList) {
        if (!s.isMultiplexed)
            continue;
        int off = 0;
        quint32 id = 0, mask = 0;
        QString reason;
        CHECK(muxSelectorForValue(*mux.multiplexor(), s.muxValue, &off, &id, &mask, &reason));
        CompoundIdentifier ci;
        ci.byteOffset = off;
        ci.id = id;
        ci.idMask = mask;
        ci.configured = true;
        ci.rows = commonRows; // replicate Selector
        ci.rows.append(rowFromDbcSignal(s, s.name));
        cs.identifiers.append(ci);
    }
    cfg.bus[0].sections.append(cs);

    const MappingResult mr = mapToDevice(cfg);
    CHECK(mr.ok());
    // 2 identifiers × (Selector + one Val) = 4 signals; Selector appears twice
    // (a distinct gated receive signal per identifier). Plus the device
    // channels, which ride every Send regardless of what the document says:
    // the CAN Triple's, every id before the supply block.
    CHECK(mr.tables.signalConfigs.size() == 4 + DEVCH_SUPPLY);
    const int selIdx = mr.channelToSignal.value(QStringLiteral("selector"), -1);
    const int aIdx = mr.channelToSignal.value(QStringLiteral("vala"), -1);
    CHECK(selIdx >= 0 && aIdx >= 0);
    if (selIdx >= 0)
        CHECK(mr.tables.signalConfigs[selIdx].mux_mask == 0xFFu); // gated now, not always-present
    if (aIdx >= 0) {
        CHECK(mr.tables.signalConfigs[aIdx].mux_mask == 0xFFu);
        CHECK(mr.tables.signalConfigs[aIdx].mux_id == 0u); // ValA is m0
    }

    // Round-trip back through Get: the tables rebuild a compound section with
    // no always-present rows (Selector is inside each identifier).
    Configuration recon;
    mapFromDevice(mr.tables, recon);
    bool found = false;
    for (int bi = 0; bi < 3 && !found; ++bi)
        for (const CommsSection &s : recon.bus[bi].sections)
            if (s.baseAddress == mux.canId) {
                found = true;
                CHECK(s.compound);
                CHECK(s.rows.isEmpty());          // no always-present set
                CHECK(s.identifiers.size() == 2); // each has Selector + its Val
            }
    CHECK(found);

    // v10: a mux mask on a TRANSMIT signal reconstructs as a compound transmit
    // section (one identifier); the MSGFLAG_TX_SEQUENTIAL flag maps to the mode.
    {
        DeviceTables t;
        CanMessageConfig m{};
        m.can_id = 0x7A0;
        m.flags = MSGFLAG_ACTIVE | MSGFLAG_TRANSMIT | MSGFLAG_TX_SEQUENTIAL;
        m.src_bus = 2;
        m.dlc = 8;
        t.messages.append(m);
        CanSignalConfig s{};
        sigSetHeader(s, 0, 0, 1);
        sigSetBits(s, 0, 8, SIGNAL_TYPE_UINT8, 0, 0);
        s.factor = 1.0f;
        s.max_val = 255.0f;
        s.mux_mask = 0x0F; // gated transmit signal -> compound transmit variant
        s.mux_id = 1;
        std::memcpy(s.label, "Gated Tx", 8);
        t.signalConfigs.append(s);
        Configuration r2;
        mapFromDevice(t, r2);
        bool ok = false;
        for (int bi = 0; bi < 3; ++bi)
            for (const CommsSection &sec : r2.bus[bi].sections)
                if (sec.baseAddress == 0x7A0)
                    ok = sec.compound && sec.isTransmit() && sec.identifiers.size() == 1
                         && sec.compoundTxMode == CompoundTxMode::Sequential;
        CHECK(ok);
    }

    // A compound message that mixes an ungated (mux_mask 0) signal with a gated
    // one (a legacy/foreign layout) folds the ungated signal into the identifier
    // — compound sections carry channels only inside identifiers, so nothing is
    // stranded in the now-hidden section.rows.
    {
        DeviceTables t;
        CanMessageConfig m{};
        m.can_id = 0x210;
        m.flags = MSGFLAG_ACTIVE;
        m.src_bus = 1;
        m.dlc = 8;
        t.messages.append(m);
        CanSignalConfig common{}; // ungated (always-present, legacy)
        sigSetHeader(common, 0, 0, 1);
        sigSetBits(common, 0, 8, SIGNAL_TYPE_UINT8, 0, 0);
        common.factor = 1.0f;
        common.max_val = 255.0f;
        common.mux_mask = 0;
        std::memcpy(common.label, "Common", 6);
        t.signalConfigs.append(common);
        CanSignalConfig gated{}; // gated -> makes the message compound
        sigSetHeader(gated, 0, 0, 1);
        sigSetBits(gated, 8, 16, SIGNAL_TYPE_UINT16, 0, 0);
        gated.factor = 1.0f;
        gated.max_val = 65535.0f;
        gated.mux_id = 1;
        gated.mux_mask = 0xFF;
        std::memcpy(gated.label, "RPM", 3);
        t.signalConfigs.append(gated);
        Configuration recon;
        mapFromDevice(t, recon);
        bool ok = false;
        for (int bi = 0; bi < 3; ++bi)
            for (const CommsSection &s : recon.bus[bi].sections)
                if (s.baseAddress == 0x210)
                    ok = s.compound && s.rows.isEmpty() && s.identifiers.size() == 1
                         && s.identifiers[0].rows.size() == 2; // Common folded in + RPM
        CHECK(ok);
    }

    // A gated (compound) receive path still warns when two distinct over-long
    // channels truncate to the same device label (would merge on read-back).
    // The editors cap names now; this is the backstop for older documents.
    {
        Configuration cfg;
        cfg.bus[0].enabled = true;
        // 36 bytes each, identical for the first 31 — the pair has to be
        // rebuilt for every label width, because names that collided at 15
        // bytes ("...SensorBank1/2" shares its first 15) fit comfortably inside
        // 31 and no longer collide at all. That is the widening working, not
        // the check failing.
        const QString n1 = QStringLiteral("EngineCoolantTemperatureSensorsBank1"); // 36 bytes
        const QString n2 = QStringLiteral("EngineCoolantTemperatureSensorsBank2"); // same first 31
        CHECK(n1.toUtf8().size() == 36 && n2.toUtf8().size() == 36);
        CHECK(n1.left(MAX_CHANNEL_NAME_BYTES) == n2.left(MAX_CHANNEL_NAME_BYTES));
        for (const QString &n : {n1, n2}) {
            Channel c;
            c.name = n;
            c.userDefined = true;
            cfg.catalog().addOrUpdateUserChannel(c);
        }
        CommsSection cs;
        cs.name = QStringLiteral("Rx 0x400");
        cs.device = SectionDevice::ReceiveMessage;
        cs.alignment = SectionAlignment::WordSwap;
        cs.baseAddress = 0x400;
        cs.messageLengthBytes = 8;
        cs.compound = true;
        CompoundIdentifier i1;
        i1.byteOffset = 0; i1.id = 1; i1.idMask = 0xFF; i1.configured = true;
        CommsChannelRow r1; r1.channelName = n1; r1.startBit = 8; r1.bitLength = 16;
        i1.rows.append(r1);
        cs.identifiers.append(i1);
        CompoundIdentifier i2;
        i2.byteOffset = 0; i2.id = 2; i2.idMask = 0xFF; i2.configured = true;
        CommsChannelRow r2; r2.channelName = n2; r2.startBit = 8; r2.bitLength = 16;
        i2.rows.append(r2);
        cs.identifiers.append(i2);
        cfg.bus[0].sections.append(cs);
        const MappingResult mr = mapToDevice(cfg);
        bool warned = false;
        for (const QString &w : mr.warnings)
            if (w.contains(QStringLiteral("same 31-byte device label")))
                warned = true;
        CHECK(warned);
    }

    // A single over-long name has nothing to collide with, but it still loses
    // its tail on the device — say so rather than truncating silently. Names at
    // the budget pass clean. (The editors cap new names; this covers documents
    // saved before the cap.)
    {
        const auto mapOneChannel = [](const QString &name) {
            Configuration cfg;
            cfg.bus[0].enabled = true;
            Channel c;
            c.name = name;
            c.userDefined = true;
            cfg.catalog().addOrUpdateUserChannel(c);
            CommsSection cs;
            cs.name = QStringLiteral("Rx 0x401");
            cs.device = SectionDevice::ReceiveMessage;
            cs.alignment = SectionAlignment::WordSwap;
            cs.baseAddress = 0x401;
            cs.messageLengthBytes = 8;
            CommsChannelRow row; row.channelName = name; row.startBit = 8; row.bitLength = 16;
            cs.rows.append(row);
            cfg.bus[0].sections.append(cs);
            return mapToDevice(cfg);
        };
        const auto warnsAboutLength = [](const MappingResult &mr) {
            for (const QString &w : mr.warnings)
                if (w.contains(QStringLiteral("longer than the 31-byte device label")))
                    return true;
            return false;
        };

        // 36 bytes, clipped to the first 31 ("...Sensor" ends exactly there).
        const MappingResult tooLong =
            mapOneChannel(QStringLiteral("Manifold Air Temperature Sensor Rear"));
        CHECK(warnsAboutLength(tooLong));
        CHECK(!tooLong.tables.signalConfigs.isEmpty());
        CHECK(std::strcmp(tooLong.tables.signalConfigs[0].label,
                          "Manifold Air Temperature Sensor")
              == 0);

        // Exactly at the budget: 31 bytes, no warning, nothing lost. The name
        // that used to sit at this boundary ("Manifold Temp15") is now well
        // inside it, which is the whole user-visible point of the wider label.
        const QString atBudget = QStringLiteral("Manifold Air Temperature Rear32");
        CHECK(atBudget.toUtf8().size() == MAX_CHANNEL_NAME_BYTES);
        const MappingResult exact = mapOneChannel(atBudget);
        CHECK(!warnsAboutLength(exact));
        CHECK(!exact.tables.signalConfigs.isEmpty());
        CHECK(exact.tables.signalConfigs[0].label[31] == '\0'); // the 32nd byte is the NUL
        CHECK(QString::fromUtf8(exact.tables.signalConfigs[0].label) == atBudget);

        // The budget is UTF-8 BYTES, not characters. A 31-CHARACTER name whose
        // characters are not ASCII overruns the 31-byte label, and the clip has
        // to stop on a codepoint boundary rather than leaving half of one
        // behind — a truncated multi-byte sequence is not a shorter name, it is
        // an invalid string.
        QString accented;
        for (int i = 0; i < 31; ++i)
            accented.append(QChar(0x00E9)); // 'é', two UTF-8 bytes each = 62
        CHECK(accented.size() == 31);
        CHECK(accented.toUtf8().size() == 62);
        const MappingResult wide = mapOneChannel(accented);
        CHECK(warnsAboutLength(wide));
        CHECK(!wide.tables.signalConfigs.isEmpty());
        const QByteArray stored(wide.tables.signalConfigs[0].label);
        CHECK(stored.size() == 30); // 15 whole characters, not 31 half-eaten bytes
        CHECK(QString::fromUtf8(stored) == accented.left(15));
    }
}

// The clamp/roll-over choice, all the way out and all the way back.
//
// Four journeys, because the flag has four chances to be dropped: the .ct3, the
// device record, the read back from a device, and a file written before the
// option existed.
// An identifier the user filled in but gave no channels to must reach the
// device, survive a Get, and come back still empty.
static void testChannellessIdentifierStillTransmits()
{
    Configuration cfg;
    cfg.bus[0].enabled = true;
    Channel ch;
    ch.name = QStringLiteral("Payload Byte");
    ch.dataType = QStringLiteral("u8");
    ch.userDefined = true;
    ch.minValue = 0;
    ch.maxValue = 255;
    cfg.catalog().addOrUpdateUserChannel(ch);

    CommsSection tx;
    tx.device = SectionDevice::TransmitMessage;
    tx.name = QStringLiteral("Request Frames");
    tx.baseAddress = 0x400;
    tx.messageLengthBytes = 8;
    tx.transmitRateHz = 10;
    tx.compound = true;
    const auto ident = [](int id, bool withRow, const QString &chName) {
        CompoundIdentifier ci;
        ci.byteOffset = 0;
        ci.id = quint32(id);
        ci.idMask = 0xFF;
        ci.configured = true;
        if (withRow) {
            CommsChannelRow r;
            r.channelName = chName;
            r.startBit = 8;
            r.bitLength = 8;
            r.dbcType = int(DbcType::Unsigned);
            r.dbcFactor = 1.0;
            ci.rows.append(r);
        }
        return ci;
    };
    tx.identifiers.append(ident(1, false, {}));            // selector only
    tx.identifiers.append(ident(2, true, ch.name));        // a real channel
    tx.identifiers.append(ident(3, false, {}));            // selector only
    // A slot the user never touched must NOT become a frame.
    CompoundIdentifier untouched;
    untouched.idMask = 0xFF;
    untouched.id = 4;
    untouched.configured = false;
    tx.identifiers.append(untouched);
    cfg.bus[0].sections.append(tx);

    const MappingResult mapped = mapToDevice(cfg);
    CHECK(mapped.errors.isEmpty());

    int selectorOnly = 0, realFields = 0;
    QList<int> declaredIds;
    for (const CanSignalConfig &sig : mapped.tables.signalConfigs) {
        if (sigMsgIdx(sig) == SIG_MSG_NONE)
            continue;
        if (sigSelectorOnly(sig)) {
            ++selectorOnly;
            declaredIds.append(int(sig.mux_id));
            CHECK(sig.mux_mask == 0xFF);
            CHECK(sigIsActive(sig) == 1);
        } else {
            ++realFields;
            CHECK(sig.mux_id == 2);
        }
    }
    // Two declared, one real field — and the unconfigured slot produced nothing.
    CHECK(selectorOnly == 2);
    CHECK(realFields == 1);
    std::sort(declaredIds.begin(), declaredIds.end());
    CHECK(declaredIds == (QList<int>{1, 3}));

    // Get: the identifiers come back, the empty ones still empty, and no
    // phantom channel is invented for a signal that names none.
    Configuration back;
    mapFromDevice(mapped.tables, back, nullptr);
    CHECK(back.bus[0].sections.size() == 1);
    const CommsSection &got = back.bus[0].sections[0];
    CHECK(got.compound);
    CHECK(got.identifiers.size() == 3); // 1, 2, 3 — never the untouched 4
    int emptyBack = 0;
    for (const CompoundIdentifier &ci : got.identifiers) {
        CHECK(ci.idMask == 0xFF);
        if (ci.rows.isEmpty()) {
            ++emptyBack;
            CHECK(ci.id == 1 || ci.id == 3);
        } else {
            CHECK(ci.id == 2);
            CHECK(ci.rows.size() == 1);
            CHECK(ci.rows[0].channelName == ch.name);
        }
    }
    CHECK(emptyBack == 2);
    for (const Channel &c : back.catalog().userChannels())
        CHECK(!c.name.startsWith(QStringLiteral("Signal ")));

    // And re-sending what came back produces the same thing — the round trip is
    // stable, not merely lossless once.
    const MappingResult again = mapToDevice(back);
    CHECK(again.errors.isEmpty());
    int againSelectorOnly = 0;
    for (const CanSignalConfig &sig : again.tables.signalConfigs)
        if (sigMsgIdx(sig) != SIG_MSG_NONE && sigSelectorOnly(sig))
            ++againSelectorOnly;
    CHECK(againSelectorOnly == 2);
}

static void testClampToRangeSurvivesEveryTrip()
{
    Configuration cfg;
    cfg.bus[0].enabled = true;
    Channel ch;
    ch.name = QStringLiteral("Rolling Count");
    ch.dataType = QStringLiteral("u16");
    ch.userDefined = true;
    ch.minValue = 0;
    ch.maxValue = 255;
    cfg.catalog().addOrUpdateUserChannel(ch);

    CommsSection tx;
    tx.device = SectionDevice::TransmitMessage;
    tx.name = QStringLiteral("Counter Out");
    tx.baseAddress = 0x300;
    tx.messageLengthBytes = 8;
    tx.transmitRateHz = 10;
    CommsChannelRow rolling;
    rolling.channelName = ch.name;
    rolling.startBit = 0;
    rolling.bitLength = 8;
    rolling.dbcType = int(DbcType::Unsigned);
    rolling.dbcFactor = 1.0;
    rolling.clampToRange = false; // the whole point of the row
    tx.rows.append(rolling);
    CommsChannelRow clamped = rolling;
    clamped.channelName = ch.name;
    clamped.startBit = 8;
    clamped.clampToRange = true;
    tx.rows.append(clamped);
    cfg.bus[0].sections.append(tx);

    // 1. Through a real file.
    QTemporaryDir dir;
    CHECK(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("clamp.ct3"));
    QString err;
    CHECK(cfg.saveToFile(path, &err));
    {
        Configuration back;
        CHECK(back.loadFromFile(path, &err));
        CHECK(back.bus[0].sections.size() == 1);
        const QList<CommsChannelRow> &rows = back.bus[0].sections[0].rows;
        CHECK(rows.size() == 2);
        CHECK(!rows[0].clampToRange);
        CHECK(rows[1].clampToRange);
    }

    // 2. Into the device record — and INVERTED, because the wire bit means
    //    wrap so that an all-zero legacy record means clamp.
    const MappingResult mapped = mapToDevice(cfg);
    CHECK(mapped.errors.isEmpty());
    int wrapping = 0, clamping = 0;
    for (const CanSignalConfig &sig : mapped.tables.signalConfigs) {
        if (sigMsgIdx(sig) == SIG_MSG_NONE)
            continue; // the channel's own value slot, not a field in the frame
        if (sigTxWrap(sig)) {
            ++wrapping;
            CHECK(sigStartBit(sig) == 0);
        } else {
            ++clamping;
            CHECK(sigStartBit(sig) == 8);
        }
        // The flag must not have disturbed the fields sharing its word.
        CHECK(sigIsActive(sig) == 1);
        CHECK(sigBitLength(sig) == 8);
    }
    CHECK(wrapping == 1);
    CHECK(clamping == 1);

    // 3. Back out of a device.
    {
        Configuration fromDevice;
        mapFromDevice(mapped.tables, fromDevice, nullptr);
        CHECK(fromDevice.bus[0].sections.size() == 1);
        const QList<CommsChannelRow> &rows = fromDevice.bus[0].sections[0].rows;
        CHECK(rows.size() == 2);
        for (const CommsChannelRow &r : rows)
            CHECK(r.clampToRange == (r.startBit == 8));
    }

    // 4. A row from before the option existed. An absent key is not "false" and
    //    not undefined — it is a file that could only ever clamp, and it has to
    //    keep clamping or a saved configuration changes behaviour on load.
    {
        QJsonObject legacy;
        legacy["channel"] = ch.name;
        legacy["startBit"] = 0;
        legacy["bitLength"] = 8;
        legacy["dbcType"] = int(DbcType::Unsigned);
        legacy["dbcFactor"] = 1.0;
        legacy["dbcOffset"] = 0.0;
        CHECK(!legacy.contains(QStringLiteral("clampToRange")));
        CHECK(CommsChannelRow::fromJson(legacy).clampToRange);
    }

    // And the key really is written, so a file that STATES it can be told from
    // one that predates it.
    CHECK(rolling.toJson().contains(QStringLiteral("clampToRange")));
    CHECK(!rolling.toJson()[QStringLiteral("clampToRange")].toBool(true));

    // 5. A receive row never carries it, whatever the model says, because the
    //    device would ignore it — and validation says so rather than letting
    //    the file and the device quietly disagree.
    Configuration rxCfg;
    rxCfg.bus[0].enabled = true;
    rxCfg.catalog().addOrUpdateUserChannel(ch);
    CommsSection rx;
    rx.device = SectionDevice::ReceiveMessage;
    rx.name = QStringLiteral("Counter In");
    rx.baseAddress = 0x301;
    rx.messageLengthBytes = 8;
    CommsChannelRow rxRow = rolling; // clampToRange == false, on a receive row
    rx.rows.append(rxRow);
    rxCfg.bus[0].sections.append(rx);
    const MappingResult rxMapped = mapToDevice(rxCfg);
    CHECK(rxMapped.errors.isEmpty());
    for (const CanSignalConfig &sig : rxMapped.tables.signalConfigs)
        CHECK(!sigTxWrap(sig));
    // That loop alone cannot fail — nothing in a receive map ever sets the bit —
    // so the falsifiable half is asserted directly: the receive emit CLEARS a
    // bit rather than trusting the slot to arrive clean, because the slot it
    // writes is one signalFor() may have created earlier. Drop the
    // sigSetTxWrap(sig, false) from device_mapper and this is what notices.
    CanSignalConfig dirty{};
    sigSetTxWrap(dirty, true);
    CHECK(sigTxWrap(dirty));
    sigSetHeader(dirty, 3, 0, 1);
    CHECK(sigTxWrap(dirty)); // a header write must not silently clean it either
    sigSetTxWrap(dirty, false);
    CHECK(!sigTxWrap(dirty));
    CHECK(sigMsgIdx(dirty) == 3);
    bool warned = false;
    for (const ValidationIssue &i : validateConfiguration(rxCfg))
        if (i.message.contains(QStringLiteral("receive row")))
            warned = true;
    CHECK(warned);

    // 6. The other contradiction: roll-over asked for on an IEEE754 field,
    //    which has no range to roll over.
    Configuration floatCfg;
    floatCfg.bus[0].enabled = true;
    floatCfg.catalog().addOrUpdateUserChannel(ch);
    CommsSection ftx;
    ftx.device = SectionDevice::TransmitMessage;
    ftx.name = QStringLiteral("Float Out");
    ftx.baseAddress = 0x302;
    ftx.messageLengthBytes = 8;
    ftx.transmitRateHz = 10;
    CommsChannelRow fRow;
    fRow.channelName = ch.name;
    fRow.startBit = 0;
    fRow.bitLength = 32;
    fRow.dbcType = int(DbcType::IEEE754);
    fRow.clampToRange = false;
    ftx.rows.append(fRow);
    floatCfg.bus[0].sections.append(ftx);
    bool floatWarned = false;
    for (const ValidationIssue &i : validateConfiguration(floatCfg))
        if (i.message.contains(QStringLiteral("IEEE754")))
            floatWarned = true;
    CHECK(floatWarned);

    // 7. And the two places a human is told about it. The Config Summary says
    //    so for a transmit row and stays quiet for a receive row, which is the
    //    same test the section editor's channel list applies — the two views of
    //    one row must not disagree.
    const QString txReport = configSummaryText(cfg);
    CHECK(txReport.contains(QStringLiteral("rolls over")));
    const QString rxReport = configSummaryText(rxCfg);
    CHECK(!rxReport.contains(QStringLiteral("rolls over")));
}

static void testConfigReport()
{
    Configuration cfg;
    cfg.bus[0].enabled = true;
    cfg.bus[0].termination = true;

    const auto addCh = [&cfg](const char *name, const char *dataType, const char *unit) {
        Channel c;
        c.name = QString::fromUtf8(name);
        c.dataType = QString::fromUtf8(dataType);
        c.unit = QString::fromUtf8(unit);
        c.userDefined = true;
        cfg.catalog().addOrUpdateUserChannel(c);
    };
    addCh("Engine RPM", "u16", "rpm");
    addCh("Engine Temp", "s16", "C");
    addCh("Orphan Channel", "u8", "");     // referenced nowhere -> unused
    addCh("Dormant Channel", "u8", "");    // referenced only by an Off section
    addCh("Diag Channel", "u8", "");       // Off section's diagnostic channel
    addCh("Zero Mask Value", "u16", "");   // row of a zero-mask (skipped) identifier

    // Receive section generating Engine RPM + Engine Temp.
    CommsSection rx;
    rx.name = QStringLiteral("Receive 0x640");
    rx.device = SectionDevice::ReceiveMessage;
    rx.alignment = SectionAlignment::WordSwap;
    rx.baseAddress = 0x640;
    rx.messageLengthBytes = 8;
    rx.defaultValueOnTimeout = true;
    rx.receiveTimeoutMs = 2200;
    CommsChannelRow rpm;
    rpm.channelName = QStringLiteral("Engine RPM");
    rpm.startBit = 0;
    rpm.bitLength = 16;
    rpm.dbcFactor = 0.25;
    rpm.defaultValue = 1234;
    rx.rows.append(rpm);
    CommsChannelRow temp;
    temp.channelName = QStringLiteral("Engine Temp");
    temp.startBit = 16;
    temp.bitLength = 16;
    temp.dbcType = int(DbcType::Signed);
    temp.dbcFactor = 0.1;
    temp.dbcOffset = -40;
    rx.rows.append(temp);
    cfg.bus[0].sections.append(rx);

    // Transmit section using a channel NOBODY generates -> incomplete.
    CommsSection tx;
    tx.name = QStringLiteral("Transmit 0x700");
    tx.device = SectionDevice::TransmitMessage;
    tx.alignment = SectionAlignment::WordSwap;
    tx.baseAddress = 0x700;
    tx.messageLengthBytes = 8;
    CommsChannelRow txRow;
    txRow.channelName = QStringLiteral("Ghost Output");
    txRow.startBit = 0;
    txRow.bitLength = 16;
    tx.rows.append(txRow);
    cfg.bus[0].sections.append(tx);

    // Off section referencing Dormant Channel — protected from "unused" but
    // neither generated nor used.
    CommsSection off;
    off.name = QStringLiteral("Disabled 0x123");
    off.device = SectionDevice::Off;
    off.diagnosticChannel = QStringLiteral("Diag Channel"); // still a reference
    CommsChannelRow offRow;
    offRow.channelName = QStringLiteral("Dormant Channel");
    off.rows.append(offRow);
    cfg.bus[0].sections.append(off);

    // Compound receive section (multiplexed).
    CommsSection cmp;
    cmp.name = QStringLiteral("Mux 0x200");
    cmp.device = SectionDevice::ReceiveMessage;
    cmp.alignment = SectionAlignment::WordSwap;
    cmp.baseAddress = 0x200;
    cmp.messageLengthBytes = 8;
    cmp.compound = true;
    CompoundIdentifier ident;
    ident.byteOffset = 0;
    ident.id = 1;
    ident.idMask = 0xFF;
    ident.configured = true;
    CommsChannelRow gated;
    gated.channelName = QStringLiteral("Gated Value");
    gated.startBit = 8;
    gated.bitLength = 16;
    ident.rows.append(gated);
    cmp.identifiers.append(ident);
    // Zero-mask identifier: the mapper skips it, so its rows must be dormant
    // (not generated, but protected from cleanup) and the report must say so.
    CompoundIdentifier zeroMask;
    zeroMask.byteOffset = 0;
    zeroMask.id = 0;
    zeroMask.idMask = 0;
    zeroMask.configured = true;
    CommsChannelRow zeroRow;
    zeroRow.channelName = QStringLiteral("Zero Mask Value");
    zeroRow.startBit = 24;
    zeroRow.bitLength = 8;
    zeroMask.rows.append(zeroRow);
    cmp.identifiers.append(zeroMask);
    cfg.bus[0].sections.append(cmp);

    // Math using Engine RPM; condition using the math result.
    MathRow m;
    m.op = MATH_OP_MUL;
    m.aIsChannel = true;
    m.aChannel = QStringLiteral("Engine RPM");
    m.bIsChannel = false;
    m.bConst = 0.5;
    m.destChannel = QStringLiteral("Half RPM");
    cfg.mathRows.append(m);
    ConditionRow c;
    c.setTerms[0].aChannel = QStringLiteral("Half RPM");
    c.setTerms[0].op = COND_OP_GT;
    c.setTerms[0].bConst = 1000;
    giveInverseReset(c);
    c.outputChannel = QStringLiteral("RPM High");
    cfg.conditionRows.append(c);
    ConstantRow k;
    k.name = QStringLiteral("Boost Target");
    k.dataType = QStringLiteral("float");
    k.decimalPlaces = 1;
    k.value = 12.5;
    cfg.constantRows.append(k);

    // ---- usage analysis ----
    const ChannelUsage usage = analyzeChannelUsage(cfg);
    CHECK(usage.generators.contains(QStringLiteral("engine rpm")));
    CHECK(usage.generators.contains(QStringLiteral("gated value")));   // compound rows count
    CHECK(usage.generators.contains(QStringLiteral("half rpm")));
    CHECK(usage.generators.contains(QStringLiteral("boost target")));
    CHECK(usage.users.contains(QStringLiteral("ghost output")));       // transmit consumes
    CHECK(usage.users.contains(QStringLiteral("engine rpm")));         // math input
    CHECK(usage.incomplete == QStringList{QStringLiteral("Ghost Output")});
    CHECK(usage.unused == QStringList{QStringLiteral("Orphan Channel")}); // dormant excluded
    CHECK(!usage.used.contains(QStringLiteral("Dormant Channel")));
    CHECK(usage.used.contains(QStringLiteral("Engine RPM")));
    // An Off section's diagnostic channel is dormant — never "unused"/removable.
    CHECK(!usage.unused.contains(QStringLiteral("Diag Channel")));
    // Zero-mask identifier rows are skipped by the mapper: not generated,
    // but protected from cleanup.
    CHECK(!usage.generators.contains(QStringLiteral("zero mask value")));
    CHECK(!usage.unused.contains(QStringLiteral("Zero Mask Value")));

    // ---- report content ----
    const QString text = configSummaryText(cfg);
    CHECK(text.contains(QStringLiteral("Channel Summary Report")));
    CHECK(text.contains(QStringLiteral("Summary Information")));
    CHECK(text.contains(QStringLiteral("Used Channels")));
    CHECK(text.contains(QStringLiteral("Channels By Function")));
    CHECK(text.contains(QStringLiteral("Incomplete Channels")));
    CHECK(text.contains(QStringLiteral("Unused Channels")));
    CHECK(text.contains(QStringLiteral("Orphan Channel")));
    CHECK(text.contains(QStringLiteral("Ghost Output")));
    // Extraction detail line for Engine RPM (factor 0.25, timeout default 1234).
    CHECK(text.contains(QStringLiteral("bit: 0, len: 16, unsigned, res: 0.25, +: 0, dflt: 1234")));
    CHECK(text.contains(QStringLiteral("bit: 16, len: 16, signed, res: 0.1, +: -40")));
    // Compound identifier group.
    CHECK(text.contains(QStringLiteral("Id[1]  offset 0, id 01, mask FF (byte 0 first)")));
    CHECK(text.contains(QStringLiteral("[mask 0 - skipped, not sent to the device]")));
    // Calculation headline + constants table.
    CHECK(text.contains(QStringLiteral("Half RPM = Engine RPM * 0.5")));
    CHECK(text.contains(QStringLiteral("RPM High = set (Half RPM > 1000)")));
    CHECK(text.contains(QStringLiteral("constant 12.5 (float, 1 dp)")));
    // Off section is listed but contributes no channel tables.
    CHECK(text.contains(QStringLiteral("[off]")));
    // Bus setup reports the termination resistor state.
    CHECK(text.contains(QStringLiteral("termination ON")));

    // HTML variant carries the same content, escaped and styled.
    const QString html = configSummaryHtml(cfg);
    CHECK(html.contains(QStringLiteral("<pre")));
    CHECK(html.contains(QStringLiteral("Channel Summary Report")));
    CHECK(html.contains(QStringLiteral("Orphan Channel")));

    // Validation surfaces the unused channel as Info (and only that one).
    int unusedInfos = 0;
    const auto issues = validateConfiguration(cfg);
    for (const ValidationIssue &issue : issues)
        if (issue.severity == ValidationIssue::Info
            && issue.message.contains(QStringLiteral("unused")))
            ++unusedInfos;
    CHECK(unusedInfos == 1);
}

static void testTransmitOrder()
{
    // The section list order is the transmit order: mapToDevice appends messages
    // in section order, and the firmware services its transmit table in index
    // order, so the top section is pushed to the bus first. Moving a section
    // (Move Up / Move Down) reorders the transmit table.
    Configuration cfg;
    cfg.bus[0].enabled = true;
    Channel c;
    c.name = QStringLiteral("TxCh");
    c.userDefined = true;
    cfg.catalog().addOrUpdateUserChannel(c);
    ConstantRow k; // generates TxCh so the transmit source exists
    k.name = QStringLiteral("TxCh");
    k.dataType = QStringLiteral("u16");
    k.value = 1;
    cfg.constantRows.append(k);

    const auto makeTx = [](quint32 id) {
        CommsSection s;
        s.name = QStringLiteral("Transmit 0x%1").arg(id, 0, 16);
        s.device = SectionDevice::TransmitMessage;
        s.alignment = SectionAlignment::WordSwap;
        s.baseAddress = id;
        s.messageLengthBytes = 8;
        s.transmitRateHz = 50;
        CommsChannelRow r;
        r.channelName = QStringLiteral("TxCh");
        r.startBit = 0;
        r.bitLength = 16;
        s.rows.append(r);
        return s;
    };
    cfg.bus[0].sections.append(makeTx(0x100));
    cfg.bus[0].sections.append(makeTx(0x200));
    cfg.bus[0].sections.append(makeTx(0x300));

    const auto txIds = [](const MappingResult &mr) {
        QList<quint32> ids;
        for (const CanMessageConfig &m : mr.tables.messages)
            if (m.flags & MSGFLAG_TRANSMIT)
                ids.append(m.can_id);
        return ids;
    };

    CHECK(txIds(mapToDevice(cfg)) == (QList<quint32>{0x100, 0x200, 0x300}));

    // Move the first section (0x100) to the bottom, as Move Down would.
    cfg.bus[0].sections.move(0, 2);
    CHECK(txIds(mapToDevice(cfg)) == (QList<quint32>{0x200, 0x300, 0x100}));
}

static void testMessageRelay()
{
    // A Message Relay (v11) maps to a RelayConfig, reconstructs to a
    // MessageRelay section, and survives a JSON round-trip.
    Configuration cfg;
    cfg.bus[1].enabled = true; // relay lives on CAN 2 (busIdx 1)

    CommsSection relay;
    relay.name = QStringLiteral("Relay 0x18F");
    relay.device = SectionDevice::MessageRelay;
    relay.extended = true;
    relay.baseAddress = 0x18FF0000;
    relay.relayBitmask = 0x1FFF0000;
    relay.relayInvert = true;
    relay.routeBusMask = (1 << 0) | (1 << 2); // CAN 1 + CAN 3 (source CAN 2 excluded)
    cfg.bus[1].sections.append(relay);

    // ---- map to device ----
    const MappingResult mr = mapToDevice(cfg);
    CHECK(mr.ok());
    CHECK(mr.tables.messages.isEmpty()); // a relay is NOT a message
    CHECK(mr.tables.relays.size() == 1);
    if (mr.tables.relays.size() == 1) {
        const RelayConfig &rl = mr.tables.relays[0];
        CHECK(rl.address == 0x18FF0000);
        CHECK(rl.bitmask == 0x1FFF0000);
        CHECK(rl.src_bus == 2);
        CHECK(rl.forward_bus_mask == 0x5); // CAN 1 (bit0) + CAN 3 (bit2)
        CHECK(rl.flags & RELAYFLAG_ACTIVE);
        CHECK(rl.flags & RELAYFLAG_EXTENDED);
        CHECK(rl.flags & RELAYFLAG_INVERT);
    }

    // ---- reconstruct from device ----
    Configuration back;
    mapFromDevice(mr.tables, back);
    const auto &sec = back.bus[1].sections;
    CHECK(sec.size() == 1);
    if (sec.size() == 1) {
        CHECK(sec[0].isRelay());
        CHECK(sec[0].extended);
        CHECK(sec[0].baseAddress == 0x18FF0000);
        CHECK(sec[0].relayBitmask == 0x1FFF0000);
        CHECK(sec[0].relayInvert);
        CHECK(sec[0].routeBusMask == ((1 << 0) | (1 << 2)));
    }

    // ---- JSON round-trip ----
    const QJsonObject o = relay.toJson();
    const CommsSection r2 = CommsSection::fromJson(o, kCurrentSchemaVersion);
    CHECK(r2.device == SectionDevice::MessageRelay);
    CHECK(r2.extended);
    CHECK(r2.baseAddress == 0x18FF0000);
    CHECK(r2.relayBitmask == 0x1FFF0000);
    CHECK(r2.relayInvert);
    CHECK(r2.routeBusMask == ((1 << 0) | (1 << 2)));

    // ---- validation: a relay with no forward target is an error ----
    Configuration bad;
    bad.bus[0].enabled = true;
    CommsSection noTarget = relay;
    noTarget.extended = false;
    noTarget.baseAddress = 0x100;
    noTarget.relayBitmask = 0x7FF;
    noTarget.routeBusMask = 0; // nothing selected
    bad.bus[0].sections.append(noTarget);
    bool sawNoTargetError = false;
    for (const ValidationIssue &vi : validateConfiguration(bad))
        if (vi.severity == ValidationIssue::Error && vi.message.contains("forwards to no bus"))
            sawNoTargetError = true;
    CHECK(sawNoTargetError);

    // ---- report: a relay carrying a stray leftover channel row (e.g. a Receive
    // section re-typed to Relay) must treat that channel as dormant — protected
    // from cleanup but NOT counted as generated or used. ----
    Configuration stray;
    stray.bus[0].enabled = true;
    Channel leftover;
    leftover.name = QStringLiteral("StrayCh");
    leftover.userDefined = true;
    stray.catalog().addOrUpdateUserChannel(leftover);
    CommsSection relayWithRow;
    relayWithRow.name = QStringLiteral("Relay 0x201");
    relayWithRow.device = SectionDevice::MessageRelay;
    relayWithRow.baseAddress = 0x201;
    relayWithRow.relayBitmask = 0x7FF;
    relayWithRow.routeBusMask = (1 << 1);
    CommsChannelRow strayRow;
    strayRow.channelName = QStringLiteral("StrayCh");
    relayWithRow.rows.append(strayRow); // stale row a relay should ignore
    stray.bus[0].sections.append(relayWithRow);
    const ChannelUsage usage = analyzeChannelUsage(stray);
    CHECK(!usage.used.contains(QStringLiteral("StrayCh")));      // not generated/used
    CHECK(!usage.generators.contains(QStringLiteral("StrayCh"))); // device emits nothing
    CHECK(!usage.unused.contains(QStringLiteral("StrayCh")));     // dormant -> not cleanup-flagged
}

// Triggered transmit, host side: the .ct3 round trip, the device round trip,
// and the two refusals.
//
// The device round trip is the one with teeth. A section names its User
// Condition by the condition's OUTPUT CHANNEL; the wire carries an INDEX. So the
// document -> device -> document path has to survive two translations, and a
// SECOND, EARLIER condition sits in front of the one under test on purpose —
// with a single condition, a mapper that hard-wired index 0 would pass.
static void testTriggeredTransmit()
{
    Configuration cfg;
    cfg.bus[0].enabled = true;

    // The channels the conditions read and write.
    for (const char *name : {"Oil Pressure", "Decoy Flag", "Send Now"}) {
        Channel ch;
        ch.name = QString::fromLatin1(name);
        ch.userDefined = true;
        cfg.catalog().addOrUpdateUserChannel(ch);
    }

    // Condition 1 (index 0 on the device) — the decoy.
    ConditionRow decoy;
    decoy.setTerms[0].aChannel = QStringLiteral("Oil Pressure");
    decoy.setTerms[0].op = COND_OP_LT;
    decoy.setTerms[0].bConst = 10.0;
    giveInverseReset(decoy);
    decoy.outputChannel = QStringLiteral("Decoy Flag");
    cfg.conditionRows.append(decoy);

    // Condition 2 (index 1) — the one the message is triggered on.
    ConditionRow trigger;
    trigger.setTerms[0].aChannel = QStringLiteral("Oil Pressure");
    trigger.setTerms[0].op = COND_OP_GT;
    trigger.setTerms[0].bConst = 90.0;
    giveInverseReset(trigger);
    trigger.outputChannel = QStringLiteral("Send Now");
    cfg.conditionRows.append(trigger);

    CommsSection tx;
    tx.name = QStringLiteral("Alarm");
    tx.device = SectionDevice::TransmitMessage;
    tx.baseAddress = 0x420;
    tx.messageLengthBytes = 8;
    tx.transmitRateHz = 1;
    tx.cyclic = false;
    tx.transmitCondition = QStringLiteral("Send Now");
    cfg.bus[0].sections.append(tx);

    // ---- The file ----
    QString error;
    QTemporaryFile f;
    CHECK(f.open());
    const QString path = f.fileName();
    f.close();
    CHECK(cfg.saveToFile(path, &error));
    Configuration loaded;
    CHECK(loaded.loadFromFile(path, &error));
    CHECK(loaded.bus[0].sections.size() == 1);
    if (!loaded.bus[0].sections.isEmpty()) {
        const CommsSection &s = loaded.bus[0].sections[0];
        CHECK(!s.cyclic);
        CHECK(s.transmitCondition == QStringLiteral("Send Now"));
    }

    // ---- The device ----
    const MappingResult mr = mapToDevice(cfg);
    CHECK(mr.ok());
    CHECK(mr.tables.conditions.size() == 2);
    CHECK(mr.tables.messages.size() == 1);
    if (!mr.tables.messages.isEmpty()) {
        const CanMessageConfig &m = mr.tables.messages[0];
        CHECK(m.tx_trigger_flags == TXTRIG_ENABLED);
        // The SECOND condition, not the first — the decoy is what makes this
        // assertion mean something.
        CHECK(m.tx_trigger_cond == 1);
        // And the byte beside them holds no password slot: this message carries
        // no marking, so there is nothing for one to point at. It is no longer a
        // RETIRED byte - store v16 made it password_slot - so "scrubbed to zero"
        // became "zero because this message is unmarked".
        CHECK(m.password_slot == 0);
    }

    Configuration back;
    mapFromDevice(mr.tables, back);
    CHECK(back.bus[0].sections.size() == 1);
    if (!back.bus[0].sections.isEmpty()) {
        const CommsSection &s = back.bus[0].sections[0];
        // Triggered used to be destroyed by every Get — forced back to Cyclic
        // because it reached the device nowhere. It survives now.
        CHECK(!s.cyclic);
        CHECK(s.transmitCondition == QStringLiteral("Send Now"));
    }

    // ---- A Cyclic message carries no trigger, and says so with the sentinel
    // rather than a bare zero: 0 is a perfectly good condition index. ----
    {
        Configuration plain;
        cfg.copyContentTo(plain);
        plain.bus[0].sections[0].cyclic = true;
        const MappingResult pr = mapToDevice(plain);
        CHECK(pr.ok());
        if (!pr.tables.messages.isEmpty()) {
            CHECK(pr.tables.messages[0].tx_trigger_flags == 0);
            CHECK(pr.tables.messages[0].tx_trigger_cond == TX_TRIGGER_COND_NONE);
        }
    }

    // ---- Both refusals. A message set to speak only on a condition must never
    // silently become one that never stops, so each of these is an ERROR that
    // blocks the Send rather than a fallback to cyclic. ----
    {
        Configuration noneNamed;
        cfg.copyContentTo(noneNamed);
        noneNamed.bus[0].sections[0].transmitCondition.clear();
        CHECK(!mapToDevice(noneNamed).ok());
        bool flagged = false;
        for (const ValidationIssue &v : validateConfiguration(noneNamed))
            if (v.severity == ValidationIssue::Error && v.message.contains(QStringLiteral("no User Condition")))
                flagged = true;
        CHECK(flagged);
    }
    {
        Configuration dangling;
        cfg.copyContentTo(dangling);
        dangling.bus[0].sections[0].transmitCondition = QStringLiteral("Gone Away");
        CHECK(!mapToDevice(dangling).ok());
        bool flagged = false;
        for (const ValidationIssue &v : validateConfiguration(dangling))
            if (v.severity == ValidationIssue::Error && v.message.contains(QStringLiteral("Gone Away")))
                flagged = true;
        CHECK(flagged);
    }

    // ---- Renaming the condition's output channel repoints the message. This
    // is the whole reason the binding is a channel name and not a row index. ----
    {
        Configuration renamed;
        cfg.copyContentTo(renamed);
        renamed.renameChannelReferences(QStringLiteral("Send Now"),
                                        QStringLiteral("Fire When Ready"));
        CHECK(renamed.bus[0].sections[0].transmitCondition
              == QStringLiteral("Fire When Ready"));
        CHECK(renamed.conditionRows[1].outputChannel == QStringLiteral("Fire When Ready"));
        CHECK(mapToDevice(renamed).ok());
    }
}

// Every User Condition's output channel is Boolean, including in documents
// written before that was true, and including after a Get.
//
// The Get half is the one that used to fail in a way nobody would notice.
// Boolean and u8 are the same eight bits on the wire, so the type cannot be
// recovered from the signal record — it is recovered from the CONDITION TABLE,
// which is unambiguous evidence that the channel is a condition output.
static void testConditionOutputsAreBoolean()
{
    Configuration cfg;
    cfg.bus[0].enabled = true;

    // A channel typed the way a pre-existing document would have it: float, with
    // the wide default range, and decimals it has no business having.
    Channel wrong;
    wrong.name = QStringLiteral("Over Temp");
    wrong.userDefined = true;
    wrong.dataType = QStringLiteral("float");
    wrong.minValue = -1000.0;
    wrong.maxValue = 1000.0;
    wrong.decimalPlaces = 2;
    cfg.catalog().addOrUpdateUserChannel(wrong);

    Channel src;
    src.name = QStringLiteral("Coolant");
    src.userDefined = true;
    cfg.catalog().addOrUpdateUserChannel(src);

    ConditionRow c;
    c.setTerms[0].aChannel = QStringLiteral("Coolant");
    c.setTerms[0].op = COND_OP_GT;
    c.setTerms[0].bConst = 105.0;
    giveInverseReset(c);
    c.outputChannel = QStringLiteral("Over Temp");
    cfg.conditionRows.append(c);

    const auto isBoolean = [](const Configuration &doc, const char *name) {
        const Channel ch = doc.catalog().findByName(QString::fromLatin1(name));
        return ch.isValid() && ch.dataType == QLatin1String("boolean")
               && ch.minValue == 0.0 && ch.maxValue == 1.0 && ch.decimalPlaces == 0;
    };

    // Directly.
    CHECK(cfg.forceConditionOutputsBoolean() == 1);
    CHECK(isBoolean(cfg, "Over Temp"));
    // Idempotent: a second call changes nothing.
    CHECK(cfg.forceConditionOutputsBoolean() == 0);
    // And it leaves other channels alone.
    CHECK(cfg.catalog().findByName(QStringLiteral("Coolant")).dataType != QLatin1String("boolean"));

    // On load, for a file that stored the wrong type.
    {
        Configuration stale;
        stale.bus[0].enabled = true;
        stale.catalog().addOrUpdateUserChannel(wrong);
        stale.catalog().addOrUpdateUserChannel(src);
        stale.conditionRows.append(c);
        QString error;
        QTemporaryFile f;
        CHECK(f.open());
        const QString path = f.fileName();
        f.close();
        // Saved without coercion, so the file genuinely holds "float".
        CHECK(stale.saveToFile(path, &error));
        Configuration loaded;
        CHECK(loaded.loadFromFile(path, &error));
        CHECK(isBoolean(loaded, "Over Temp"));
    }

    // Through the device. The slot goes out typed, and comes back boolean —
    // which it could not do from the wire alone.
    {
        const MappingResult mr = mapToDevice(cfg);
        CHECK(mr.ok());
        CHECK(mr.tables.conditions.size() == 1);
        if (!mr.tables.conditions.isEmpty()) {
            const int dest = mr.tables.conditions[0].dest_signal_idx;
            CHECK(dest < mr.tables.signalConfigs.size());
            // Conditions used to leave this at 0, the "untyped" marker, which
            // is what made a condition output come home with no type at all.
            CHECK(sigValueType(mr.tables.signalConfigs[dest]) == SIGNAL_TYPE_UINT8);
        }
        Configuration back;
        mapFromDevice(mr.tables, back);
        CHECK(back.conditionRows.size() == 1);
        CHECK(isBoolean(back, "Over Temp"));
    }
}

// A Transmit CRC8 section is a transmit message that stamps a checksum, and it
// must survive both round trips whole: the .ct3 (the schema-16 recipe keys) and
// the device (one Crc8Config bound to its message record by index). The recipe
// used here is deliberately fully loaded — J1850 parameters, both reflections,
// one element of each kind — so a field this test does not check is a field the
// section does not carry. A plain transmit message sits AHEAD of the stamped
// one on purpose: msg_idx must be the stamped message's own record index (1),
// and with a single message a mapper that hard-wired zero would still pass.
// Every configuration in the field is migrated by inverting its one expression
// into a Reset, so the inversion has to be EXACTLY right: the migrated Reset
// must be true precisely when the Set is false, for every shape of expression
// a pre-modes file could contain. "De Morgan says so" is a proof about algebra,
// not about this code.
//
// So this evaluates both expressions against every combination that matters —
// all 6 operators in each of up to 3 comparison slots, both joiners in each of
// up to 2 gaps, and a spread of operand values chosen to straddle every
// boundary — and asserts the two never agree. 6^3 x 2^2 x 5^3 term-value
// combinations for the three-term case alone.
//
// The evaluator here is deliberately written OUT OF THE FIRMWARE'S SOURCE
// rather than calling it: if both sides shared an implementation, a fold that
// bracketed right-to-left would satisfy the test while disagreeing with the
// device. This mirrors engine_core.c's foldConditionExpr by hand, including
// the epsilon on equality, and the firmware-link test is what pins the device
// to the same shape.
static bool evalTermHere(const ct::ConditionTermRow &t, double a)
{
    const double b = t.bConst;
    switch (t.op) {
    case int(ct::COND_OP_EQ):  return std::fabs(a - b) < 0.0001;
    case int(ct::COND_OP_NEQ): return std::fabs(a - b) >= 0.0001;
    case int(ct::COND_OP_LT):  return a < b;
    case int(ct::COND_OP_LTE): return a <= b;
    case int(ct::COND_OP_GT):  return a > b;
    case int(ct::COND_OP_GTE): return a >= b;
    }
    return false;
}

static bool evalExprHere(const QList<ct::ConditionTermRow> &terms, const QList<int> &joiners,
                         const QList<double> &values)
{
    bool met = evalTermHere(terms[0], values[0]);
    for (int i = 1; i < terms.size(); ++i) {
        const bool rhs = evalTermHere(terms[i], values[i]);
        const bool isOr = joiners.value(i - 1, int(ct::COND_JOIN_AND)) == int(ct::COND_JOIN_OR);
        met = isOr ? (met || rhs) : (met && rhs);
    }
    return met;
}


static void testMigratedResetIsTheExactInverse()
{
    const QList<int> ops = {int(ct::COND_OP_EQ),  int(ct::COND_OP_NEQ), int(ct::COND_OP_LT),
                            int(ct::COND_OP_LTE), int(ct::COND_OP_GT),  int(ct::COND_OP_GTE)};
    const QList<int> joins = {int(ct::COND_JOIN_AND), int(ct::COND_JOIN_OR)};
    // Straddling the constant on both sides, exactly on it, and well clear —
    // the equality epsilon and the four inequalities all change answer here.
    const QList<double> values = {-1.0, 9.9999, 10.0, 10.0001, 42.0};
    const double kConst = 10.0;

    int checked = 0;
    // One, two and three comparisons: the fold has a different shape at each
    // length, and the two-gap case is the only one where the bracketing of the
    // accumulated left side can be got wrong.
    for (int n = 1; n <= COND_MAX_TERMS; ++n) {
        QList<int> opIdx(n, 0);
        while (true) {
            QList<int> joinIdx(qMax(0, n - 1), 0);
            while (true) {
                QList<ct::ConditionTermRow> setTerms;
                QList<int> setJoiners;
                for (int i = 0; i < n; ++i) {
                    ct::ConditionTermRow t;
                    t.aChannel = QStringLiteral("A%1").arg(i);
                    t.op = ops[opIdx[i]];
                    t.bIsChannel = false;
                    t.bConst = kConst;
                    setTerms.append(t);
                }
                for (int g = 0; g < n - 1; ++g)
                    setJoiners.append(joins[joinIdx[g]]);

                QList<ct::ConditionTermRow> resetTerms;
                QList<int> resetJoiners;
                CHECK(ct::invertConditionExpr(setTerms, setJoiners, &resetTerms, &resetJoiners));
                CHECK(resetTerms.size() == setTerms.size());
                CHECK(resetJoiners.size() == setJoiners.size());

                // Every combination of operand values across the n slots.
                QList<int> valIdx(n, 0);
                while (true) {
                    QList<double> vals;
                    for (int i = 0; i < n; ++i)
                        vals.append(values[valIdx[i]]);
                    const bool s = evalExprHere(setTerms, setJoiners, vals);
                    const bool inv = evalExprHere(resetTerms, resetJoiners, vals);
                    // THE assertion: never both, never neither.
                    CHECK(s != inv);
                    ++checked;
                    int k = n - 1;
                    for (; k >= 0; --k) {
                        if (++valIdx[k] < values.size())
                            break;
                        valIdx[k] = 0;
                    }
                    if (k < 0)
                        break;
                }

                int g = n - 2;
                for (; g >= 0; --g) {
                    if (++joinIdx[g] < joins.size())
                        break;
                    joinIdx[g] = 0;
                }
                if (g < 0 || n < 2)
                    break;
            }
            int i = n - 1;
            for (; i >= 0; --i) {
                if (++opIdx[i] < ops.size())
                    break;
                opIdx[i] = 0;
            }
            if (i < 0)
                break;
        }
    }
    // A guard on the guard: a loop that fell through would pass every CHECK
    // above by never running one.
    CHECK(checked == 5 * 6 + 25 * 36 * 2 + 125 * 216 * 4);

    // Inverting twice is the identity, which is a different claim from the one
    // above and catches an operator whose negation is not its own inverse.
    for (int op : ops)
        CHECK(int(ct::condOpNegate(ct::condOpNegate(quint8(op)))) == op);

    // A message operator has no negation, so the migration REFUSES rather than
    // producing an expression that is quietly wrong. Unreachable for a real
    // pre-modes file — the operators did not exist then — but the refusal is
    // what makes that true by construction rather than by history.
    ct::ConditionTermRow msg;
    msg.op = int(ct::COND_OP_MSG_RX);
    msg.aMessageBus = 1;
    msg.aMessage = QStringLiteral("Engine Data");
    QList<ct::ConditionTermRow> outT;
    QList<int> outJ;
    CHECK(!ct::invertConditionExpr({msg}, {}, &outT, &outJ));
}

// CAN FD data phases above 2 Mbit/s are the CAN Triple 2.0's (its capacity
// report states them): Check Channels calls one an error on any other target,
// and a document keeps the rate through a save and a load.
static void testFastDataRates()
{
    DeviceCapacity cap20 = DeviceCapacity::builtIn();
    cap20.canFeatures = CAPACITY_CAN_FAST_DATA;
    cap20.reported = true;
    CHECK(cap20.fastData() && !DeviceCapacity::builtIn().fastData());
    const auto fastErrors = [](const Configuration &c) {
        int n = 0;
        for (const ValidationIssue &vi : validateConfiguration(c))
            if (vi.severity == ValidationIssue::Error
                && vi.message.contains(QStringLiteral("needs a CAN Triple 2.0"))
                && vi.message.contains(QStringLiteral("data rate")))
                ++n;
        return n;
    };
    for (const int rate : {1000, 2000, 4000, 5000, 8000}) {
        Configuration onX;
        onX.bus[0].enabled = true;
        onX.bus[0].rateKbps = 500;
        onX.bus[0].dataRateKbps = rate;
        CHECK(fastErrors(onX) == (rate > 2000 ? 1 : 0));
        Configuration on20;
        on20.setCapacity(cap20);
        on20.bus[0].enabled = true;
        on20.bus[0].rateKbps = 500;
        on20.bus[0].dataRateKbps = rate;
        CHECK(fastErrors(on20) == 0);
        QTemporaryFile file;
        file.setFileTemplate(QDir::tempPath() + QStringLiteral("/ct_fastdata_XXXXXX.ct3"));
        CHECK(file.open());
        const QString path = file.fileName();
        file.close();
        QString error;
        CHECK(on20.saveToFile(path, &error));
        Configuration back;
        CHECK(back.loadFromFile(path, &error));
        CHECK(back.bus[0].dataRateKbps == rate && back.capacity().fastData());
    }
    // A bus that is off, or classic, says nothing about its data rate.
    Configuration off;
    off.bus[1].rateKbps = 500;
    off.bus[1].dataRateKbps = 8000;
    CHECK(fastErrors(off) == 0);
}

// ---- A CAN Triple 2.0 keeps its names in a label store ---------------------

// What a CAN Triple 2.0 states since its names moved to the label store: 32
// bytes of every name, and its message, signal and relay records at the 2.0's
// sizes. test_firmware_v2 holds both to the 2.0 line's own headers.
static DeviceCapacity labelStoreTarget()
{
    DeviceCapacity cap = DeviceCapacity::builtIn();
    cap.labelBytes = LABEL_STORE_BYTES;
    cap.tables[int(DeviceTable::Messages)].itemSize = V2_MESSAGE_BYTES;
    cap.tables[int(DeviceTable::Signals)].itemSize = V2_SIGNAL_BYTES;
    cap.tables[int(DeviceTable::Relays)].itemSize = V2_RELAY_BYTES;
    cap.reported = true;
    cap.label = QStringLiteral("a CAN Triple 2.0");
    return cap;
}

// The bytes a record of the table `writeCmd` writes takes on a CAN Triple 2.0;
// 0 for a command that writes no table.
static int v2RecordBytes(quint8 writeCmd)
{
    switch (writeCmd) {
    case CMD_WRITE_MSG_CFG: return V2_MESSAGE_BYTES;
    case CMD_WRITE_SIG_CFG: return V2_SIGNAL_BYTES;
    case CMD_WRITE_RELAY_CFG: return V2_RELAY_BYTES;
    case CMD_WRITE_MATH_CFG: return int(sizeof(MathConfig));
    case CMD_WRITE_COND_CFG: return int(sizeof(ConditionConfig));
    case CMD_WRITE_COUNTER_CFG: return int(sizeof(CounterConfig));
    case CMD_WRITE_TIMER_CFG: return int(sizeof(TimerConfig));
    case CMD_WRITE_CONST_CFG: return int(sizeof(ConstantConfig));
    case CMD_WRITE_TABLE2X16_DEF: return int(sizeof(Table2x16Def));
    case CMD_WRITE_TABLE2X16_OUT: return int(sizeof(Table2x16Out));
    case CMD_WRITE_TABLE8X8_DEF: return int(sizeof(Table8x8Def));
    case CMD_WRITE_TABLE8X8_ROW: return int(sizeof(Table8x8GridRow));
    case CMD_WRITE_INTEG_CFG: return int(sizeof(IntegratorConfig));
    case CMD_WRITE_CRC8_CFG: return int(sizeof(Crc8Config));
    case CMD_WRITE_UDS_CFG: return int(sizeof(UdsConfig));
    case CMD_WRITE_TABLE_DEF: return int(sizeof(TableDef));
    case CMD_WRITE_TABLE_DATA: return int(sizeof(TableChunk));
    case CMD_WRITE_SCRIPT: return int(sizeof(ScriptChunk));
    case CMD_WRITE_MSG_OPTIONS: return int(sizeof(MessageOptionConfig));
    case CMD_WRITE_PID_CFG: return int(sizeof(PidConfig));
    default: return 0;
    }
}

// A CAN Triple 2.0 in miniature, for ConfigTransfer: its tables at the 2.0's
// record sizes and its label store, answering what a Send and a Get ask the way
// firmware/v2's serial_proto.c does. A write whose records are not the 2.0's
// size is ERR_INVALID_LEN, which is what a 1.x-sized record sent to a 2.0 gets;
// a read echoes its range, then the records, zeros past what is stored (every
// table's READ command is its WRITE plus one); READ_LABELS echoes its five bytes,
// then the names, an empty slot as zeros. Anything else is ACKed and forgotten.
// The unit itself held this conversation on the bench (firmware v2
// tools/hwtest/labels_hw_test.py, and a Send and Get through these classes);
// this keeps the Manager's half of it in every test run.
struct LabelStoreUnit {
    QHash<int, QByteArray> tables;         // by WRITE command: the records, back to back
    QByteArray names[LABEL_KIND_COUNT];    // by LABEL_KIND_*: the 32-byte slots, back to back
    int kinds = LABEL_KINDS_NAMES;         // the label kinds it knows (step 3b: all of them)
    int labelWrites = 0;
    int refuseSignalNamesAt = -1; // a READ_LABELS of channel names from here is refused
    // Its CRC8 record: the 1.x one's 40 bytes, or 26 from the 2.0's store v22
    // (PlanUnit sets it from its report).
    int crc8Bytes = int(sizeof(Crc8Config));
    // Its signal record: 32 bytes, or 36 from the 2.0's store v24, the
    // compound identifier's upper halves at its end (PlanUnit, from its report).
    int signalBytes = V2_SIGNAL_BYTES;
    int recordBytes(quint8 writeCmd) const
    {
        return writeCmd == CMD_WRITE_CRC8_CFG  ? crc8Bytes
               : writeCmd == CMD_WRITE_SIG_CFG ? signalBytes
                                               : v2RecordBytes(writeCmd);
    }

    FakeDeviceLink::Reply answer(quint8 cmd, const QByteArray &p)
    {
        using Reply = FakeDeviceLink::Reply;
        const auto u16 = [&p](int at) { return int(quint8(p[at])) | int(quint8(p[at + 1])) << 8; };
        const auto put = [](QByteArray &dst, int at, const QByteArray &bytes) {
            if (dst.size() < at + bytes.size())
                dst.append(at + int(bytes.size()) - int(dst.size()), '\0');
            dst.replace(at, bytes.size(), bytes);
        };
        const auto take = [](const QByteArray &src, int at, int bytes) {
            QByteArray out = src.mid(at, bytes);
            out.append(bytes - int(out.size()), '\0');
            return out;
        };
        if (cmd == CMD_CLEAR_CONFIG) {
            tables.clear();
            for (QByteArray &n : names)
                n.clear();
            return Reply::ack();
        }
        if (cmd == CMD_WRITE_LABELS || cmd == CMD_READ_LABELS) {
            if (p.size() < 5)
                return Reply::nack(ERR_INVALID_LEN);
            const int kind = quint8(p[0]), count = u16(3);
            const int at = u16(1) * LABEL_STORE_BYTES, bytes = count * LABEL_STORE_BYTES;
            if (kind >= kinds || count == 0)
                return Reply::nack(ERR_OUT_OF_BOUNDS);
            if (cmd == CMD_READ_LABELS && kind == LABEL_KIND_SIGNAL && u16(1) == refuseSignalNamesAt)
                return Reply::nack(ERR_FLASH_WRITE);
            if (cmd == CMD_READ_LABELS)
                return p.size() == 5 ? Reply::ack(p + take(names[kind], at, bytes))
                                     : Reply::nack(ERR_INVALID_LEN);
            if (p.size() != 5 + bytes)
                return Reply::nack(ERR_INVALID_LEN);
            put(names[kind], at, p.mid(5));
            ++labelWrites;
            return Reply::ack();
        }
        if (const int size = recordBytes(cmd)) {
            if (p.size() < 4 || p.size() != 4 + u16(2) * size)
                return Reply::nack(ERR_INVALID_LEN);
            put(tables[cmd], u16(0) * size, p.mid(4));
            return Reply::ack();
        }
        if (const int size = recordBytes(quint8(cmd - 1))) {
            if (p.size() != 4)
                return Reply::nack(ERR_INVALID_LEN);
            return Reply::ack(p + take(tables.value(cmd - 1), u16(0) * size, u16(2) * size));
        }
        return Reply::ack();
    }
};

// The label-store unit with the stored project beside it, staged the way the
// 2.0 stages it (firmware/v2 protocol.h, "The stored project"): a CLEAR opens a
// Send and its copy; writes land only there, each byte erased (0xFF) or already
// that byte; reads answer from it while the Send is open and from the running
// copy otherwise, 0xFF where nothing was written; the SAVE makes the Send's copy
// the running one, so a Send that wrote none leaves the unit with none. The
// tables and names stay LabelStoreUnit's, written in place: what is modelled
// here is the project's own staging. firmware/v2 tools/hwtest/project_hw_test.py
// holds the unit itself to the same rules.
struct ProjectUnit : LabelStoreUnit {
    QByteArray staged, live; // each up to the last byte written; 0xFF beyond
    bool sendOpen = false;
    int projectWrites = 0;
    int refuseProjectReadAt = -1;  // a CMD_READ_PROJECT at this offset is refused
    int refuseProjectWriteAt = -1; // a CMD_WRITE_PROJECT at this offset is refused
    int lieAt = -1;                // a read covering this offset answers that byte flipped

    FakeDeviceLink::Reply answer(quint8 cmd, const QByteArray &p)
    {
        using Reply = FakeDeviceLink::Reply;
        if (cmd == CMD_CLEAR_CONFIG) {
            sendOpen = true;
            staged.clear();
        } else if (cmd == CMD_SAVE_TO_FLASH) {
            if (sendOpen) {
                live = staged;
                staged.clear();
                sendOpen = false;
            }
        } else if (cmd == CMD_WRITE_PROJECT) {
            if (p.size() <= 4)
                return Reply::nack(ERR_INVALID_LEN);
            const qint64 at = qFromLittleEndian<quint32>(p.constData());
            const int n = int(p.size()) - 4;
            if (at + n > PROJECT_BYTES)
                return Reply::nack(ERR_OUT_OF_BOUNDS);
            if (!sendOpen || at == refuseProjectWriteAt)
                return Reply::nack(ERR_FLASH_WRITE);
            if (staged.size() < at + n)
                staged.append(int(at + n - staged.size()), '\xFF');
            for (int i = 0; i < n; ++i) {
                const char have = staged[int(at) + i];
                if (have != p[4 + i] && have != '\xFF')
                    return Reply::nack(ERR_FLASH_WRITE);
            }
            staged.replace(int(at), n, p.mid(4));
            ++projectWrites;
            return Reply::ack();
        } else if (cmd == CMD_READ_PROJECT) {
            if (p.size() != 6)
                return Reply::nack(ERR_INVALID_LEN);
            const qint64 at = qFromLittleEndian<quint32>(p.constData());
            const int n = qFromLittleEndian<quint16>(p.constData() + 4);
            if (n == 0 || n > PROJECT_READ_MAX || at + n > PROJECT_BYTES)
                return Reply::nack(ERR_OUT_OF_BOUNDS);
            if (at == refuseProjectReadAt)
                return Reply::nack(ERR_FLASH_WRITE);
            QByteArray out = (sendOpen ? staged : live).mid(int(at), n);
            out.append(n - int(out.size()), '\xFF');
            if (lieAt >= at && lieAt < at + n)
                out[int(lieAt - at)] = char(out[int(lieAt - at)] ^ 0x01);
            return Reply::ack(p + out);
        }
        return LabelStoreUnit::answer(cmd, p);
    }
};

// Runs a transfer to its end: true when it finished well. A Get's tables land
// in *tables. A transfer that never finishes fails rather than hangs.
// ---- A CAN Triple 2.0 that takes a plan (phase 4) --------------------------

// What a CAN Triple 2.0 states from phase 4 on: the label store's records, the
// 2.0's store version, and its report's plan block — the ceilings a Send may
// declare and what a plan costs. The rooms are the 2.0's own; the slices are a
// short stand-in with every kind of measure in it (test_plan_v2 holds the
// Manager's arithmetic to the unit's real ones).
static DeviceCapacity planTarget()
{
    DeviceCapacity cap = labelStoreTarget();
    cap.storeVersion = EXPECTED_STORE_VERSION_2;
    cap.label = QStringLiteral("a CAN Triple 2.0 that takes a plan");
    // And its CRC8, store v22: the 2.0's elements, and rules of up to 70 in
    // records of 8, 26 bytes each.
    cap.crc8Features = CAPACITY_CRC8_WHOLE_ID | CAPACITY_CRC8_DATA_RUNS | CAPACITY_CRC8_LONG_RULES;
    cap.tables[int(DeviceTable::Crc8)].itemSize = V2_CRC8_BYTES + V2_CRC8_VALUES_BYTES;
    // And its UDS requests, store v23: the sixteenth table (builtIn(), the 1.x
    // layout this starts from, has fifteen), 32 records of 82 bytes. The
    // declaration below counts the ceiling's entries, which the unit holds to
    // its table count.
    cap.canFeatures |= CAPACITY_CAN_UDS_REQUESTS;
    cap.tables.resize(int(DeviceTable::Uds) + 1);
    cap.tables[int(DeviceTable::Uds)] = TableCapacity{32, int(sizeof(UdsConfig))};
    // And from store v24 (2.0.6) its compound identifiers are 32 bits, the
    // signal record ending with their upper halves: every 2.0 Send and Get of
    // these tests carries them.
    cap.canFeatures |= CAPACITY_CAN_SELECTOR_32;
    cap.tables[int(DeviceTable::Signals)].itemSize = V2_SIGNAL_BYTES + V2_SIGNAL_HIGH_BYTES;
    PlanBudget &p = cap.plan;
    p.flags = CAPACITY_PLAN_STAGE;
    p.headerBytes = 512;
    p.flashBytes = 229296;
    p.arenaBytes = 65536;
    p.labelRegionBytes = 786432;
    p.labelAlign = 4096;
    p.refBytes = 2;
    p.ceiling = {SIG_MSG_MAX, 65534, 4095, 4095, 4095, 4095, 4095, 4095,
                 4095, 4095, 4095, 4095 * TABLE_8X8_SITES, 4095, MAX_SCRIPT_CHUNKS, 0xFFFE,
                 4095};
    p.measureCount = ARENA_MEASURE_COUNT;
    p.stageTables = {6, 8, 10, 2, 4, 3};
    using S = PlanBudget::Slice;
    p.slices = {S{ARENA_MEASURE_CHANNEL, 4, 8},       S{ARENA_MEASURE_MESSAGE, 4, 16},
                S{ARENA_MEASURE_MESSAGE_BIT, 4, 8},   S{ARENA_MEASURE_MESSAGE_WORD, 4, 8},
                S{ARENA_MEASURE_CONDITION, 4, 24},    S{ARENA_MEASURE_COUNTER, 4, 8},
                S{ARENA_MEASURE_INTEGRATOR, 4, 4},    S{ARENA_MEASURE_STAGE_ROW_BIT, 4, 12},
                S{ARENA_MEASURE_CHANNEL_END, 2, 2},   S{ARENA_MEASURE_CONDITION, 2, 2},
                S{ARENA_MEASURE_CHANNEL_BIT, 1, 1},   S{ARENA_MEASURE_TIMER, 1, 3}};
    return cap;
}

// The table a record command writes (its READ is the command plus one); -1 for
// a command that writes no table.
static int tableOfWrite(quint8 writeCmd)
{
    switch (writeCmd) {
    case CMD_WRITE_MSG_CFG: return int(DeviceTable::Messages);
    case CMD_WRITE_SIG_CFG: return int(DeviceTable::Signals);
    case CMD_WRITE_MATH_CFG: return int(DeviceTable::Math);
    case CMD_WRITE_COND_CFG: return int(DeviceTable::Conditions);
    case CMD_WRITE_COUNTER_CFG: return int(DeviceTable::Counters);
    case CMD_WRITE_TIMER_CFG: return int(DeviceTable::Timers);
    case CMD_WRITE_CONST_CFG: return int(DeviceTable::Constants);
    case CMD_WRITE_RELAY_CFG: return int(DeviceTable::Relays);
    case CMD_WRITE_TABLE2X16_DEF: return int(DeviceTable::Tables2x16Def);
    case CMD_WRITE_TABLE2X16_OUT: return int(DeviceTable::Tables2x16Out);
    case CMD_WRITE_TABLE8X8_DEF: return int(DeviceTable::Tables8x8Def);
    case CMD_WRITE_TABLE8X8_ROW: return int(DeviceTable::Tables8x8Row);
    case CMD_WRITE_INTEG_CFG: return int(DeviceTable::Integrators);
    case CMD_WRITE_SCRIPT: return int(DeviceTable::Script);
    case CMD_WRITE_CRC8_CFG: return int(DeviceTable::Crc8);
    case CMD_WRITE_UDS_CFG: return int(DeviceTable::Uds);
    case CMD_WRITE_TABLE_DEF: return int(DeviceTable::TableDefs);
    case CMD_WRITE_TABLE_DATA: return int(DeviceTable::TableData);
    case CMD_WRITE_MSG_OPTIONS: return int(DeviceTable::MsgOptions);
    case CMD_WRITE_PID_CFG: return int(DeviceTable::Pid);
    default: return -1;
    }
}

// The label-store unit as it takes a plan (firmware/v2, phase 4): CLEAR opens a
// Send on the default plan; CMD_STAGE_PLAN declares the Send's own, only before
// its first record, refused past a ceiling or past the unit's rooms by the
// report's own arithmetic; records and names are taken only inside the plan,
// and read only inside the running one; SAVE makes the Send's plan the running
// one; CMD_GET_USAGE answers each table's plan and how many records it holds.
struct PlanUnit : LabelStoreUnit {
    DeviceCapacity report = planTarget();
    QVector<int> running; // the running configuration's plan; empty: the default
    QVector<int> staged;  // the open Send's
    bool sendOpen = false;
    bool written = false; // a record of the open Send
    QList<QByteArray> plans; // every plan taken
    // Step 3b: the value names the open Send's plan declared, and the running
    // configuration's; the kinds its names have (the report's, at its SAVE).
    int stagedValueNames = 0, runningValueNames = 0;
    int stagedNotes = 0, runningNotes = 0; // Config Notes: the notes' slots declared
    int runningKinds = LABEL_KINDS_NAMES;

    QVector<int> defaults() const
    {
        QVector<int> d;
        for (const TableCapacity &t : report.tables)
            d.append(t.capacity);
        return d;
    }
    int room(int table) const
    {
        const QVector<int> &p = sendOpen ? staged : running;
        return (p.isEmpty() ? defaults() : p).value(table);
    }

    FakeDeviceLink::Reply answer(quint8 cmd, const QByteArray &p)
    {
        using Reply = FakeDeviceLink::Reply;
        const auto u16 = [&p](int at) { return int(quint8(p[at])) | int(quint8(p[at + 1])) << 8; };
        // The kinds it knows, as its report says (step 3b).
        kinds = report.keepsNotes()        ? LABEL_KIND_COUNT
                : report.keepsValueNames() ? LABEL_KIND_NOTE
                : report.keepsUnits()      ? LABEL_KIND_VALUE_NAME
                                           : LABEL_KINDS_NAMES;
        // Its CRC8 record, as its report says (store v22: 26 bytes).
        crc8Bytes = report.crc8LongRules() ? V2_CRC8_BYTES + V2_CRC8_VALUES_BYTES
                                           : int(sizeof(Crc8Config));
        // Its signal record (store v24: 36 bytes).
        signalBytes = V2_SIGNAL_BYTES + (report.selector32() ? V2_SIGNAL_HIGH_BYTES : 0);
        if (cmd == CMD_CLEAR_CONFIG) {
            sendOpen = true;
            written = false;
            staged = defaults();
            stagedValueNames = 0;
            stagedNotes = 0;
        } else if (cmd == CMD_STAGE_PLAN) {
            const int count = p.size() >= 2 ? quint8(p[1]) : -1;
            // Step 3b: the value names after the capacities, on a unit that
            // keeps them, and (Config Notes) the notes' slots after those.
            const int tail = report.keepsNotes() && p.size() == 2 + 2 * count + 4    ? 4
                             : report.keepsValueNames() && p.size() == 2 + 2 * count + 2 ? 2
                                                                                         : 0;
            if (count != int(report.tables.size()) || quint8(p[0]) != STAGE_PLAN_FORMAT
                || p.size() != 2 + 2 * count + tail)
                return Reply::nack(ERR_INVALID_LEN);
            if (!sendOpen || written)
                return Reply::nack(ERR_FLASH_WRITE);
            QVector<int> plan;
            for (int t = 0; t < count; ++t)
                plan.append(u16(2 + 2 * t));
            const int valueNames = tail ? u16(2 + 2 * count) : 0;
            const int notes = tail == 4 ? u16(2 + 2 * count + 2) : 0;
            if (notes > LABEL_NOTE_SLOTS_MAX)
                return Reply::nack(ERR_OUT_OF_BOUNDS);
            const PlanCostResult cost = report.planCost(plan, valueNames, notes);
            if (!cost.fits())
                return Reply::nack(cost.verdict);
            staged = plan;
            stagedValueNames = valueNames;
            stagedNotes = notes;
            plans.append(p);
            return Reply::ack();
        } else if (cmd == CMD_SAVE_TO_FLASH) {
            if (sendOpen) {
                running = staged;
                runningValueNames = stagedValueNames;
                runningNotes = stagedNotes;
                runningKinds = kinds;
                sendOpen = false;
            }
        } else if (cmd == CMD_GET_USAGE) {
            if (!p.isEmpty())
                return Reply::nack(ERR_INVALID_LEN);
            UsageReportHeader h{};
            h.format = USAGE_REPORT_FORMAT;
            h.table_count = quint8(report.tables.size());
            h.flags = USAGE_NAMES_KEPT;
            QByteArray out(reinterpret_cast<const char *>(&h), int(sizeof(h)));
            for (int t = 0; t < int(report.tables.size()); ++t) {
                quint8 write = 0;
                for (int c = 0; c < 256 && !write; ++c)
                    if (tableOfWrite(quint8(c)) == t)
                        write = quint8(c);
                UsageEntry e{};
                e.capacity = quint16(room(t));
                e.used = quint16(tables.value(write).size() / recordBytes(write));
                out.append(reinterpret_cast<const char *>(&e), int(sizeof(e)));
            }
            // Step 3b: the running configuration's names, kind by kind.
            UsageLabels labels{};
            labels.kinds = quint8(runningKinds);
            labels.kind_slots[LABEL_KIND_MESSAGE] = quint16(room(int(DeviceTable::Messages)));
            labels.kind_slots[LABEL_KIND_SIGNAL] = quint16(room(int(DeviceTable::Signals)));
            labels.kind_slots[LABEL_KIND_RELAY] = quint16(room(int(DeviceTable::Relays)));
            if (runningKinds > LABEL_KIND_UNIT)
                labels.kind_slots[LABEL_KIND_UNIT] = quint16(room(int(DeviceTable::Signals)));
            if (runningKinds > LABEL_KIND_VALUE_NAME)
                labels.kind_slots[LABEL_KIND_VALUE_NAME] = quint16(runningValueNames);
            if (runningKinds > LABEL_KIND_NOTE)
                labels.kind_slots[LABEL_KIND_NOTE] = quint16(runningNotes);
            out.append(reinterpret_cast<const char *>(&labels), int(sizeof(labels)));
            return Reply::ack(out);
        } else if (tableOfWrite(cmd) >= 0 && p.size() >= 4) {
            if (u16(0) + u16(2) > room(tableOfWrite(cmd)))
                return Reply::nack(ERR_OUT_OF_BOUNDS);
            written = true;
        } else if (tableOfWrite(quint8(cmd - 1)) >= 0 && p.size() >= 4) {
            if (u16(0) + u16(2) > room(tableOfWrite(quint8(cmd - 1))))
                return Reply::nack(ERR_OUT_OF_BOUNDS);
        } else if ((cmd == CMD_WRITE_LABELS || cmd == CMD_READ_LABELS) && p.size() >= 5) {
            static const int kTable[3] = {int(DeviceTable::Messages), int(DeviceTable::Signals),
                                          int(DeviceTable::Relays)};
            const int kind = quint8(p[0]);
            if (kind <= LABEL_KIND_RELAY && u16(1) + u16(3) > room(kTable[kind]))
                return Reply::nack(ERR_OUT_OF_BOUNDS);
            // Step 3b: a unit for each channel, and the value names the plan declared.
            if (kind == LABEL_KIND_UNIT && u16(1) + u16(3) > room(int(DeviceTable::Signals)))
                return Reply::nack(ERR_OUT_OF_BOUNDS);
            if (kind == LABEL_KIND_VALUE_NAME
                && u16(1) + u16(3) > (sendOpen ? stagedValueNames : runningValueNames))
                return Reply::nack(ERR_OUT_OF_BOUNDS);
            if (kind == LABEL_KIND_NOTE && u16(1) + u16(3) > (sendOpen ? stagedNotes : runningNotes))
                return Reply::nack(ERR_OUT_OF_BOUNDS);
        }
        return LabelStoreUnit::answer(cmd, p);
    }
};

static bool runLabelTransfer(ConfigTransfer *t, QString *error, DeviceTables *tables = nullptr)
{
    bool ok = false;
    error->clear();
    QEventLoop loop;
    QObject::connect(t, &ConfigTransfer::tablesReady, &loop, [tables](const DeviceTables &got) {
        if (tables)
            *tables = got;
    });
    QObject::connect(t, &ConfigTransfer::finished, &loop,
                     [&ok, error, &loop](bool success, const QString &why) {
                         ok = success;
                         *error = why;
                         loop.quit();
                     });
    QTimer::singleShot(20000, &loop, [&loop, error]() {
        *error = QStringLiteral("timed out");
        loop.quit();
    });
    loop.exec();
    return ok;
}

// Units and value names (phase 4, step 3b). A document's channel units and
// value names are mapped for every target; a CAN Triple 2.0 that keeps them is
// sent them (the units a slot per channel, the value names as many as the
// plan declares, right after its capacities) and verified, a Get reads them
// back over what GET_USAGE says the running configuration's names have and
// rebuilds the channels with their units, quantities and value names, the
// fingerprint the same both ways; a .ct3 keeps the value names; a unit that
// keeps neither is sent neither, and nothing is read that its names lack.
static void testUnitsAndValueNames()
{
    // Every unit the catalogue lists belongs to one quantity, so the quantity a
    // Get gives a channel from its unit is the one the channel was made with.
    for (const QString &q : ChannelCatalog::quantities())
        for (const QString &u : ChannelCatalog::unitsForQuantity(q))
            CHECK(u.isEmpty() || ChannelCatalog::quantityOfUnit(u) == q);
    CHECK(ChannelCatalog::quantityOfUnit(QStringLiteral("furlongs")) == QStringLiteral("Unitless")
          && ChannelCatalog::quantityOfUnit(QString()) == QStringLiteral("Unitless"));
    DeviceCapacity cap = planTarget();
    cap.labelFlags = LABEL_FLAG_UNITS | LABEL_FLAG_VALUE_NAMES;
    CHECK(cap.keepsUnits() && cap.keepsValueNames());
    const auto build = [](Configuration &c, const DeviceCapacity &target, bool named) {
        c.setCapacity(target);
        c.bus[0].enabled = true;
        CommsSection rx;
        rx.name = QStringLiteral("Transmission");
        rx.device = SectionDevice::ReceiveMessage;
        rx.baseAddress = 0x120;
        rx.messageLengthBytes = 8;
        rx.alignment = SectionAlignment::WordSwap;
        const char *names[3] = {"Gear", "Coolant", "Boost"};
        for (int i = 0; i < 3; ++i) {
            CommsChannelRow row;
            row.channelName = QString::fromLatin1(names[i]);
            row.startBit = 16 * i;
            row.bitLength = 16;
            rx.rows.append(row);
        }
        c.bus[0].sections.append(rx);
        Channel gear;
        gear.name = QStringLiteral("Gear");
        gear.dataType = QStringLiteral("u8");
        gear.minValue = 0;
        gear.maxValue = 255;
        if (named)
            gear.enumLabels = {{0, QStringLiteral("Park")}, {1, QStringLiteral("Reverse")},
                               {2, QStringLiteral("Neutral")}, {3, QStringLiteral("Drive")}};
        Channel coolant;
        coolant.name = QStringLiteral("Coolant");
        coolant.quantity = QStringLiteral("Temperature");
        coolant.unit = QStringLiteral("C");
        coolant.dataType = QStringLiteral("s16");
        Channel boost;
        boost.name = QStringLiteral("Boost");
        boost.quantity = QStringLiteral("Pressure and Stress");
        boost.unit = QStringLiteral("kPa");
        boost.dataType = QStringLiteral("u16");
        for (Channel *ch : {&gear, &coolant, &boost}) {
            ch->userDefined = true;
            c.catalog().addOrUpdateUserChannel(*ch);
        }
    };
    Configuration cfg;
    build(cfg, cap, true);
    const MappingResult mr = mapToDevice(cfg);
    for (const QString &e : mr.errors)
        std::printf("      map: %s\n", qPrintable(e));
    RT_REQUIRE(mr.ok());
    const int g = mr.channelToSignal.value(QStringLiteral("gear"), -1);
    const int c = mr.channelToSignal.value(QStringLiteral("coolant"), -1);
    const int b = mr.channelToSignal.value(QStringLiteral("boost"), -1);
    RT_REQUIRE(g >= 0 && c >= 0 && b >= 0);
    RT_REQUIRE(mr.tables.unitLabels.size() == mr.tables.signalConfigs.size());
    CHECK(mr.tables.unitLabels[c] == QByteArray("C") && mr.tables.unitLabels[b] == QByteArray("kPa")
          && mr.tables.unitLabels[g].isEmpty());
    RT_REQUIRE(mr.tables.valueNameLabels.size() == 4);
    int sig = -1;
    qint32 val = -1;
    QString name;
    CHECK(readValueNameSlot(mr.tables.valueNameLabels[0], &sig, &val, &name) && sig == g && val == 0
          && name == QStringLiteral("Park"));
    CHECK(readValueNameSlot(mr.tables.valueNameLabels[3], &sig, &val, &name) && sig == g && val == 3
          && name == QStringLiteral("Drive"));
    CHECK(mr.tables.valueNameLabels[0].size() == LABEL_STORE_BYTES);
    // A value name longer than a slot holds is clipped, whole characters kept.
    QString clipped;
    CHECK(readValueNameSlot(valueNameSlot(1, 7, QStringLiteral("Gear position not available yet")),
                            nullptr, nullptr, &clipped)
          && clipped.toUtf8().size() == VALUE_NAME_BYTES);
    // They take the room for names, on the last kind's run.
    const QVector<int> plan = planCapacities(tableCountsOf(mr.tables));
    CHECK(cap.planCost(plan, 4).labelBytes == cap.planCost(plan, 0).labelBytes + 4 * LABEL_STORE_BYTES);
    CHECK(valueNamesOf(mr.tables) == 4 && tablesExceeding(mr.tables, cap).isEmpty());

    // The Send: the plan declares them, the unit keeps them, the Verify reads them.
    PlanUnit unit;
    unit.report = cap;
    FakeDeviceLink link([&unit](quint8 cmd, const QByteArray &p) { return unit.answer(cmd, p); });
    QString error;
    const DeviceTables sent = tablesForUnit(mr.tables, cap);
    CHECK(runLabelTransfer(ConfigTransfer::send(&link, sent, /*verify=*/true, {}, /*saveToFlash=*/true),
                           &error));
    if (!error.isEmpty())
        std::printf("      send: %s\n", qPrintable(error));
    RT_REQUIRE(unit.plans.size() == 1);
    const QByteArray declared = unit.plans.first();
    CHECK(declared.size() == 2 + 2 * int(cap.tables.size()) + 2
          && quint8(declared[declared.size() - 2]) == 4 && quint8(declared[declared.size() - 1]) == 0);
    // A unit that keeps value names but not notes has the kinds before the notes.
    CHECK(unit.runningValueNames == 4 && unit.runningKinds == LABEL_KIND_NOTE);
    CHECK(unit.names[LABEL_KIND_UNIT].mid(c * LABEL_STORE_BYTES, 2) == QByteArray("C\0", 2)
          && unit.names[LABEL_KIND_UNIT].mid(b * LABEL_STORE_BYTES, 3) == QByteArray("kPa"));
    CHECK(unit.names[LABEL_KIND_VALUE_NAME] == mr.tables.valueNameLabels.join());

    // The Get: the five kinds, so the units and value names are read too.
    DeviceTables got;
    link.sent.clear();
    CHECK(runLabelTransfer(ConfigTransfer::get(&link, nullptr, cap), &error, &got));
    if (!error.isEmpty())
        std::printf("      get: %s\n", qPrintable(error));
    CHECK(got.unitLabels.value(c) == QByteArray("C") && got.unitLabels.value(b) == QByteArray("kPa"));
    CHECK(got.valueNameLabels == mr.tables.valueNameLabels);
    CHECK(ConfigTransfer::configurationFingerprint(sent) == ConfigTransfer::configurationFingerprint(got));
    Configuration back;
    mapFromDevice(got, back);
    const Channel bc = back.catalog().findByName(QStringLiteral("Coolant"));
    const Channel bb = back.catalog().findByName(QStringLiteral("Boost"));
    const Channel bg = back.catalog().findByName(QStringLiteral("Gear"));
    CHECK(bc.unit == QStringLiteral("C") && bc.quantity == QStringLiteral("Temperature"));
    CHECK(bb.unit == QStringLiteral("kPa") && bb.quantity == QStringLiteral("Pressure and Stress"));
    CHECK(bg.unit.isEmpty() && bg.enumLabels.size() == 4 && bg.enumLabels.value(2) == QStringLiteral("Neutral"));

    // A .ct3 keeps them; a document without any writes no key for them.
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("named.ct3"));
    CHECK(cfg.saveToFile(path, &error));
    Configuration loaded;
    CHECK(loaded.loadFromFile(path, &error));
    CHECK(loaded.catalog().findByName(QStringLiteral("Gear")).enumLabels
          == cfg.catalog().findByName(QStringLiteral("Gear")).enumLabels);
    Configuration plainDoc;
    build(plainDoc, cap, false);
    const QString plainPath = dir.filePath(QStringLiteral("plain.ct3"));
    CHECK(plainDoc.saveToFile(plainPath, &error));
    QFile plainFile(plainPath);
    CHECK(plainFile.open(QIODevice::ReadOnly)
          && !plainFile.readAll().contains(QByteArrayLiteral("valueNames")));

    // A unit that keeps the names alone: sent neither, no trailer on the plan,
    // and its Get reads nothing its names lack.
    const DeviceCapacity names = planTarget();
    PlanUnit older;
    older.report = names;
    FakeDeviceLink olderLink([&older](quint8 cmd, const QByteArray &p) { return older.answer(cmd, p); });
    CHECK(runLabelTransfer(ConfigTransfer::send(&olderLink, tablesForUnit(mr.tables, names),
                                                /*verify=*/true, {}, /*saveToFlash=*/true),
                           &error));
    RT_REQUIRE(older.plans.size() == 1);
    CHECK(older.plans.first().size() == 2 + 2 * int(names.tables.size()));
    CHECK(older.names[LABEL_KIND_UNIT].isEmpty() && older.names[LABEL_KIND_VALUE_NAME].isEmpty());
    DeviceTables olderGot;
    olderLink.sent.clear();
    CHECK(runLabelTransfer(ConfigTransfer::get(&olderLink, nullptr, names), &error, &olderGot));
    bool readKinds = false;
    for (const auto &s : olderLink.sent)
        readKinds = readKinds
                    || (s.first == CMD_READ_LABELS && !s.second.isEmpty() && quint8(s.second[0]) >= LABEL_KIND_UNIT);
    CHECK(!readKinds && olderGot.unitLabels.isEmpty() && olderGot.valueNameLabels.isEmpty());
}

// A User Condition's unused term slots name no channel on a CAN Triple 2.0 that
// takes a plan, so its engine makes no dependency reference for them: four in a
// condition of one comparison a side, each two bytes of the unit's working
// memory, and the condition run again whenever channel 0 changed. Every other
// target is sent the zeroed record it always has been.
static void testUnusedConditionSlots()
{
    const auto build = [](Configuration &cfg, const DeviceCapacity &target, ConditionMode mode) {
        cfg.setCapacity(target);
        cfg.bus[0].enabled = true;
        Channel src;
        src.name = QStringLiteral("Coolant");
        src.userDefined = true;
        cfg.catalog().addOrUpdateUserChannel(src);
        Channel out;
        out.name = QStringLiteral("Over Temp");
        out.userDefined = true;
        cfg.catalog().addOrUpdateUserChannel(out);
        ConditionRow c;
        c.mode = mode;
        c.setTerms[0].aChannel = QStringLiteral("Coolant");
        c.setTerms[0].op = COND_OP_GT;
        c.setTerms[0].bConst = 105.0;
        giveInverseReset(c);
        c.outputChannel = QStringLiteral("Over Temp");
        cfg.conditionRows.append(c);
    };
    {
        Configuration cfg;
        build(cfg, planTarget(), ConditionMode::SetReset);
        const MappingResult r = mapToDevice(cfg);
        RT_REQUIRE(r.ok() && r.tables.conditions.size() == 1);
        const ConditionConfig &cc = r.tables.conditions[0];
        CHECK(cc.set_count == 1 && cc.reset_count == 1);
        CHECK(cc.set_terms[0].input_a_signal_idx < r.tables.signalConfigs.size());
        CHECK(cc.reset_terms[0].input_a_signal_idx < r.tables.signalConfigs.size());
        for (int t = 1; t < COND_MAX_TERMS; ++t)
            CHECK(cc.set_terms[t].input_a_signal_idx == kConditionTermUnused
                  && cc.reset_terms[t].input_a_signal_idx == kConditionTermUnused);
        // Coolant on each side, and the output.
        CHECK(planReferences(r.tables) == 3);
    }
    {
        // A Momentary: its whole Reset side is unused.
        Configuration cfg;
        build(cfg, planTarget(), ConditionMode::Momentary);
        const MappingResult r = mapToDevice(cfg);
        RT_REQUIRE(r.ok() && r.tables.conditions.size() == 1);
        const ConditionConfig &cc = r.tables.conditions[0];
        CHECK(cc.reset_count == 0);
        for (int t = 0; t < COND_MAX_TERMS; ++t)
            CHECK(cc.reset_terms[t].input_a_signal_idx == kConditionTermUnused);
        CHECK(planReferences(r.tables) == 2);
    }
    {
        // A CAN Triple (this program's built-in numbers): zeroed, as always.
        Configuration cfg;
        build(cfg, DeviceCapacity::builtIn(), ConditionMode::SetReset);
        const MappingResult r = mapToDevice(cfg);
        RT_REQUIRE(r.ok() && r.tables.conditions.size() == 1);
        const ConditionConfig &cc = r.tables.conditions[0];
        for (int t = 1; t < COND_MAX_TERMS; ++t)
            CHECK(cc.set_terms[t].input_a_signal_idx == 0 && cc.reset_terms[t].input_a_signal_idx == 0);
    }
}

// Which documents take a connected CAN Triple 2.0's sizing on their own
// (adoptsUnitTarget): one born in this session, still on the built-in numbers,
// whose target nobody chose, and only for a unit that sizes by its memory.
static void testAdoptsUnitTarget()
{
    const DeviceCapacity unit = planTarget();
    const DeviceCapacity fixed = labelStoreTarget(); // a 2.0 before phase 4: fixed tables
    Configuration fresh;
    CHECK(adoptsUnitTarget(fresh, unit, false));
    CHECK(!adoptsUnitTarget(fresh, unit, true));    // its target was chosen
    CHECK(!adoptsUnitTarget(fresh, fixed, false));  // that unit has fixed tables
    CHECK(!adoptsUnitTarget(fresh, DeviceCapacity::builtIn(), false));
    Configuration sized;
    sized.setCapacity(unit);
    CHECK(!adoptsUnitTarget(sized, unit, false));   // it has a target already
    // A document from a file keeps the target it was saved with, the built-in
    // numbers included.
    QTemporaryDir dir;
    RT_REQUIRE(dir.isValid());
    Configuration saved;
    RT_REQUIRE(saved.saveToFile(dir.filePath(QStringLiteral("fixed.ct3"))));
    CHECK(!saved.capacity().reported && !adoptsUnitTarget(saved, unit, false));
    // Every table the built-in numbers hold, the unit's ceilings hold too.
    const DeviceCapacity builtIn = DeviceCapacity::builtIn();
    bool roomier = true;
    for (int t = 0; t < DEVICE_TABLE_COUNT; ++t)
        if (unit.limitOf(DeviceTable(t)) < builtIn.limitOf(DeviceTable(t)))
            roomier = false;
    CHECK(roomier);
}

// Transmit CRC8 rules of up to 70 elements on a CAN Triple 2.0 from its store
// v22 (long rules): the rule's record holds its fields, the whole count and the
// first 8 elements, and a continuation record each 8 more. Mapped, sent as the
// 2.0's 26-byte records and read back, the recipe comes home whole; a CAN
// Triple refuses it by name; a rule moves between the two record forms whole
// (tablesForUnit); and a sealed package says which form it writes.
static void testCrc8LongRules()
{
    const DeviceCapacity cap = planTarget();
    CHECK(cap.crc8LongRules() && cap.crc8MaxElements() == 70 && cap.crc8RecordElements() == 8);
    CHECK(!DeviceCapacity::builtIn().crc8LongRules()
          && DeviceCapacity::builtIn().crc8MaxElements() == 15);

    // A 64-byte CAN FD frame a byte at a time, its identifier first and three
    // literals after: 70 elements.
    CommsSection sec;
    sec.name = QStringLiteral("Long CRC");
    sec.device = SectionDevice::TransmitCrc8;
    sec.fd = true;
    sec.baseAddress = 0x18DAF110;
    sec.extended = true;
    sec.messageLengthBytes = 64;
    sec.transmitRateHz = 50;
    sec.crcChannel = QStringLiteral("Long CRC Value");
    sec.crcByteLocation = 63;
    sec.crcPolynomial = 0x2F;
    sec.crcInitValue = 0xFF;
    sec.crcFinalXor = 0xFF;
    for (int k = 3; k >= 0; --k)
        sec.crcElements.append({CommsSection::CrcElement::Id, k});
    for (int b = 0; b < 63; ++b)
        sec.crcElements.append({CommsSection::CrcElement::Data, b});
    for (int k = 1; k <= 3; ++k)
        sec.crcElements.append({CommsSection::CrcElement::Raw, 0x11 * k});
    RT_REQUIRE(sec.crcElements.size() == 70);
    const auto build = [](Configuration &c, const DeviceCapacity &target, const CommsSection &s) {
        c.bus[0].enabled = true;
        c.bus[0].rateKbps = 500;
        c.bus[0].dataRateKbps = 2000;
        c.setCapacity(target);
        c.bus[0].sections.append(s);
    };
    const auto errorsSaying = [](const Configuration &c, const QString &what) {
        int n = 0;
        for (const ValidationIssue &vi : validateConfiguration(c))
            if (vi.severity == ValidationIssue::Error && vi.message.contains(what))
                ++n;
        return n;
    };
    Configuration cfg;
    build(cfg, cap, sec);
    CHECK(errorsSaying(cfg, QStringLiteral("CRC element")) == 0);

    // The records: the rule's own, then eight continuations of 8, 8, ... 6.
    const MappingResult mr = mapToDevice(cfg);
    for (const QString &e : mr.errors)
        std::printf("      map: %s\n", qPrintable(e));
    RT_REQUIRE(mr.ok());
    RT_REQUIRE(mr.tables.crc8.size() == 9);
    const Crc8Config &head = mr.tables.crc8[0];
    CHECK((head.flags & CRC8FLAG_ACTIVE) && head.element_count == 70 && head.byte_location == 63
          && head.polynomial == 0x2F);
    CHECK(head.elem_type[0] == CRC8_ELEM_ID && head.elem_value[0] == 3
          && head.elem_type[4] == CRC8_ELEM_DATA && head.elem_value[4] == 0
          && head.elem_type[8] == 0 && head.elem_value[8] == 0); // nothing past the 8th
    bool continuations = true;
    for (int k = 1; k < 9; ++k) {
        const Crc8Config &more = mr.tables.crc8[k];
        continuations = continuations && more.flags == CRC8FLAG_CONTINUATION
                        && more.msg_idx == head.msg_idx && more.dest_signal_idx == 0
                        && more.element_count == (k < 8 ? 8 : 6);
    }
    CHECK(continuations);
    CHECK(mr.tables.crc8[1].elem_type[0] == CRC8_ELEM_DATA && mr.tables.crc8[1].elem_value[0] == 4);
    CHECK(mr.tables.crc8[8].elem_type[5] == CRC8_ELEM_RAW && mr.tables.crc8[8].elem_value[5] == 0x33);
    CHECK(tableCountsOf(mr.tables)[int(DeviceTable::Crc8)] == 9);

    // Sent as the 2.0's 26-byte records and read back: the recipe whole.
    PlanUnit unit;
    FakeDeviceLink link([&unit](quint8 c, const QByteArray &p) { return unit.answer(c, p); });
    QString error;
    const DeviceTables sent = tablesForUnit(mr.tables, cap);
    CHECK(runLabelTransfer(ConfigTransfer::send(&link, sent, /*verify=*/true, {},
                                                /*saveToFlash=*/true),
                           &error));
    if (!error.isEmpty())
        std::printf("      send: %s\n", qPrintable(error));
    CHECK(unit.tables.value(CMD_WRITE_CRC8_CFG).size() == 9 * 26);
    DeviceTables got;
    CHECK(runLabelTransfer(ConfigTransfer::get(&link, nullptr, cap), &error, &got));
    if (!error.isEmpty())
        std::printf("      get: %s\n", qPrintable(error));
    CHECK(got.crc8.size() >= 9
          && ConfigTransfer::configurationFingerprint(got)
                 == ConfigTransfer::configurationFingerprint(sent));
    Configuration back;
    mapFromDevice(got, back);
    const CommsSection *home = nullptr;
    for (const CommsSection &s : back.bus[0].sections)
        if (s.isCrc8())
            home = &s;
    RT_REQUIRE(home);
    bool same = home->crcElements.size() == sec.crcElements.size();
    for (int e = 0; same && e < sec.crcElements.size(); ++e)
        same = home->crcElements[e].type == sec.crcElements[e].type
               && home->crcElements[e].value == sec.crcElements[e].value;
    CHECK(same && home->crcByteLocation == 63);

    // A CAN Triple runs 15: the same recipe for one is an error by name, and
    // the mapper refuses it rather than cut it.
    Configuration old;
    build(old, DeviceCapacity::builtIn(), sec);
    CHECK(errorsSaying(old, QStringLiteral("70 CRC elements")) == 1);
    const MappingResult mrOld = mapToDevice(old);
    bool refused = false;
    for (const QString &e : mrOld.errors)
        refused = refused
                  || e.contains(QStringLiteral("a CRC recipe of 70 elements needs a CAN Triple 2.0"));
    CHECK(!mrOld.ok() && refused);
    // ...and a 2.0 with long rules refuses 71 the same way, without the CAN
    // Triple 2.0 advice it already is.
    CommsSection tooLong = sec;
    tooLong.crcElements.append({CommsSection::CrcElement::Raw, 0x44});
    Configuration over;
    build(over, cap, tooLong);
    CHECK(errorsSaying(over, QStringLiteral("71 CRC elements — a rule takes at most 70")) == 1);

    // Between the two record forms, whole: twelve elements are one record on a
    // 2.0 before long rules and two (8 + 4) on one with them.
    DeviceCapacity shortForm = labelStoreTarget();
    shortForm.crc8Features = CAPACITY_CRC8_WHOLE_ID | CAPACITY_CRC8_DATA_RUNS;
    CommsSection twelve = sec;
    twelve.crcElements = sec.crcElements.mid(0, 12);
    Configuration c12s, c12l;
    build(c12s, shortForm, twelve);
    build(c12l, cap, twelve);
    const MappingResult m12s = mapToDevice(c12s), m12l = mapToDevice(c12l);
    RT_REQUIRE(m12s.ok() && m12l.ok());
    RT_REQUIRE(m12s.tables.crc8.size() == 1 && m12l.tables.crc8.size() == 2);
    const auto sameRecord = [](const Crc8Config &a, const Crc8Config &b) {
        return std::memcmp(&a, &b, sizeof(Crc8Config)) == 0;
    };
    const DeviceTables up = tablesForUnit(m12s.tables, cap);
    const DeviceTables down = tablesForUnit(m12l.tables, shortForm);
    CHECK(up.crc8.size() == 2 && up.capacity.crc8LongRules()
          && sameRecord(up.crc8[0], m12l.tables.crc8[0])
          && sameRecord(up.crc8[1], m12l.tables.crc8[1]));
    CHECK(down.crc8.size() == 1 && !down.capacity.crc8LongRules()
          && sameRecord(down.crc8[0], m12s.tables.crc8[0]));

    // A sealed package says which form its CRC8 records are, and the verdict
    // holds it to the unit's; a package without CRC8 rules installs on either.
    SecurePackagePolicy policy;
    policy.key = QByteArray(kLicenseKeyBytes, '\x5A'); // a policy, for the verdict to read
    policy.tableCounts = tableCountsOf(mr.tables);
    policy.crc8Records8 = true;
    const SecurePackagePolicy reread = SecurePackagePolicy::fromJson(policy.toJson());
    CHECK(reread.crc8Records8 && !SecurePackagePolicy::fromJson(SecurePackagePolicy().toJson()).crc8Records8);
    DeviceMatchFacts facts;
    facts.licensed = true;
    facts.capacityKnown = true;
    facts.capacity = shortForm;
    CHECK(packageInstallVerdict(policy, facts).crc8FormMismatch);
    facts.capacity = cap;
    CHECK(!packageInstallVerdict(policy, facts).crc8FormMismatch);
    policy.crc8Records8 = false;
    CHECK(packageInstallVerdict(policy, facts).crc8FormMismatch);
    policy.tableCounts[int(DeviceTable::Crc8)] = 0;
    CHECK(!packageInstallVerdict(policy, facts).crc8FormMismatch);
}

// CONFIG NOTES: the document's notes (Configuration::comments) go to a CAN
// Triple 2.0 that keeps notes in its label store with the configuration, 32
// bytes a slot, declared in its plan, and a Get gives them back — every
// character, one split across two slots too. A unit that keeps none is sent
// none and declares none; more than 16 KB is cut on a character and warned of;
// and a sealed package carries none.
static void testConfigNotes()
{
    DeviceCapacity cap = planTarget();
    cap.labelFlags = LABEL_FLAG_UNITS | LABEL_FLAG_VALUE_NAMES | LABEL_FLAG_NOTES;
    CHECK(cap.keepsNotes());
    // Text with characters of two, three and four bytes, so slots end inside one.
    QString notes;
    for (int i = 0; notes.toUtf8().size() < 1000; ++i)
        notes += QStringLiteral("Line %1: déjà vu — 温度 \U0001F527\n").arg(i);
    const QByteArray utf8 = notes.toUtf8();
    const auto build = [&notes](Configuration &c, const DeviceCapacity &target) {
        c.setCapacity(target);
        c.bus[0].enabled = true;
        c.comments = notes;
    };
    Configuration cfg;
    build(cfg, cap);
    const MappingResult mr = mapToDevice(cfg);
    RT_REQUIRE(mr.ok());
    const int noteSlots = int((utf8.size() + LABEL_STORE_BYTES - 1) / LABEL_STORE_BYTES);
    CHECK(mr.tables.noteLabels.size() == noteSlots && notesSlotsOf(mr.tables) == noteSlots);
    bool padded = true;
    for (const QByteArray &s : mr.tables.noteLabels)
        padded = padded && s.size() == LABEL_STORE_BYTES;
    CHECK(padded && mr.tables.noteLabels.join().left(utf8.size()) == utf8);

    // Sent: the plan declares them after the value names, the slots go out.
    PlanUnit unit;
    unit.report = cap;
    FakeDeviceLink link([&unit](quint8 c, const QByteArray &p) { return unit.answer(c, p); });
    QString error;
    const DeviceTables sent = tablesForUnit(mr.tables, cap);
    CHECK(runLabelTransfer(ConfigTransfer::send(&link, sent, /*verify=*/true, {},
                                                /*saveToFlash=*/true),
                           &error));
    if (!error.isEmpty())
        std::printf("      send: %s\n", qPrintable(error));
    RT_REQUIRE(unit.plans.size() == 1);
    const QByteArray declared = unit.plans.first();
    CHECK(declared.size() == 2 + 2 * int(cap.tables.size()) + 4
          && (quint8(declared[declared.size() - 2]) | (quint8(declared[declared.size() - 1]) << 8))
                 == noteSlots);
    CHECK(unit.runningNotes == noteSlots && unit.runningKinds == LABEL_KIND_COUNT
          && unit.names[LABEL_KIND_NOTE].left(utf8.size()) == utf8);

    // Read back: the notes whole.
    DeviceTables got;
    CHECK(runLabelTransfer(ConfigTransfer::get(&link, nullptr, cap), &error, &got));
    if (!error.isEmpty())
        std::printf("      get: %s\n", qPrintable(error));
    CHECK(got.noteLabels.size() == noteSlots
          && ConfigTransfer::configurationFingerprint(got)
                 == ConfigTransfer::configurationFingerprint(sent));
    Configuration back;
    mapFromDevice(got, back);
    CHECK(back.comments == notes);
    // The fingerprint (the stored project's match) covers the notes where the
    // unit keeps them, and only there.
    DeviceTables edited = sent;
    edited.noteLabels.last()[0] = char(edited.noteLabels.last()[0] ^ 0x01);
    CHECK(ConfigTransfer::configurationFingerprint(edited)
          != ConfigTransfer::configurationFingerprint(sent));

    // A unit that keeps no notes: none written, none declared, the file keeps them.
    DeviceCapacity noNotes = cap;
    noNotes.labelFlags = LABEL_FLAG_UNITS | LABEL_FLAG_VALUE_NAMES;
    PlanUnit older;
    older.report = noNotes;
    FakeDeviceLink olderLink([&older](quint8 c, const QByteArray &p) { return older.answer(c, p); });
    CHECK(runLabelTransfer(ConfigTransfer::send(&olderLink, tablesForUnit(mr.tables, noNotes), true,
                                                {}, true),
                           &error));
    CHECK(older.plans.size() == 1 && older.plans.first().size() == 2 + 2 * int(cap.tables.size()) + 2
          && older.names[LABEL_KIND_NOTE].isEmpty());
    DeviceTables olderSent = tablesForUnit(mr.tables, noNotes), olderBare = olderSent;
    olderBare.noteLabels.clear();
    CHECK(!olderSent.noteLabels.isEmpty()
          && ConfigTransfer::configurationFingerprint(olderSent)
                 == ConfigTransfer::configurationFingerprint(olderBare));
    // No notes, no notes declared either, on a unit that keeps them.
    Configuration bare;
    bare.setCapacity(cap);
    bare.bus[0].enabled = true;
    const MappingResult mrBare = mapToDevice(bare);
    RT_REQUIRE(mrBare.ok() && mrBare.tables.noteLabels.isEmpty());
    PlanUnit plain;
    plain.report = cap;
    FakeDeviceLink plainLink([&plain](quint8 c, const QByteArray &p) { return plain.answer(c, p); });
    CHECK(runLabelTransfer(ConfigTransfer::send(&plainLink, tablesForUnit(mrBare.tables, cap), true,
                                                {}, true),
                           &error));
    CHECK(plain.plans.size() == 1 && plain.plans.first().size() == 2 + 2 * int(cap.tables.size()) + 2);

    // More than 16 KB: cut on a character's boundary, and warned of.
    Configuration big;
    big.setCapacity(cap);
    big.bus[0].enabled = true;
    big.comments = QString(16383, QLatin1Char('a')) + QStringLiteral("é and more");
    const MappingResult mrBig = mapToDevice(big);
    RT_REQUIRE(mrBig.ok());
    const QByteArray kept = mrBig.tables.noteLabels.join();
    CHECK(mrBig.tables.noteLabels.size() == LABEL_NOTE_SLOTS_MAX && kept.size() == 16384
          && kept.left(16383) == QByteArray(16383, 'a') && kept.at(16383) == '\0');
    const auto notesWarned = [](const Configuration &c) {
        bool warned = false;
        for (const ValidationIssue &vi : validateConfiguration(c))
            warned = warned || (vi.severity == ValidationIssue::Warning
                                && vi.location == QStringLiteral("Config Notes"));
        return warned;
    };
    CHECK(notesWarned(big));
    // On a target that keeps no notes, nothing is cut, so nothing is said.
    big.setCapacity(noNotes);
    CHECK(!notesWarned(big));
}

// A target that makes UDS requests: the plan target with the sixteenth table
// (32 records of 82 bytes, the 2.0's default) and the feature stated.
static DeviceCapacity udsTarget()
{
    DeviceCapacity cap = planTarget(); // which has the UDS table, store v23
    cap.label = QStringLiteral("a CAN Triple 2.0 that makes UDS requests");
    return cap;
}

// UDS REQUESTS (Mitch, 2026-10-08). A UDS Request section maps to a request
// message (transmit, MSGTX_UDS_REQUEST, the section's timing), a response
// message (receive, MSGRX_UDS_RESPONSE, the response's identifier and the
// section's rows) and a UdsConfig (the bytes, the timeouts, padding, flow
// control, the status channel); a Send writes and verifies the record and a Get
// reads it and folds the three back into one section, which the file keeps as
// well. A triggered request keeps its trigger beside the UDS flag; one with no
// response awaited names none. A target without UDS refuses the section. The
// buffers count against the working memory (planUdsBytes) and ride in a
// package's policy.
static void testUdsRequest()
{
    const DeviceCapacity cap = udsTarget();
    CHECK(cap.udsRequests() && !DeviceCapacity::builtIn().udsRequests()); // a CAN Triple has none
    const auto build = [](Configuration &c, const DeviceCapacity &target) {
        c.setCapacity(target);
        c.bus[0].enabled = true;
        c.bus[0].rateKbps = 500;
        for (const char *name : {"Vehicle Speed", "UDS Result", "Oil Pressure", "Send Now"}) {
            Channel ch;
            ch.name = QString::fromLatin1(name);
            ch.dataType = QStringLiteral("u16");
            ch.userDefined = true;
            c.catalog().addOrUpdateUserChannel(ch);
        }
        ConditionRow trigger;
        trigger.setTerms[0].aChannel = QStringLiteral("Oil Pressure");
        trigger.setTerms[0].op = COND_OP_GT;
        trigger.setTerms[0].bConst = 90.0;
        giveInverseReset(trigger);
        trigger.outputChannel = QStringLiteral("Send Now");
        c.conditionRows.append(trigger);
        CommsSection s;
        s.name = QStringLiteral("Read VIN");
        s.device = SectionDevice::UdsRequest;
        s.baseAddress = 0x7E0;
        s.udsResponseAddress = 0x7E8;
        s.udsRequest = QByteArray::fromHex("22F190");
        s.messageLengthBytes = 20;
        s.transmitRateHz = 1;
        s.udsTimeoutMs = 800;
        s.udsPendingMs = 4000;
        s.udsPadByte = 0xAA;
        s.udsBlockSize = 4;
        s.udsStMin = 10;
        s.udsResultChannel = QStringLiteral("UDS Result");
        s.receiveTimeoutMs = 3000;
        CommsChannelRow row;
        row.channelName = QStringLiteral("Vehicle Speed");
        row.startBit = 24;
        row.bitLength = 16;
        s.rows.append(row);
        c.bus[0].sections.append(s);
        CommsSection present;
        present.name = QStringLiteral("Tester Present");
        present.device = SectionDevice::UdsRequest;
        present.baseAddress = 0x7E1;
        present.udsResponseAddress = 0x7E9;
        present.udsRequest = QByteArray::fromHex("3E80");
        present.udsAwaitResponse = false;
        present.udsPadByte = -1;
        present.cyclic = false;
        present.transmitCondition = QStringLiteral("Send Now");
        present.messageLengthBytes = 8;
        c.bus[0].sections.append(present);
    };
    Configuration cfg;
    build(cfg, cap);
    const MappingResult mr = mapToDevice(cfg);
    for (const QString &e : mr.errors)
        std::printf("      mapping: %s\n", qPrintable(e));
    RT_REQUIRE(mr.ok());
    // Four messages: each request and its response, Tester Present's too (the
    // ECU's flow control for a multi-frame request arrives on it).
    RT_REQUIRE(mr.tables.messages.size() == 4 && mr.tables.uds.size() == 2);
    const CanMessageConfig &req = mr.tables.messages[0];
    const CanMessageConfig &resp = mr.tables.messages[1];
    CHECK((req.flags & MSGFLAG_TRANSMIT) && req.can_id == 0x7E0
          && req.tx_trigger_flags == MSGTX_UDS_REQUEST && req.period_ms == 1000);
    CHECK(!(resp.flags & MSGFLAG_TRANSMIT) && resp.can_id == 0x7E8
          && resp.tx_trigger_flags == MSGRX_UDS_RESPONSE && resp.period_ms == 3000);
    const UdsConfig &uc = mr.tables.uds[0];
    CHECK(uc.request_msg == 0 && uc.response_msg == 1 && uc.request_len == 3
          && uc.request[0] == 0x22 && uc.request[1] == 0xF1 && uc.request[2] == 0x90
          && uc.timeout_ms == 800 && uc.pending_ms == 4000 && uc.response_max == 20
          && uc.flags == (UDSFLAG_ACTIVE | UDSFLAG_PAD) && uc.pad_byte == 0xAA
          && uc.block_size == 4 && uc.st_min == 10
          && uc.status_signal_idx == mr.channelToSignal.value(QStringLiteral("uds result"), -1));
    // The row decodes the response message.
    bool rowOnResponse = false;
    for (const CanSignalConfig &sig : mr.tables.signalConfigs)
        if (sigMsgIdx(sig, true) == 1)
            rowOnResponse = sigStartBit(sig) == 24 && sigBitLength(sig) == 16;
    CHECK(rowOnResponse);
    // Tester Present: triggered, nothing awaited, unpadded.
    const CanMessageConfig &req2 = mr.tables.messages[2];
    const UdsConfig &uc2 = mr.tables.uds[1];
    CHECK(req2.tx_trigger_flags == (MSGTX_UDS_REQUEST | TXTRIG_ENABLED) && req2.tx_trigger_cond == 0);
    CHECK(uc2.response_msg == 3 && uc2.request_len == 2
          && uc2.flags == (UDSFLAG_ACTIVE | UDSFLAG_NO_RESPONSE)
          && uc2.status_signal_idx == SIG_MSG_NONE);
    // The buffers: 20 for the VIN's bus, one bus, on 4 bytes.
    CHECK(planUdsBytes(mr.tables) == 20);

    // Sent and read back through a unit that takes a plan, then folded into
    // the sections they came from.
    PlanUnit unit;
    unit.report = cap;
    FakeDeviceLink link([&unit](quint8 c, const QByteArray &p) { return unit.answer(c, p); });
    QString error;
    const DeviceTables sent = tablesForUnit(mr.tables, cap);
    CHECK(runLabelTransfer(ConfigTransfer::send(&link, sent, /*verify=*/true, {},
                                                /*saveToFlash=*/true),
                           &error));
    if (!error.isEmpty())
        std::printf("      send: %s\n", qPrintable(error));
    CHECK(unit.tables.value(CMD_WRITE_UDS_CFG).size() == 2 * int(sizeof(UdsConfig)));
    DeviceTables got;
    CHECK(runLabelTransfer(ConfigTransfer::get(&link, nullptr, cap), &error, &got));
    if (!error.isEmpty())
        std::printf("      get: %s\n", qPrintable(error));
    RT_REQUIRE(got.uds.size() == 2);
    CHECK(memcmp(&got.uds[0], &sent.uds[0], sizeof(UdsConfig)) == 0);
    Configuration back;
    mapFromDevice(got, back);
    if (back.bus[0].sections.size() != 2)
        for (int b = 0; b < 3; ++b)
            for (const CommsSection &x : back.bus[b].sections)
                std::puts(qPrintable(QStringLiteral("      came back on bus %1: %2, %3, 0x%4")
                                         .arg(b + 1).arg(x.name)
                                         .arg(x.isUds() ? QStringLiteral("UDS")
                                              : x.isTransmit() ? QStringLiteral("transmit")
                                                               : QStringLiteral("receive"))
                                         .arg(x.baseAddress, 0, 16)));
    RT_REQUIRE(back.bus[0].sections.size() == 2);
    const CommsSection &g = back.bus[0].sections[0];
    CHECK(g.device == SectionDevice::UdsRequest && g.name == QStringLiteral("Read VIN")
          && g.baseAddress == 0x7E0 && g.udsResponseAddress == 0x7E8
          && g.udsRequest == QByteArray::fromHex("22F190") && g.messageLengthBytes == 20
          && g.udsTimeoutMs == 800 && g.udsPendingMs == 4000 && g.udsPadByte == 0xAA
          && g.udsBlockSize == 4 && g.udsStMin == 10 && g.udsAwaitResponse
          && g.udsResultChannel == QStringLiteral("UDS Result") && g.receiveTimeoutMs == 3000
          && g.transmitPeriodMs == 1000 && g.cyclic);
    RT_REQUIRE(g.rows.size() == 1);
    CHECK(g.rows[0].channelName == QStringLiteral("Vehicle Speed") && g.rows[0].startBit == 24
          && g.rows[0].bitLength == 16);
    const CommsSection &g2 = back.bus[0].sections[1];
    CHECK(g2.device == SectionDevice::UdsRequest && g2.name == QStringLiteral("Tester Present")
          && !g2.udsAwaitResponse && g2.udsPadByte == -1 && g2.udsRequest == QByteArray::fromHex("3E80")
          && !g2.cyclic && g2.transmitCondition == QStringLiteral("Send Now") && g2.rows.isEmpty()
          && g2.udsResponseAddress == 0x7E9); // from its response message
    // Sent again, the same records.
    const MappingResult again = mapToDevice(back);
    RT_REQUIRE(again.ok() && again.tables.uds.size() == 2);
    CHECK(memcmp(&again.tables.uds[0], &mr.tables.uds[0], sizeof(UdsConfig)) == 0);

    // The file keeps the section.
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("uds.ct3"));
    CHECK(cfg.saveToFile(path, &error));
    Configuration loaded;
    CHECK(loaded.loadFromFile(path, &error));
    RT_REQUIRE(loaded.bus[0].sections.size() == 2);
    CHECK(loaded.bus[0].sections[0].toJson() == cfg.bus[0].sections[0].toJson()
          && loaded.bus[0].sections[1].toJson() == cfg.bus[0].sections[1].toJson());
    // And the fields themselves, so a key the file forgot cannot agree with itself.
    CHECK(loaded.bus[0].sections[0].udsRequest == QByteArray::fromHex("22F190")
          && loaded.bus[0].sections[0].udsResponseAddress == 0x7E8
          && loaded.bus[0].sections[0].udsAwaitResponse
          && loaded.bus[0].sections[0].udsTimeoutMs == 800
          && loaded.bus[0].sections[1].udsRequest == QByteArray::fromHex("3E80")
          && !loaded.bus[0].sections[1].udsAwaitResponse);

    // One ECU answers every request on one identifier: a second request on
    // 0x7E0 / 0x7E8 passes Check Channels, maps to its own response message,
    // and its channel is a generated one; a receive message on 0x7E8 is refused.
    {
        Configuration two;
        build(two, cap);
        CommsSection coolant = two.bus[0].sections[0];
        coolant.name = QStringLiteral("Read Coolant");
        coolant.udsRequest = QByteArray::fromHex("22F191");
        coolant.udsResultChannel.clear();
        coolant.rows[0].channelName = QStringLiteral("Coolant Temp");
        coolant.rows[0].startBit = 24;
        coolant.rows[0].bitLength = 8;
        two.bus[0].sections.append(coolant);
        bool idError = false;
        for (const ValidationIssue &vi : validateConfiguration(two))
            idError = idError || (vi.severity == ValidationIssue::Error
                                  && vi.message.contains(QStringLiteral("only the first message would match")));
        CHECK(!idError);
        CHECK(two.generatedChannelNames().contains(QStringLiteral("Coolant Temp"))
              && two.generatedChannelNames().contains(QStringLiteral("Vehicle Speed"))
              && two.generatedChannelNames().contains(QStringLiteral("UDS Result")));
        const MappingResult twoMap = mapToDevice(two);
        CHECK(twoMap.ok() && twoMap.tables.uds.size() == 3 && twoMap.tables.messages.size() == 6
              && twoMap.tables.messages[5].can_id == 0x7E8
              && (twoMap.tables.messages[5].tx_trigger_flags & MSGRX_UDS_RESPONSE)
              && twoMap.tables.uds[2].response_msg == 5);
        CommsSection plain;
        plain.name = QStringLiteral("Plain 7E8");
        plain.device = SectionDevice::ReceiveMessage;
        plain.baseAddress = 0x7E8;
        plain.messageLengthBytes = 8;
        two.bus[0].sections.append(plain);
        idError = false;
        for (const ValidationIssue &vi : validateConfiguration(two))
            idError = idError || (vi.severity == ValidationIssue::Error
                                  && vi.message.contains(QStringLiteral("only the first message would match")));
        CHECK(idError);
    }

    // A target that makes no UDS requests (a 2.0 from before store v23: no
    // feature bit, fifteen tables) refuses the section, by name.
    DeviceCapacity before = planTarget();
    before.canFeatures &= ~CAPACITY_CAN_UDS_REQUESTS;
    before.tables.resize(int(DeviceTable::Uds));
    before.plan.ceiling.resize(int(DeviceTable::Uds));
    before.storeVersion = EXPECTED_STORE_VERSION_2 - 1;
    Configuration older;
    build(older, before);
    bool refused = false;
    for (const ValidationIssue &vi : validateConfiguration(older))
        refused = refused
                  || (vi.severity == ValidationIssue::Error
                      && vi.message.contains(QStringLiteral("UDS requests need")));
    const MappingResult refusedMap = mapToDevice(older);
    CHECK(refused && !refusedMap.ok()
          && refusedMap.errors.join(QStringLiteral(" ")).contains(QStringLiteral("makes no UDS requests")));

    // The package policy carries the buffers, and the verdict counts them.
    SecurePackagePolicy policy;
    policy.key = QByteArray(kLicenseKeyBytes, '\x5A');
    policy.udsBytes = 20;
    CHECK(SecurePackagePolicy::fromJson(policy.toJson()).udsBytes == 20);
    CHECK(SecurePackagePolicy::fromJson(SecurePackagePolicy{}.toJson()).udsBytes == 0);
    const QVector<int> counts = tableCountsOf(mr.tables);
    CHECK(countsExceeding(counts, cap, 0, 0, 0, 0).isEmpty());
    // The buffers sit below the transmit queues (phase 4, step 4c), so they
    // count on a unit that carves those; one whose whole arena they would
    // take is short of working memory.
    DeviceCapacity queued = cap;
    queued.plan.flags |= CAPACITY_PLAN_TX_QUEUES;
    queued.plan.txQueueFloor = 1024;
    CHECK(countsExceeding(counts, queued, 0, 0, 0, 0).isEmpty());
    bool ram = false;
    for (const QString &s : countsExceeding(counts, queued, 0, 0, 0, queued.plan.arenaBytes))
        ram = ram || s.contains(QStringLiteral("working memory"));
    CHECK(ram);
}

// THE 2.1.0 TABLES THROUGH A SEND AND A GET: the message options (table 18) and
// the PID controllers (table 19) written, read back to verify before the save,
// and read by a Get, by a unit that takes a plan; then folded back into the
// section and the rows they came from. Each was mapped, and each run by the
// unit's engine in its own test, while the transfer itself went untested: a
// Send that dropped either table's writes, or a Get that put its records in
// the other's, passed every test (found by mutation, round 2).
static void testGatewayTablesSendAndGet()
{
    DeviceCapacity cap = planTarget();
    cap.label = QStringLiteral("a CAN Triple 2.0 on 2.1.0");
    cap.canFeatures |= CAPACITY_CAN_TX_MODES;
    cap.tables.resize(DEVICE_TABLE_COUNT);
    cap.tables[int(DeviceTable::TableDefs)] = TableCapacity{16, int(sizeof(TableDef))};
    cap.tables[int(DeviceTable::TableData)] = TableCapacity{64, int(sizeof(TableChunk))};
    cap.tables[int(DeviceTable::MsgOptions)] = TableCapacity{64, int(sizeof(MessageOptionConfig))};
    cap.tables[int(DeviceTable::Pid)] = TableCapacity{16, int(sizeof(PidConfig))};
    cap.plan.ceiling.resize(DEVICE_TABLE_COUNT);
    cap.plan.ceiling[int(DeviceTable::TableDefs)] = 4095;
    cap.plan.ceiling[int(DeviceTable::TableData)] = 65535;
    cap.plan.ceiling[int(DeviceTable::MsgOptions)] = 4095;
    cap.plan.ceiling[int(DeviceTable::Pid)] = 4095;
    RT_REQUIRE(cap.pidControllers() && cap.txModes());

    Configuration cfg;
    cfg.setCapacity(cap);
    for (int b = 0; b < 2; ++b) {
        cfg.bus[b].enabled = true;
        cfg.bus[b].rateKbps = 500;
    }
    for (const char *name : {"Boost", "Boost Target", "Wastegate Duty", "Fan Duty"}) {
        Channel ch;
        ch.name = QString::fromLatin1(name);
        ch.dataType = QStringLiteral("u16");
        ch.userDefined = true;
        cfg.catalog().addOrUpdateUserChannel(ch);
    }
    const auto row = [](const char *channel, int start, int bits) {
        CommsChannelRow r;
        r.channelName = QString::fromLatin1(channel);
        r.startBit = start;
        r.bitLength = bits;
        return r;
    };
    CommsSection engine;
    engine.name = QStringLiteral("Engine");
    engine.device = SectionDevice::ReceiveMessage;
    engine.alignment = SectionAlignment::WordSwap; // Intel
    engine.baseAddress = 0x100;
    engine.messageLengthBytes = 8;
    engine.rows << row("Boost", 0, 16) << row("Boost Target", 16, 16);
    cfg.bus[0].sections << engine;
    CommsSection status;
    status.name = QStringLiteral("Status");
    status.device = SectionDevice::TransmitMessage;
    status.alignment = SectionAlignment::WordSwap;
    status.baseAddress = 0x220;
    status.messageLengthBytes = 4;
    status.transmitRateHz = 10;
    status.txMode = CommsSection::TxMode::OnChange;
    status.txHeartbeat = false;
    status.rows << row("Wastegate Duty", 0, 16) << row("Fan Duty", 16, 16);
    cfg.bus[1].sections << status;
    PidRow boost;
    boost.outputChannel = QStringLiteral("Wastegate Duty");
    boost.measureChannel = QStringLiteral("Boost");
    boost.setpointValue = 50;
    boost.kp = 0.5;
    boost.ki = 1.0;
    boost.outMin = 0;
    boost.outMax = 100;
    PidRow fan = boost;
    fan.outputChannel = QStringLiteral("Fan Duty");
    fan.setpointIsChannel = true;
    fan.setpointChannel = QStringLiteral("Boost Target");
    fan.kp = -2;
    fan.ki = -0.25;
    fan.iMin = -20;
    fan.iMax = 20;
    fan.derivativeFilter = 0.0625;
    fan.derivativeOnError = true;
    fan.deadband = 0.5;
    cfg.pidRows << boost << fan;

    const MappingResult mr = mapToDevice(cfg);
    for (const QString &e : mr.errors)
        std::printf("      mapping: %s\n", qPrintable(e));
    RT_REQUIRE(mr.ok() && mr.tables.pid.size() == 2 && mr.tables.msgOptions.size() == 1);

    PlanUnit unit;
    unit.report = cap;
    QList<quint8> asked;
    FakeDeviceLink link([&unit, &asked](quint8 c, const QByteArray &p) {
        asked.append(c);
        return unit.answer(c, p);
    });
    const DeviceTables sent = tablesForUnit(mr.tables, cap);
    QString error;
    CHECK(runLabelTransfer(ConfigTransfer::send(&link, sent, /*verify=*/true, {},
                                                /*saveToFlash=*/true),
                           &error));
    if (!error.isEmpty())
        std::printf("      send: %s\n", qPrintable(error));
    const auto bytesOf = [](const auto &records) {
        return QByteArray(reinterpret_cast<const char *>(records.constData()),
                          int(records.size() * qsizetype(sizeof(records[0]))));
    };
    CHECK(unit.tables.value(CMD_WRITE_PID_CFG) == bytesOf(sent.pid));
    CHECK(unit.tables.value(CMD_WRITE_MSG_OPTIONS) == bytesOf(sent.msgOptions));
    // Each read back after its writes, to verify, before the save.
    const qsizetype save = asked.lastIndexOf(CMD_SAVE_TO_FLASH);
    for (const quint8 write : {CMD_WRITE_PID_CFG, CMD_WRITE_MSG_OPTIONS}) {
        const qsizetype verify = asked.indexOf(quint8(write + 1));
        CHECK(asked.contains(write) && verify > asked.lastIndexOf(write) && verify < save);
    }

    DeviceTables got;
    CHECK(runLabelTransfer(ConfigTransfer::get(&link, nullptr, cap), &error, &got));
    if (!error.isEmpty())
        std::printf("      get: %s\n", qPrintable(error));
    CHECK(bytesOf(got.pid) == bytesOf(sent.pid));
    CHECK(bytesOf(got.msgOptions) == bytesOf(sent.msgOptions));
    Configuration back;
    back.setCapacity(cap);
    mapFromDevice(got, back);
    RT_REQUIRE(back.pidRows.size() == 2);
    for (int i = 0; i < 2; ++i)
        CHECK(back.pidRows[i].toJson() == cfg.pidRows[i].toJson());
    bool onChange = false;
    for (const CommsSection &s : back.bus[1].sections)
        onChange = onChange
                   || (s.baseAddress == 0x220 && s.txMode == CommsSection::TxMode::OnChange
                       && !s.txHeartbeat);
    CHECK(onChange);
}

// COMPOUND IDENTIFIERS OF 32 BITS (Mitch, 2026-10-10: "Byte 0 & 0xF0, byte 1 &
// 0xFF, byte 2 & 0xFF, byte 3 & 0xFF, for the validation 0xF0FFFFFF"). Written
// and shown byte by byte, byte 0 first, and kept as the unit compares them. A
// CAN Triple 2.0 from 2.0.6 takes them both ways, the record's upper halves
// beside it, sent, read back and folded whole; a CAN Triple from 1.0.16 takes a
// received one, its upper halves in the record's spare room, the mask's in
// whole digits, and the record bit that keeps a 2.0 channel is a mask digit
// there, never a kept value; anything narrower refuses or warns by name; and a
// received message takes more than the editor's 16 identifiers.
static void testCompound32()
{
    quint32 v = 0;
    int n = 0;
    CHECK(parseCompoundBytes(QStringLiteral("F0 FF FF FF"), &v, &n) && v == 0xFFFFFFF0u && n == 4);
    CHECK(parseCompoundBytes(QStringLiteral("F0FFFFFF"), &v) && v == 0xFFFFFFF0u);
    CHECK(parseCompoundBytes(QStringLiteral("0xF0FFFFFF"), &v) && v == 0xFFFFFFF0u);
    CHECK(parseCompoundBytes(QStringLiteral("5"), &v, &n) && v == 0x05u && n == 1);
    CHECK(parseCompoundBytes(QStringLiteral("12 34"), &v) && v == 0x3412u);
    CHECK(!parseCompoundBytes(QStringLiteral("FFF"), &v)
          && !parseCompoundBytes(QStringLiteral("11 22 33 44 55"), &v)
          && !parseCompoundBytes(QStringLiteral("G1"), &v) && !parseCompoundBytes(QString(), &v));
    CHECK(compoundBytesText(0xFFFFFFF0u, 4) == QStringLiteral("F0 FF FF FF"));
    CHECK(compoundSelectorBytes(0x3412u, 0xFFFFu) == 2 && compoundSelectorBytes(0x05u, 0xFFu) == 1
          && compoundSelectorBytes(0x30201010u, 0xFFFFFFF0u) == 4);
    {
        // The frame map shades every bit the mask names, all 32 of the window.
        CompoundIdentifier shaded;
        shaded.byteOffset = 2;
        shaded.idMask = 0xFFFFFFF0u;
        const QList<int> bits = identifierBitPositions(shaded);
        CHECK(bits.size() == 28 && bits.first() == 2 * 8 + 4 && bits.last() == 2 * 8 + 31);
    }

    const auto bytes = [](const char *text) {
        quint32 value = 0;
        parseCompoundBytes(QString::fromLatin1(text), &value);
        return value;
    };
    const auto build = [&](Configuration &c, const DeviceCapacity &target, SectionDevice device) {
        c.setCapacity(target);
        c.bus[0].enabled = true;
        for (const char *name : {"Wide A", "Wide B"}) {
            Channel ch;
            ch.name = QString::fromLatin1(name);
            ch.dataType = QStringLiteral("u8");
            ch.minValue = 0;
            ch.maxValue = 255;
            c.catalog().addOrUpdateUserChannel(ch);
        }
        CommsSection s;
        s.name = device == SectionDevice::ReceiveMessage ? QStringLiteral("Wide In")
                                                         : QStringLiteral("Wide Out");
        s.device = device;
        s.baseAddress = 0x300;
        s.messageLengthBytes = 8;
        s.alignment = SectionAlignment::WordSwap;
        s.transmitRateHz = 10;
        s.compound = true;
        const auto ident = [&](const char *id, const char *channel, int byte) {
            CompoundIdentifier i;
            i.id = bytes(id);
            i.idMask = bytes("F0 FF FF FF");
            i.configured = true;
            CommsChannelRow row;
            row.channelName = QString::fromLatin1(channel);
            row.startBit = byte * 8;
            row.bitLength = 8;
            i.rows.append(row);
            return i;
        };
        s.identifiers.append(ident("10 10 20 30", "Wide A", 4));
        s.identifiers.append(ident("10 10 20 31", "Wide B", 5));
        c.bus[0].sections.append(s);
    };
    const auto errorsSay = [](const MappingResult &m, const char *what) {
        return m.errors.join(QStringLiteral(" ")).contains(QString::fromUtf8(what));
    };
    const auto issueSays = [](const Configuration &c, ValidationIssue::Severity severity,
                              const char *what) {
        for (const ValidationIssue &vi : validateConfiguration(c))
            if (vi.severity == severity && vi.message.contains(QString::fromUtf8(what)))
                return true;
        return false;
    };
    const auto foldedWhole = [](const Configuration &back) {
        bool a = false, b = false;
        for (const CommsSection &s : back.bus[0].sections)
            for (const CompoundIdentifier &i : s.identifiers) {
                a = a || (i.id == 0x30201010u && i.idMask == 0xFFFFFFF0u && i.rows.size() == 1);
                b = b || (i.id == 0x31201010u && i.idMask == 0xFFFFFFF0u && i.rows.size() == 1);
            }
        return a && b;
    };

    // A CAN Triple 2.0 from 2.0.6, both ways: the upper halves beside the
    // record, sent as its last 4 bytes, read back and folded whole.
    for (SectionDevice device : {SectionDevice::ReceiveMessage, SectionDevice::TransmitMessage}) {
        const DeviceCapacity cap = planTarget();
        Configuration c;
        build(c, cap, device);
        const bool transmit = device == SectionDevice::TransmitMessage;
        if (transmit) {
            // An identifier with no channel of its own: a selector-only
            // record, its upper halves beside it like any other's.
            CompoundIdentifier bare;
            bare.id = bytes("10 10 20 32");
            bare.idMask = bytes("F0 FF FF FF");
            bare.configured = true;
            c.bus[0].sections[0].identifiers.append(bare);
        }
        CHECK(!issueSays(c, ValidationIssue::Error, "identifier mask"));
        const MappingResult mr = mapToDevice(c);
        for (const QString &e : mr.errors)
            std::printf("      mapping: %s\n", qPrintable(e));
        RT_REQUIRE(mr.ok());
        int wide = 0, bareRecords = 0;
        for (int i = 0; i < mr.tables.signalConfigs.size(); ++i) {
            const CanSignalConfig &sig = mr.tables.signalConfigs[i];
            if (sig.mux_mask != 0xFFF0)
                continue;
            ++wide;
            const quint32 high = mr.tables.signalMuxHigh.value(i);
            if (sigSelectorOnly(sig)) {
                bareRecords += high == 0xFFFF3220u;
                continue;
            }
            CHECK(sig.mux_id == 0x1010 && (high == 0xFFFF3020u || high == 0xFFFF3120u));
        }
        CHECK(wide == (transmit ? 3 : 2) && bareRecords == (transmit ? 1 : 0));
        PlanUnit unit;
        unit.report = cap;
        FakeDeviceLink link([&unit](quint8 cmd, const QByteArray &p) { return unit.answer(cmd, p); });
        QString error;
        const DeviceTables sent = tablesForUnit(mr.tables, cap);
        CHECK(runLabelTransfer(ConfigTransfer::send(&link, sent, true, {}, true), &error));
        if (!error.isEmpty())
            std::printf("      send: %s\n", qPrintable(error));
        CHECK(unit.tables.value(CMD_WRITE_SIG_CFG).size()
              == int(mr.tables.signalConfigs.size()) * (V2_SIGNAL_BYTES + V2_SIGNAL_HIGH_BYTES));
        DeviceTables got;
        CHECK(runLabelTransfer(ConfigTransfer::get(&link, nullptr, cap), &error, &got));
        Configuration back;
        mapFromDevice(got, back);
        CHECK(foldedWhole(back));
    }

    // A CAN Triple from 1.0.16: received, in the record's spare room.
    DeviceCapacity rx1 = DeviceCapacity::builtIn();
    rx1.canFeatures |= CAPACITY_CAN_SELECTOR_32_RX;
    rx1.reported = true;
    {
        Configuration c;
        build(c, rx1, SectionDevice::ReceiveMessage);
        CHECK(!issueSays(c, ValidationIssue::Error, "identifier mask")
              && !issueSays(c, ValidationIssue::Warning, "identifier mask"));
        const MappingResult mr = mapToDevice(c);
        RT_REQUIRE(mr.ok());
        const int a = mr.channelToSignal.value(QStringLiteral("wide a"), -1);
        RT_REQUIRE(a >= 0);
        const CanSignalConfig &sig = mr.tables.signalConfigs[a];
        CHECK(sigRxMuxMaskHi(sig) == 0xFFFF && sig.tx_source == 0x3020 && sig.mux_mask == 0xFFF0
              && sig.mux_id == 0x1010);
        CHECK(std::all_of(mr.tables.signalMuxHigh.cbegin(), mr.tables.signalMuxHigh.cend(),
                          [](quint32 h) { return h == 0; }));
        // Bit 31 is set (the mask's top digit), and keeps nothing.
        CHECK(sigRetain(sig) && retainedValuesOf(mr.tables) == 0
              && tablesExceeding(mr.tables, rx1).isEmpty());
        DeviceTables got = mr.tables;
        got.capacity = rx1;
        Configuration back;
        mapFromDevice(got, back);
        CHECK(foldedWhole(back) && back.retainedChannels.isEmpty());
    }
    {
        // Built-in numbers (a 1.0.15 says nothing): a warning, and the Send
        // refuses the unit that does not say so.
        Configuration c;
        build(c, DeviceCapacity::builtIn(), SectionDevice::ReceiveMessage);
        CHECK(issueSays(c, ValidationIssue::Warning, "from firmware 1.0.16"));
        const MappingResult mr = mapToDevice(c);
        CHECK(mr.ok() && !tablesExceeding(mr.tables, DeviceCapacity::builtIn()).isEmpty()
              && tablesExceeding(mr.tables, rx1).isEmpty());
    }
    {
        // Transmitted by a CAN Triple: 2 bytes, refused.
        Configuration c;
        build(c, rx1, SectionDevice::TransmitMessage);
        CHECK(errorsSay(mapToDevice(c), "transmits identifiers of up to 2 bytes")
              && issueSays(c, ValidationIssue::Error, "transmits identifiers of up to 2 bytes"));
    }
    {
        // A digit of the mask's upper half that is not 0 or F: refused.
        Configuration c;
        build(c, rx1, SectionDevice::ReceiveMessage);
        c.bus[0].sections[0].identifiers[0].idMask = bytes("F0 FF F7 FF");
        CHECK(errorsSay(mapToDevice(c), "whole hex digits")
              && issueSays(c, ValidationIssue::Error, "whole hex digits"));
    }
    {
        // A mask that reaches past the message: the selector reads zero there.
        Configuration c;
        build(c, planTarget(), SectionDevice::ReceiveMessage);
        c.bus[0].sections[0].identifiers[0].byteOffset = 6;
        CHECK(issueSays(c, ValidationIssue::Warning, "reaches byte 9, past the 8-byte message"));
        c.bus[0].sections[0].identifiers[0].byteOffset = 4;
        CHECK(!issueSays(c, ValidationIssue::Warning, "past the 8-byte message"));
    }
    {
        // A CAN Triple 2.0 before 2.0.6: refused.
        DeviceCapacity old2 = planTarget();
        old2.canFeatures &= ~CAPACITY_CAN_SELECTOR_32;
        old2.tables[int(DeviceTable::Signals)].itemSize = V2_SIGNAL_BYTES;
        Configuration c;
        build(c, old2, SectionDevice::ReceiveMessage);
        CHECK(errorsSay(mapToDevice(c), "from firmware 2.0.6")
              && issueSays(c, ValidationIssue::Error, "from firmware 2.0.6"));
    }
    {
        // Twenty identifiers on one received message, past the editor's 16.
        Configuration c;
        c.bus[0].enabled = true;
        CommsSection s;
        s.name = QStringLiteral("Twenty");
        s.device = SectionDevice::ReceiveMessage;
        s.baseAddress = 0x310;
        s.messageLengthBytes = 8;
        s.alignment = SectionAlignment::WordSwap;
        s.compound = true;
        for (int k = 0; k < 20; ++k) {
            Channel ch;
            ch.name = QStringLiteral("Segment %1").arg(k + 1);
            ch.dataType = QStringLiteral("u8");
            ch.minValue = 0;
            ch.maxValue = 255;
            c.catalog().addOrUpdateUserChannel(ch);
            CompoundIdentifier i;
            i.id = quint32(k + 1);
            i.idMask = 0xFF;
            i.configured = true;
            CommsChannelRow row;
            row.channelName = ch.name;
            row.startBit = 8;
            row.bitLength = 8;
            i.rows.append(row);
            s.identifiers.append(i);
        }
        c.bus[0].sections.append(s);
        const MappingResult mr = mapToDevice(c);
        RT_REQUIRE(mr.ok());
        Configuration back;
        mapFromDevice(mr.tables, back);
        int idents = 0;
        for (const CommsSection &b : back.bus[0].sections)
            if (b.compound)
                idents += int(b.identifiers.size());
        CHECK(idents == 20);
    }
    {
        // Which line a target is: a CAN Triple 2.0 keeps its names apart
        // (every 2.0 released) or takes a plan; a CAN Triple says neither. A
        // 2.0 before 2.0.6 that takes no plan (2.0.2) is refused as a 2.0,
        // never taken in a CAN Triple's digits.
        CHECK(planTarget().isCanTriple2() && labelStoreTarget().isCanTriple2()
              && !DeviceCapacity::builtIn().isCanTriple2() && !rx1.isCanTriple2());
        Configuration c;
        build(c, labelStoreTarget(), SectionDevice::ReceiveMessage);
        CHECK(errorsSay(mapToDevice(c), "from firmware 2.0.6")
              && !issueSays(c, ValidationIssue::Warning, "from firmware 1.0.16"));
    }
    {
        // A Send across the lines moves the upper halves into the unit's form
        // (tablesForUnit): a CAN Triple's received identifier to a CAN Triple
        // 2.0 from 2.0.6 goes beside the record, the record's spare room
        // cleared and the channel on the same message...
        const DeviceCapacity to20 = planTarget();
        Configuration c;
        build(c, rx1, SectionDevice::ReceiveMessage);
        const MappingResult mr = mapToDevice(c);
        RT_REQUIRE(mr.ok());
        const int a = mr.channelToSignal.value(QStringLiteral("wide a"), -1);
        RT_REQUIRE(a >= 0);
        CHECK(tablesExceeding(mr.tables, to20).isEmpty());
        const DeviceTables there = tablesForUnit(mr.tables, to20);
        CHECK(there.capacity.selector32()); // so its records go 36 bytes each
        const CanSignalConfig &moved = there.signalConfigs[a];
        CHECK(there.signalMuxHigh.value(a) == 0xFFFF3020u && sigRxMuxMaskHi(moved) == 0
              && moved.tx_source == 0 && !sigRetain(moved) && moved.mux_id == 0x1010
              && moved.mux_mask == 0xFFF0
              && sigMsgIdx(moved, true) == sigMsgIdx(mr.tables.signalConfigs[a]));
        Configuration back;
        mapFromDevice(there, back);
        CHECK(foldedWhole(back) && back.retainedChannels.isEmpty());
        // The fingerprint a Send stamps covers the upper halves: tables that
        // differ only there are two configurations.
        DeviceTables otherId = there;
        otherId.signalMuxHigh[a] ^= 0x1u;
        CHECK(ConfigTransfer::configurationFingerprint(there)
              != ConfigTransfer::configurationFingerprint(otherId));
        // ...and a CAN Triple 2.0's to a CAN Triple from 1.0.16, in the
        // record's spare room, nothing beside it.
        Configuration c2;
        build(c2, to20, SectionDevice::ReceiveMessage);
        const MappingResult mr2 = mapToDevice(c2);
        RT_REQUIRE(mr2.ok());
        const int a2 = mr2.channelToSignal.value(QStringLiteral("wide a"), -1);
        RT_REQUIRE(a2 >= 0);
        CHECK(tablesExceeding(mr2.tables, rx1).isEmpty());
        const DeviceTables here = tablesForUnit(mr2.tables, rx1);
        CHECK(!here.capacity.selector32() && here.capacity.selector32Receive());
        const CanSignalConfig &home = here.signalConfigs[a2];
        CHECK(sigRxMuxMaskHi(home) == 0xFFFF && home.tx_source == 0x3020
              && std::all_of(here.signalMuxHigh.cbegin(), here.signalMuxHigh.cend(),
                             [](quint32 h) { return h == 0; })
              && sigMsgIdx(home) == sigMsgIdx(mr2.tables.signalConfigs[a2], true));
        Configuration back2;
        mapFromDevice(here, back2);
        CHECK(foldedWhole(back2) && back2.retainedChannels.isEmpty());
        // What the unit cannot compare in its form is refused by name: a CAN
        // Triple from 1.0.16 compares received identifiers only, in whole
        // digits; one before it, none; a 2.0 before 2.0.6, none.
        CHECK(!tablesExceeding(mr2.tables, DeviceCapacity::builtIn()).isEmpty());
        CHECK(tablesExceeding(mr.tables, labelStoreTarget())
                  .join(QStringLiteral(" "))
                  .contains(QStringLiteral("2.0.6")));
        Configuration tx;
        build(tx, to20, SectionDevice::TransmitMessage);
        const MappingResult txm = mapToDevice(tx);
        RT_REQUIRE(txm.ok());
        CHECK(tablesExceeding(txm.tables, rx1)
                  .join(QStringLiteral(" "))
                  .contains(QStringLiteral("on received messages only")));
        CHECK(tablesExceeding(txm.tables, to20).isEmpty());
        Configuration f7;
        build(f7, to20, SectionDevice::ReceiveMessage);
        f7.bus[0].sections[0].identifiers[0].idMask = bytes("F0 FF F7 FF");
        const MappingResult f7m = mapToDevice(f7);
        RT_REQUIRE(f7m.ok());
        CHECK(!tablesExceeding(f7m.tables, rx1).isEmpty()
              && tablesExceeding(f7m.tables, to20).isEmpty());
    }
    {
        // The bit that keeps a CAN Triple 2.0's channel goes to no unit that
        // keeps none: on a CAN Triple from 1.0.16 it is a digit of a received
        // identifier's mask, and would gate the channel on byte 3 of its
        // message. The identifiers' own digits stay.
        DeviceCapacity keeps = planTarget();
        keeps.retainedChannels = true;
        Configuration c;
        build(c, keeps, SectionDevice::ReceiveMessage);
        Channel kept;
        kept.name = QStringLiteral("Kept");
        kept.dataType = QStringLiteral("u8");
        kept.minValue = 0;
        kept.maxValue = 255;
        c.catalog().addOrUpdateUserChannel(kept);
        CommsSection plain;
        plain.name = QStringLiteral("Plain");
        plain.device = SectionDevice::ReceiveMessage;
        plain.baseAddress = 0x310;
        plain.messageLengthBytes = 8;
        plain.alignment = SectionAlignment::WordSwap;
        CommsChannelRow row;
        row.channelName = kept.name;
        row.startBit = 0;
        row.bitLength = 8;
        plain.rows.append(row);
        c.bus[0].sections.append(plain);
        c.setRetainedChannel(kept.name, true);
        const MappingResult mr = mapToDevice(c);
        RT_REQUIRE(mr.ok());
        const int k = mr.channelToSignal.value(QStringLiteral("kept"), -1);
        const int a = mr.channelToSignal.value(QStringLiteral("wide a"), -1);
        RT_REQUIRE(k >= 0 && a >= 0);
        CHECK(sigRetain(mr.tables.signalConfigs[k]));
        const DeviceTables here = tablesForUnit(mr.tables, rx1);
        CHECK(!sigRetain(here.signalConfigs[k]) && sigRxMuxMaskHi(here.signalConfigs[k]) == 0
              && sigRxMuxMaskHi(here.signalConfigs[a]) == 0xFFFF);
        // To a 2.0 that keeps channels it stays.
        CHECK(sigRetain(tablesForUnit(mr.tables, keeps).signalConfigs[k]));
    }
    {
        // A CAN Triple's mask digits, each its own: bytes 2 and 3 of
        // F0 FF 0F F0 are the digits F, 0, 0, F from the lowest.
        Configuration c;
        build(c, rx1, SectionDevice::ReceiveMessage);
        c.bus[0].sections[0].identifiers[0].idMask = bytes("F0 FF 0F F0");
        const MappingResult mr = mapToDevice(c);
        RT_REQUIRE(mr.ok());
        const int a = mr.channelToSignal.value(QStringLiteral("wide a"), -1);
        RT_REQUIRE(a >= 0);
        const CanSignalConfig &sig = mr.tables.signalConfigs[a];
        CHECK(sigRxMuxMaskHi(sig) == 0xF00F && (sig.msg_and_flags & SIG_FLAG_RX_MUXHI_D4)
              && !(sig.msg_and_flags & (SIG_FLAG_RX_MUXHI_D5 | SIG_FLAG_RX_MUXHI_D6))
              && (sig.bits & SIG_BITS_RX_MUXHI_D7) && sig.tx_source == 0x3020);
        DeviceTables got = mr.tables;
        got.capacity = rx1;
        Configuration back;
        mapFromDevice(got, back);
        bool found = false;
        for (const CommsSection &s : back.bus[0].sections)
            for (const CompoundIdentifier &i : s.identifiers)
                found = found || (i.id == 0x30201010u && i.idMask == 0xF00FFFF0u);
        CHECK(found);
    }
    {
        // On a CAN Triple a transmitted channel's tx_source is its source, never
        // an identifier's upper half, whatever its spare bits say; on a
        // received one the same record is an identifier of 4 bytes.
        DeviceTables t;
        t.capacity = rx1;
        CanMessageConfig m{};
        m.flags = MSGFLAG_ACTIVE | MSGFLAG_TRANSMIT;
        t.messages.append(m);
        CanSignalConfig s{};
        sigSetHeader(s, 0, 0, 1);
        s.tx_source = 7;
        s.msg_and_flags |= SIG_FLAG_RX_MUXHI_D4;
        t.signalConfigs.append(s);
        CHECK(signalMuxHighOf(t, 0) == 0);
        t.messages[0].flags = MSGFLAG_ACTIVE;
        CHECK(signalMuxHighOf(t, 0) == 0x000F0007u);
        // And a CAN Triple 2.0's record never reads that way.
        t.capacity = planTarget();
        CHECK(signalMuxHighOf(t, 0) == 0);
    }
    std::printf("  32-bit compound identifiers         : 2.0.6 both ways, 1.0.16 received, "
                "refusals named, 20 identifiers, moved across the lines\n");
}

// THE BIT RATE SWITCH, MESSAGE BY MESSAGE (Mitch, 2026-10-08). A CAN FD
// transmit message with BRS off is sent so (MSGTX_NO_BRS) to a target that
// honours it, a triggered one keeping its trigger beside it; it comes home off
// from a Get and survives the file; a file from before it reads as on. A
// classic frame never carries it. On a target that cannot send it, Check
// Channels refuses it and the mapper never encodes it. And a package that
// sends one installs only where it is honoured.
static void testBrsPerMessage()
{
    DeviceCapacity cap = planTarget();
    cap.canFeatures |= CAPACITY_CAN_BRS_PER_MESSAGE;
    CHECK(cap.brsPerMessage() && !DeviceCapacity::builtIn().brsPerMessage());
    const auto build = [](Configuration &c, const DeviceCapacity &target) {
        c.setCapacity(target);
        c.bus[0].enabled = true;
        c.bus[0].rateKbps = 500;
        c.bus[0].dataRateKbps = 2000;
        for (const char *name : {"Oil Pressure", "Send Now"}) {
            Channel ch;
            ch.name = QString::fromLatin1(name);
            ch.userDefined = true;
            c.catalog().addOrUpdateUserChannel(ch);
        }
        ConditionRow trigger;
        trigger.setTerms[0].aChannel = QStringLiteral("Oil Pressure");
        trigger.setTerms[0].op = COND_OP_GT;
        trigger.setTerms[0].bConst = 90.0;
        giveInverseReset(trigger);
        trigger.outputChannel = QStringLiteral("Send Now");
        c.conditionRows.append(trigger);
        const auto tx = [](quint32 id, bool fd, bool brs) {
            CommsSection s;
            s.name = QStringLiteral("Tx %1").arg(id, 0, 16);
            s.device = SectionDevice::TransmitMessage;
            s.baseAddress = id;
            s.fd = fd;
            s.brs = brs;
            s.messageLengthBytes = fd ? 16 : 8;
            return s;
        };
        CommsSection triggered = tx(0x103, true, false);
        triggered.cyclic = false;
        triggered.transmitCondition = QStringLiteral("Send Now");
        c.bus[0].sections = {tx(0x100, true, true), tx(0x101, true, false),
                             tx(0x102, false, false), triggered};
    };
    const auto flagsOf = [](const DeviceTables &t, quint32 id) {
        for (const CanMessageConfig &m : t.messages)
            if (m.can_id == id)
                return int(m.tx_trigger_flags);
        return -1;
    };

    Configuration cfg;
    build(cfg, cap);
    const MappingResult mr = mapToDevice(cfg);
    for (const QString &e : mr.errors)
        std::printf("      mapping: %s\n", qPrintable(e));
    RT_REQUIRE(mr.ok());
    CHECK(flagsOf(mr.tables, 0x100) == 0 && flagsOf(mr.tables, 0x101) == MSGTX_NO_BRS
          && flagsOf(mr.tables, 0x102) == 0
          && flagsOf(mr.tables, 0x103) == (MSGTX_NO_BRS | TXTRIG_ENABLED));
    bool refused = false;
    for (const ValidationIssue &vi : validateConfiguration(cfg))
        refused = refused || vi.message.contains(QStringLiteral("BRS"));
    CHECK(!refused);

    // A Get brings it home.
    Configuration back;
    mapFromDevice(mr.tables, back);
    QHash<quint32, bool> brsOf;
    for (const CommsSection &s : back.bus[0].sections)
        if (s.fd)
            brsOf.insert(s.baseAddress, s.brs);
    CHECK(brsOf.value(0x100, false) && !brsOf.value(0x101, true) && !brsOf.value(0x103, true));

    // The file keeps it, and a file from before it (no "brs") reads as on.
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("brs.ct3"));
    QString error;
    CHECK(cfg.saveToFile(path, &error));
    Configuration loaded;
    CHECK(loaded.loadFromFile(path, &error));
    CHECK(loaded.bus[0].sections.size() == 4 && loaded.bus[0].sections[0].brs
          && !loaded.bus[0].sections[1].brs && !loaded.bus[0].sections[3].brs);
    QJsonObject old = configBodyOf(path);
    old[QStringLiteral("fileVersion")] = 23;
    QJsonArray buses = old[QStringLiteral("buses")].toArray();
    bool stripped = false;
    for (int b = 0; b < buses.size(); ++b) {
        QJsonObject bus = buses[b].toObject();
        QJsonArray sections = bus[QStringLiteral("sections")].toArray();
        for (int i = 0; i < sections.size(); ++i) {
            QJsonObject s = sections[i].toObject();
            stripped = stripped || s.contains(QStringLiteral("brs"));
            s.remove(QStringLiteral("brs"));
            sections[i] = s;
        }
        bus[QStringLiteral("sections")] = sections;
        buses[b] = bus;
    }
    old[QStringLiteral("buses")] = buses;
    const QString oldPath = dir.filePath(QStringLiteral("before-brs.json"));
    QFile of(oldPath);
    CHECK(of.open(QIODevice::WriteOnly));
    of.write(QJsonDocument(old).toJson());
    of.close();
    Configuration fromOld;
    CHECK(stripped && fromOld.loadFromFile(oldPath, &error));
    bool allOn = fromOld.bus[0].sections.size() == 4;
    for (const CommsSection &s : fromOld.bus[0].sections)
        allOn = allOn && s.brs;
    CHECK(allOn);

    // A target that cannot: refused at Check Channels, and never encoded.
    Configuration older;
    build(older, planTarget());
    refused = false;
    for (const ValidationIssue &vi : validateConfiguration(older))
        refused = refused
                  || (vi.severity == ValidationIssue::Error
                      && vi.message.contains(QStringLiteral("BRS is off")));
    CHECK(refused);
    const MappingResult mrOld = mapToDevice(older);
    CHECK(flagsOf(mrOld.tables, 0x101) == 0 && flagsOf(mrOld.tables, 0x103) == TXTRIG_ENABLED);

    // A package that sends one: the policy says so, through its JSON, and the
    // verdict holds a unit that cannot to it.
    SecurePackagePolicy policy;
    policy.key = QByteArray(kLicenseKeyBytes, '\x5A');
    policy.fdWithoutBrs = true;
    CHECK(SecurePackagePolicy::fromJson(policy.toJson()).fdWithoutBrs);
    CHECK(!SecurePackagePolicy::fromJson(SecurePackagePolicy{}.toJson()).fdWithoutBrs);
    DeviceMatchFacts facts;
    facts.licensed = true;
    facts.capacityKnown = true;
    facts.capacity = planTarget();
    InstallVerdict v = packageInstallVerdict(policy, facts);
    CHECK(!v.ok() && v.brsPerMessageMissing);
    facts.capacity = cap;
    v = packageInstallVerdict(policy, facts);
    CHECK(!v.brsPerMessageMissing);
    facts.capacityKnown = false;
    CHECK(packageInstallVerdict(policy, facts).brsPerMessageMissing);
}

// A CAN Triple 2.0 that takes a plan (phase 4): a configuration past the
// nine-bit index's 510 messages, mapped with every channel naming its message
// in twelve bits, sent with the plan declared right after the CLEAR, and read
// back over what the unit says its running configuration holds — the report's
// entries (the default plan) say 500. A 1.x target refuses the same document; a
// 2.0 that takes no plan is sent no plan; a unit whose rooms are too small is
// refused by the fit check before anything goes, and refuses the plan itself
// right after its CLEAR; and the message index travels in each unit's form.
static void testPlannedTables()
{
    const DeviceCapacity cap = planTarget();
    CHECK(cap.plansTables() && cap.wideMessageIndex() && cap.limitOf(DeviceTable::Messages) == 4094);
    const auto build = [](Configuration &c, const DeviceCapacity &target, int messages) {
        c.setCapacity(target);
        c.bus[0].enabled = true;
        for (int i = 0; i < messages; ++i) {
            CommsSection rx;
            rx.name = QStringLiteral("Message %1").arg(i);
            rx.device = SectionDevice::ReceiveMessage;
            rx.baseAddress = quint32(0x100 + i);
            rx.messageLengthBytes = 8;
            rx.alignment = SectionAlignment::WordSwap;
            CommsChannelRow row;
            row.channelName = QStringLiteral("Channel %1").arg(i);
            row.startBit = 0;
            row.bitLength = 16;
            rx.rows.append(row);
            c.bus[0].sections.append(rx);
        }
    };
    Configuration cfg;
    build(cfg, cap, 1500);
    const MappingResult mr = mapToDevice(cfg);
    for (const QString &e : mr.errors)
        std::printf("      map: %s\n", qPrintable(e));
    RT_REQUIRE(mr.ok());
    RT_REQUIRE(mr.tables.messages.size() == 1500);
    const int last = mr.channelToSignal.value(QStringLiteral("channel 1499"), -1);
    RT_REQUIRE(last >= 0);
    CHECK(sigMsgIdx(mr.tables.signalConfigs[last], true) == 1499);
    CHECK(sigMsgIdx(mr.tables.signalConfigs[last]) != 1499); // nine bits cannot say it
    // A channel of no message is the twelve-bit none.
    bool sawNone = false, noneWide = true;
    for (const CanSignalConfig &s : mr.tables.signalConfigs)
        if (sigMsgIdx(s, true) == SIG_MSG_NONE) {
            sawNone = true;
            noneWide = noneWide && (s.msg_and_flags & 0xE1FF) == 0xE1FF;
        }
    CHECK(sawNone && noneWide);

    // The same document for a 1.x: its message table is full at 500.
    Configuration old;
    build(old, DeviceCapacity::builtIn(), 1500);
    const MappingResult mr1 = mapToDevice(old);
    bool full = false;
    for (const QString &e : mr1.errors)
        full = full || e.contains(QStringLiteral("message table is full (500)"));
    CHECK(!mr1.ok() && full);

    // The fit check against the unit, then the Send.
    CHECK(tablesExceeding(mr.tables, cap).isEmpty());
    PlanUnit unit;
    FakeDeviceLink link([&unit](quint8 c, const QByteArray &p) { return unit.answer(c, p); });
    QString error;
    CHECK(runLabelTransfer(ConfigTransfer::send(&link, tablesForUnit(mr.tables, cap), /*verify=*/true,
                                                {}, /*saveToFlash=*/true),
                           &error));
    if (!error.isEmpty())
        std::printf("      send: %s\n", qPrintable(error));
    RT_REQUIRE(unit.plans.size() == 1);
    int clearAt = -1, planAt = -1;
    for (int i = 0; i < link.sent.size(); ++i) {
        if (link.sent[i].first == CMD_CLEAR_CONFIG && clearAt < 0)
            clearAt = i;
        if (link.sent[i].first == CMD_STAGE_PLAN && planAt < 0)
            planAt = i;
    }
    CHECK(clearAt >= 0 && planAt == clearAt + 1); // right after the CLEAR, before anything else
    const QVector<int> declared = planCapacities(tableCountsOf(mr.tables));
    CHECK(unit.running == declared.mid(0, int(cap.tables.size())));
    CHECK(unit.running.value(int(DeviceTable::Messages)) == 1500);

    // The Get reads what the running configuration holds, past the report's 500.
    DeviceTables got;
    link.sent.clear();
    CHECK(runLabelTransfer(ConfigTransfer::get(&link, nullptr, cap), &error, &got));
    if (!error.isEmpty())
        std::printf("      get: %s\n", qPrintable(error));
    CHECK(link.sent.size() > 1 && link.sent[1].first == CMD_GET_USAGE);
    RT_REQUIRE(got.messages.size() == 1500);
    RT_REQUIRE(got.signalConfigs.size() == mr.tables.signalConfigs.size());
    CHECK(got.messageLabels.size() == 1500 && got.messageLabels[1499] == QByteArray("Message 1499"));
    CHECK(sigMsgIdx(got.signalConfigs[last], true) == 1499);
    Configuration back;
    mapFromDevice(got, back);
    CHECK(back.capacity().plansTables());
    RT_REQUIRE(back.bus[0].sections.size() == 1500);
    bool everyChannelHome = true;
    for (int i = 0; i < 1500; ++i) {
        const CommsSection &s = back.bus[0].sections[i];
        everyChannelHome = everyChannelHome && s.name == QStringLiteral("Message %1").arg(i)
                           && s.rows.size() == 1
                           && s.rows[0].channelName == QStringLiteral("Channel %1").arg(i);
    }
    CHECK(everyChannelHome);

    // A 2.0 that takes no plan is sent none; the label store as before.
    Configuration few;
    build(few, labelStoreTarget(), 3);
    const MappingResult mrFew = mapToDevice(few);
    RT_REQUIRE(mrFew.ok());
    LabelStoreUnit plain;
    FakeDeviceLink plainLink([&plain](quint8 c, const QByteArray &p) { return plain.answer(c, p); });
    CHECK(runLabelTransfer(
        ConfigTransfer::send(&plainLink, tablesForUnit(mrFew.tables, labelStoreTarget()), true),
        &error));
    CHECK(!plainLink.sentAny(CMD_STAGE_PLAN));
    // ...and its channels name their messages in nine bits.
    bool narrowNone = true;
    for (const CanSignalConfig &s : mrFew.tables.signalConfigs)
        narrowNone = narrowNone && (s.msg_and_flags & SIG_MSG_HI_MASK) == 0;
    CHECK(narrowNone);

    // That document sent to the unit that takes a plan: its channels in the
    // unit's twelve-bit form, every one bound where it was.
    const DeviceTables wide = tablesForUnit(mrFew.tables, cap);
    bool rebound = wide.capacity.plansTables();
    for (int i = 0; i < mrFew.tables.signalConfigs.size(); ++i)
        rebound = rebound
                  && sigMsgIdx(wide.signalConfigs[i], true) == sigMsgIdx(mrFew.tables.signalConfigs[i]);
    CHECK(rebound);
    // And the other way: twelve-bit tables to a 1.x are nine bits again.
    const DeviceTables narrow = tablesForUnit(tablesForUnit(mrFew.tables, cap), DeviceCapacity::builtIn());
    bool unbound = !narrow.capacity.plansTables();
    for (int i = 0; i < mrFew.tables.signalConfigs.size(); ++i)
        unbound = unbound
                  && narrow.signalConfigs[i].msg_and_flags == mrFew.tables.signalConfigs[i].msg_and_flags;
    CHECK(unbound);

    // A unit with less working memory: the fit check says so before a frame
    // goes, and the unit itself refuses the plan right after its CLEAR, its
    // running configuration untouched.
    PlanUnit tight;
    tight.report.plan.arenaBytes = 20000;
    const QStringList over = tablesExceeding(mr.tables, tight.report);
    CHECK(over.size() == 1 && over[0].contains(QStringLiteral("working memory")));
    FakeDeviceLink tightLink([&tight](quint8 c, const QByteArray &p) { return tight.answer(c, p); });
    CHECK(!runLabelTransfer(ConfigTransfer::send(&tightLink, tablesForUnit(mr.tables, tight.report),
                                                 true, {}, /*saveToFlash=*/true),
                            &error));
    CHECK(error.contains(QStringLiteral("Declaring the configuration's tables")));
    // What a real link says of the refusal (the fake one answers "NACK").
    CHECK(DeviceLink::errorCodeText(ERR_NO_ROOM)
          == QStringLiteral("the configuration does not fit the device (0x09)"));
    CHECK(!tightLink.sentAny(CMD_WRITE_MSG_CFG) && !tightLink.sentAny(CMD_SAVE_TO_FLASH));

    // The plans' read classification, with GET_USAGE in the Get.
    CHECK(ConfigTransfer::planClassificationFaultForTest(false, cap).isEmpty());
    CHECK(ConfigTransfer::planClassificationFaultForTest(true, cap).isEmpty());
    const auto getPlan = ConfigTransfer::planGetRequestsForTest(cap);
    CHECK(getPlan.size() > 1 && getPlan[1].first == CMD_GET_USAGE);
    bool readsBeforeUsage = false; // the table reads come from its reply
    for (const auto &r : getPlan)
        readsBeforeUsage = readsBeforeUsage || r.first == CMD_READ_MSG_CFG;
    CHECK(!readsBeforeUsage);
}

// Any channel kept across power cycles (phase 4, step 3a): the document lists
// it, the mapper flags its record for a target that keeps channels and warns
// for one that does not, the fit check counts it as the unit does, a Get lists
// it again, a rename carries it, and a file keeps it.
static void testRetainedChannels()
{
    DeviceCapacity keeps = planTarget();
    keeps.retainedChannels = true;
    keeps.retainedValues = 349;
    const auto build = [](Configuration &c, const DeviceCapacity &target) {
        c.setCapacity(target);
        c.bus[0].enabled = true;
        CommsSection rx;
        rx.name = QStringLiteral("Engine");
        rx.device = SectionDevice::ReceiveMessage;
        rx.baseAddress = 0x100;
        rx.messageLengthBytes = 8;
        rx.alignment = SectionAlignment::WordSwap;
        CommsChannelRow a;
        a.channelName = QStringLiteral("Odometer");
        a.startBit = 0;
        a.bitLength = 16;
        CommsChannelRow b = a;
        b.channelName = QStringLiteral("Speed");
        b.startBit = 16;
        rx.rows.append(a);
        rx.rows.append(b);
        c.bus[0].sections.append(rx);
    };
    Configuration cfg;
    build(cfg, keeps);
    CHECK(cfg.setRetainedChannel(QStringLiteral("odometer"), true));
    CHECK(!cfg.setRetainedChannel(QStringLiteral("Odometer"), true)); // already listed
    CHECK(cfg.isRetainedChannel(QStringLiteral(" ODOMETER ")));
    CHECK(cfg.setRetainedChannel(QStringLiteral("Not Mapped"), true)); // nothing to keep
    const MappingResult mr = mapToDevice(cfg);
    RT_REQUIRE(mr.ok());
    const int odo = mr.channelToSignal.value(QStringLiteral("odometer"), -1);
    const int spd = mr.channelToSignal.value(QStringLiteral("speed"), -1);
    RT_REQUIRE(odo >= 0 && spd >= 0);
    CHECK(sigRetain(mr.tables.signalConfigs[odo]) && !sigRetain(mr.tables.signalConfigs[spd]));
    CHECK(retainedValuesOf(mr.tables) == 1);
    // The flag is bit 31 alone: the record is otherwise what it was.
    Configuration unkept;
    build(unkept, keeps);
    const MappingResult mr0 = mapToDevice(unkept);
    RT_REQUIRE(mr0.ok() && mr0.tables.signalConfigs.size() == mr.tables.signalConfigs.size());
    CHECK(mr.tables.signalConfigs[odo].bits == (mr0.tables.signalConfigs[odo].bits | SIG_BITS_RETAIN));
    CHECK(std::memcmp(&mr.tables.signalConfigs[spd], &mr0.tables.signalConfigs[spd],
                      sizeof(CanSignalConfig))
          == 0);

    // A target that keeps none: no flag, and a warning that names the count.
    Configuration old;
    build(old, DeviceCapacity::builtIn());
    old.setRetainedChannel(QStringLiteral("Odometer"), true);
    const MappingResult mr1 = mapToDevice(old);
    RT_REQUIRE(mr1.ok());
    bool flagged = false;
    for (const CanSignalConfig &s : mr1.tables.signalConfigs)
        flagged = flagged || sigRetain(s);
    bool warned = false;
    for (const QString &w : mr1.warnings)
        warned = warned || (w.startsWith(QStringLiteral("1 channel(s) are set to keep their value"))
                            && w.contains(QStringLiteral("CAN Triple 2.0")));
    CHECK(!flagged && warned);

    // The fit check counts it with the Preserve counters and integrators.
    // A unit that keeps one value: the one kept channel fits, two do not.
    DeviceCapacity tiny = keeps;
    tiny.retainedValues = 1;
    CHECK(tablesExceeding(mr.tables, tiny).isEmpty());
    DeviceTables two = mr.tables;
    sigSetRetain(two.signalConfigs[spd], true);
    const QStringList over = tablesExceeding(two, tiny);
    CHECK(over.size() == 1
          && over[0].startsWith(QStringLiteral("2 values kept across power cycles")));

    // A Get lists it again, from the record's flag.
    Configuration back;
    mapFromDevice(mr.tables, back);
    CHECK(back.isRetainedChannel(QStringLiteral("Odometer"))
          && !back.isRetainedChannel(QStringLiteral("Speed")));

    // A rename carries it; a file keeps it; a document keeping none writes no key.
    cfg.renameChannelReferences(QStringLiteral("Odometer"), QStringLiteral("Total Distance"));
    CHECK(cfg.isRetainedChannel(QStringLiteral("Total Distance"))
          && !cfg.isRetainedChannel(QStringLiteral("Odometer")));
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("kept.ct3"));
    QString error;
    CHECK(cfg.saveToFile(path, &error));
    Configuration loaded;
    CHECK(loaded.loadFromFile(path, &error));
    CHECK(loaded.isRetainedChannel(QStringLiteral("Total Distance"))
          && loaded.isRetainedChannel(QStringLiteral("Not Mapped")));
    const QString plainPath = dir.filePath(QStringLiteral("plain.ct3"));
    CHECK(unkept.saveToFile(plainPath, &error));
    QFile plainFile(plainPath);
    CHECK(plainFile.open(QIODevice::ReadOnly)
          && !plainFile.readAll().contains(QByteArrayLiteral("retainedChannels")));
}

// A Send to a unit that is not the document's target (unit_target.h): the
// configuration is judged again against the unit. What the unit cannot run is
// a problem, what comes out differently there a change, and a unit that IS the
// target is no check at all. The document is left exactly as it was.
static void testUnitTarget()
{
    DeviceCapacity cap20 = labelStoreTarget();
    cap20.crc8Features = CAPACITY_CRC8_WHOLE_ID | CAPACITY_CRC8_DATA_RUNS;
    cap20.canFeatures = CAPACITY_CAN_FAST_DATA;
    cap20.label = QStringLiteral("device on COM43");
    const DeviceCapacity x1 = DeviceCapacity::builtIn();
    const auto says = [](const QStringList &lines, const QString &what) {
        for (const QString &line : lines)
            if (line.contains(what))
                return true;
        return false;
    };

    // A document made for the 2.0 whose only 2.0 thing is its names' length.
    const auto build = [](Configuration &c, const DeviceCapacity &target, const QString &msg,
                          const QString &chan) {
        c.setCapacity(target);
        c.bus[0].enabled = true;
        CommsSection rx;
        rx.name = msg;
        rx.device = SectionDevice::ReceiveMessage;
        rx.baseAddress = 0x120;
        rx.messageLengthBytes = 8;
        rx.alignment = SectionAlignment::WordSwap;
        CommsChannelRow row;
        row.channelName = chan;
        row.startBit = 0;
        row.bitLength = 16;
        rx.rows.append(row);
        c.bus[0].sections.append(rx);
    };
    Configuration named;
    build(named, cap20, QStringLiteral("Anti-lock Brake Module Status"), // 29 bytes
          QStringLiteral("Front Left Wheel Speed Sensor 01"));            // 32 bytes

    // The unit IS the target: no check. The label says where the numbers came
    // from, not what they are.
    DeviceCapacity same = cap20;
    same.label = QStringLiteral("device on COM7");
    same.reported = false;
    UnitTargetCheck c = checkUnitTarget(named, same, mapToDevice);
    CHECK(!c.differs && c.problems.isEmpty() && c.changes.isEmpty());

    // To a CAN Triple: two names come out shorter, and nothing is refused.
    named.setDirty(false);
    c = checkUnitTarget(named, x1, mapToDevice);
    CHECK(c.differs && c.problems.isEmpty());
    CHECK(c.changes.size() == 2);
    CHECK(says(c.changes,
               QStringLiteral("'Front Left Wheel Speed Sensor 01' is longer than the 31-byte")));
    CHECK(says(c.changes,
               QStringLiteral("'Anti-lock Brake Module Status' is longer than the 17-byte")));
    // ...and the document is as it was: its own target, not made dirty.
    CHECK(named.capacity().sameTarget(cap20) && named.capacity().label == cap20.label);
    CHECK(!named.isDirty());

    // Using what only the 2.0 has, a CAN FD data phase of 5 Mbit/s: refused on
    // a CAN Triple, in Check Channels' words.
    Configuration fast;
    build(fast, cap20, QStringLiteral("Short"), QStringLiteral("Speed"));
    fast.bus[0].rateKbps = 500;
    fast.bus[0].dataRateKbps = 5000;
    c = checkUnitTarget(fast, x1, mapToDevice);
    CHECK(c.differs && says(c.problems, QStringLiteral("needs a CAN Triple 2.0")));
    CHECK(checkUnitTarget(fast, cap20, mapToDevice).problems.isEmpty());
    // The same layout with one feature fewer (a 2.0 build from before its fast
    // data rates) is not the target either, and refuses the same.
    DeviceCapacity slow = cap20;
    slow.canFeatures = 0;
    CHECK(slow.sameLayout(cap20));
    c = checkUnitTarget(fast, slow, mapToDevice);
    CHECK(c.differs && says(c.problems, QStringLiteral("CAN FD data rate of 5")));

    // A CAN Triple's document to a 2.0: other firmware, and nothing in it comes
    // out differently there.
    Configuration plain;
    build(plain, x1, QStringLiteral("Engine"), QStringLiteral("Engine RPM"));
    c = checkUnitTarget(plain, cap20, mapToDevice);
    CHECK(c.differs && c.problems.isEmpty() && c.changes.isEmpty());

    CHECK(targetName(cap20) == QStringLiteral("device on COM43"));
    CHECK(targetName(x1) == QStringLiteral("this program's built-in numbers"));
}

// A CAN Triple 2.0 keeps every name in its label store, 32 bytes of each: the
// mapper fills the lists to that, a Send writes the 2.0's shorter records and
// then the names (and verifies both), a Get reads them back into a document
// that has every name whole, and a 1.x is sent what it has always been sent.
// Names cross between the two formats in both directions.
static void testLabelStore()
{
    const DeviceCapacity cap20 = labelStoreTarget();
    CHECK(cap20.labelsApart() && cap20.channelNameBytes() == 32 && cap20.messageNameBytes() == 32);

    // Every name past what a CAN Triple (1.x) keeps: a 32-byte channel name
    // (31 there), a 29-byte message name and a 26-byte relay name with an
    // accent (17 there), and a 33-byte name whose 32nd byte starts a two-byte
    // character, which the 2.0 keeps as the 31 bytes before it.
    const QString chan32 = QStringLiteral("Front Left Wheel Speed Sensor 01");
    const QString chanCut = QString::fromUtf8("Oil Temperature Sensor Bank 1 A\xC3\xA9");
    const QString chanKept = QStringLiteral("Oil Temperature Sensor Bank 1 A");
    const QString msgName = QStringLiteral("Anti-lock Brake Module Status");
    const QString relayName = QString::fromUtf8("Relais d'entr\xC3\xA9" "e vers CAN3");
    CHECK(chan32.toUtf8().size() == 32 && chanCut.toUtf8().size() == 33);
    CHECK(msgName.toUtf8().size() == 29 && relayName.toUtf8().size() == 26);

    const auto build = [&](Configuration &c, const DeviceCapacity &target) {
        c.setCapacity(target);
        c.bus[0].enabled = true;
        c.bus[1].enabled = true;
        CommsSection rx;
        rx.name = msgName;
        rx.device = SectionDevice::ReceiveMessage;
        rx.baseAddress = 0x120;
        rx.messageLengthBytes = 8;
        rx.alignment = SectionAlignment::WordSwap;
        CommsChannelRow a;
        a.channelName = chan32;
        a.startBit = 0;
        a.bitLength = 16;
        CommsChannelRow b = a;
        b.channelName = chanCut;
        b.startBit = 16;
        rx.rows.append(a);
        rx.rows.append(b);
        c.bus[0].sections.append(rx);
        CommsSection relay;
        relay.name = relayName;
        relay.device = SectionDevice::MessageRelay;
        relay.baseAddress = 0x300;
        relay.relayBitmask = 0x7FF;
        relay.routeBusMask = 1 << 0;
        c.bus[1].sections.append(relay);
    };

    // ---- the mapper: every name whole for the 2.0, the 1.x's fields as ever ----
    Configuration cfg;
    build(cfg, cap20);
    const MappingResult mr = mapToDevice(cfg);
    RT_REQUIRE(mr.ok());
    RT_REQUIRE(mr.tables.messages.size() == 1 && mr.tables.relays.size() == 1);
    RT_REQUIRE(mr.tables.messageLabels.size() == 1 && mr.tables.relayLabels.size() == 1);
    RT_REQUIRE(mr.tables.signalLabels.size() == mr.tables.signalConfigs.size());
    const int a = mr.channelToSignal.value(chan32.toLower(), -1);
    const int b = mr.channelToSignal.value(chanCut.toLower(), -1);
    RT_REQUIRE(a >= 0 && b >= 0);
    CHECK(mr.tables.messageLabels[0] == msgName.toUtf8());
    CHECK(mr.tables.relayLabels[0] == relayName.toUtf8());
    CHECK(mr.tables.signalLabels[a] == chan32.toUtf8());
    CHECK(mr.tables.signalLabels[b] == chanKept.toUtf8());
    bool warnedCut = false; // the one name that comes back shorter says so
    for (const QString &w : mr.warnings)
        warnedCut = warnedCut
                    || (w.contains(QStringLiteral("32-byte device label")) && w.contains(chanKept));
    CHECK(warnedCut);

    Configuration old;
    build(old, DeviceCapacity::builtIn());
    const MappingResult mr1 = mapToDevice(old);
    RT_REQUIRE(mr1.ok() && mr1.tables.messages.size() == 1 && mr1.tables.relays.size() == 1);
    const auto field = [](const char *f, size_t size) {
        return QByteArray(f, int(qstrnlen(f, size)));
    };
    CHECK(field(mr1.tables.messages[0].label, sizeof(mr1.tables.messages[0].label))
          == msgName.toUtf8().left(17));
    CHECK(mr1.tables.messageLabels.value(0) == msgName.toUtf8().left(17));

    // ---- a Send's frames: the 2.0's record sizes, then every name ----
    const auto planOf = [](const DeviceTables &t, int budget = int(MAX_TX_PAYLOAD)) {
        return ConfigTransfer::planInstallFrames(t, {}, 7, QStringLiteral("Names"), budget);
    };
    // Every frame of `cmd` holds whole records of `bytes`, and there are some.
    const auto recordsExact = [](const QList<PlannedFrame> &frames, quint8 cmd, int bytes) {
        int seen = 0;
        for (const PlannedFrame &f : frames) {
            if (f.cmd != cmd)
                continue;
            const int count = quint8(f.payload[2]) | quint8(f.payload[3]) << 8;
            if (f.payload.size() != 4 + count * bytes)
                return false;
            seen += count;
        }
        return seen > 0;
    };
    // The records `cmd` writes, back to back (a plan writes a table in order).
    const auto recordsOf = [](const QList<PlannedFrame> &frames, quint8 cmd) {
        QByteArray all;
        for (const PlannedFrame &f : frames)
            if (f.cmd == cmd)
                all += f.payload.mid(4);
        return all;
    };
    // The names a plan writes for `kind`, in slot order; empty if any frame is
    // malformed or out of order.
    const auto namesIn = [](const QList<PlannedFrame> &frames, quint8 kind) {
        QVector<QByteArray> out;
        for (const PlannedFrame &f : frames) {
            if (f.cmd != CMD_WRITE_LABELS || quint8(f.payload[0]) != kind)
                continue;
            const int start = quint8(f.payload[1]) | quint8(f.payload[2]) << 8;
            const int count = quint8(f.payload[3]) | quint8(f.payload[4]) << 8;
            if (f.payload.size() != 5 + count * LABEL_STORE_BYTES || start != out.size())
                return QVector<QByteArray>();
            for (int i = 0; i < count; ++i) {
                const char *slot = f.payload.constData() + 5 + i * LABEL_STORE_BYTES;
                out.append(QByteArray(slot, int(qstrnlen(slot, LABEL_STORE_BYTES))));
            }
        }
        return out;
    };
    const QList<PlannedFrame> plan20 = planOf(mr.tables);
    CHECK(recordsExact(plan20, CMD_WRITE_MSG_CFG, V2_MESSAGE_BYTES));
    CHECK(recordsExact(plan20, CMD_WRITE_SIG_CFG, V2_SIGNAL_BYTES));
    CHECK(recordsExact(plan20, CMD_WRITE_RELAY_CFG, V2_RELAY_BYTES));
    CHECK(namesIn(plan20, LABEL_KIND_MESSAGE) == QVector<QByteArray>{msgName.toUtf8()});
    CHECK(namesIn(plan20, LABEL_KIND_RELAY) == QVector<QByteArray>{relayName.toUtf8()});
    CHECK(namesIn(plan20, LABEL_KIND_SIGNAL) == mr.tables.signalLabels);
    // A sealed package's smaller frames: every one inside its budget, and the
    // same names.
    const QList<PlannedFrame> sealed20 = planOf(mr.tables, 200);
    bool inBudget = true;
    for (const PlannedFrame &f : sealed20)
        inBudget = inBudget && f.payload.size() <= 200;
    CHECK(inBudget);
    CHECK(namesIn(sealed20, LABEL_KIND_SIGNAL) == mr.tables.signalLabels);
    // A 1.x takes whole records and nothing apart: it has no label store.
    const QList<PlannedFrame> plan1 = planOf(mr1.tables);
    CHECK(recordsExact(plan1, CMD_WRITE_MSG_CFG, int(sizeof(CanMessageConfig))));
    CHECK(recordsExact(plan1, CMD_WRITE_SIG_CFG, int(sizeof(CanSignalConfig))));
    CHECK(recordsExact(plan1, CMD_WRITE_RELAY_CFG, int(sizeof(RelayConfig))));
    bool labelsTo1x = false;
    for (const PlannedFrame &f : plan1)
        labelsTo1x = labelsTo1x || f.cmd == CMD_WRITE_LABELS;
    CHECK(!labelsTo1x);

    // ---- a Send and a Get through the Manager's own transfer ----
    LabelStoreUnit unit;
    FakeDeviceLink link([&unit](quint8 cmd, const QByteArray &p) { return unit.answer(cmd, p); });
    QString error;
    CHECK(runLabelTransfer(ConfigTransfer::send(&link, mr.tables, /*verify=*/true), &error));
    if (!error.isEmpty())
        std::printf("      send: %s\n", qPrintable(error));
    CHECK(unit.labelWrites >= 3 && link.sentAny(CMD_READ_LABELS)); // written, then verified
    DeviceTables got;
    CHECK(runLabelTransfer(ConfigTransfer::get(&link, nullptr, cap20), &error, &got));
    if (!error.isEmpty())
        std::printf("      get: %s\n", qPrintable(error));
    // A slot per record over each table's range, as the records are read.
    RT_REQUIRE(got.messageLabels.size() == cap20.capacityOf(DeviceTable::Messages));
    RT_REQUIRE(got.signalLabels.size() == cap20.capacityOf(DeviceTable::Signals));
    RT_REQUIRE(got.relayLabels.size() == cap20.capacityOf(DeviceTable::Relays));
    RT_REQUIRE(got.messages.size() == got.messageLabels.size());
    CHECK(got.messageLabels[0] == msgName.toUtf8() && got.relayLabels[0] == relayName.toUtf8());
    CHECK(got.signalLabels[a] == chan32.toUtf8() && got.signalLabels[b] == chanKept.toUtf8());
    CHECK(got.signalLabels.value(mr.tables.signalConfigs.size()).isEmpty());
    // The records come back without names — those are the label store's — and
    // with everything else as sent.
    CHECK(field(got.messages[0].label, sizeof(got.messages[0].label)).isEmpty());
    CHECK(got.messages[0].can_id == mr.tables.messages[0].can_id);
    CHECK(std::memcmp(reinterpret_cast<const char *>(&got.signalConfigs[a]) + V2_SIGNAL_AT,
                      reinterpret_cast<const char *>(&mr.tables.signalConfigs[a]) + V2_SIGNAL_AT,
                      size_t(V2_SIGNAL_BYTES))
          == 0);
    Configuration back;
    mapFromDevice(got, back);
    CHECK(back.capacity().labelsApart());
    bool sawMsg = false, sawRelay = false, saw32 = false, sawKept = false;
    for (const CommsSection &s : back.bus[0].sections) {
        sawMsg = sawMsg || s.name == msgName;
        for (const CommsChannelRow &row : s.rows) {
            saw32 = saw32 || row.channelName == chan32;
            sawKept = sawKept || row.channelName == chanKept;
        }
    }
    for (const CommsSection &s : back.bus[1].sections)
        sawRelay = sawRelay || (s.isRelay() && s.name == relayName);
    CHECK(sawMsg);
    CHECK(sawRelay);
    CHECK(saw32);
    CHECK(sawKept);

    // A chunk of names the unit refuses costs those names, not the Get: the
    // chunks after it are still read, and the refused one reads as no names.
    // (A Get reads 63 names a request: channel slots 63..125 are the second.)
    {
        QByteArray &channelNames = unit.names[LABEL_KIND_SIGNAL];
        const auto place = [&channelNames](int slot, const QByteArray &name) {
            const int end = (slot + 1) * LABEL_STORE_BYTES;
            if (channelNames.size() < end)
                channelNames.append(end - int(channelNames.size()), '\0');
            channelNames.replace(slot * LABEL_STORE_BYTES, int(name.size()), name);
        };
        place(70, QByteArrayLiteral("Inside The Refused Chunk"));
        place(130, QByteArrayLiteral("Past The Refused Chunk"));
        unit.refuseSignalNamesAt = 63;
        DeviceTables gapped;
        CHECK(runLabelTransfer(ConfigTransfer::get(&link, nullptr, cap20), &error, &gapped));
        if (!error.isEmpty())
            std::printf("      get with a refused chunk: %s\n", qPrintable(error));
        unit.refuseSignalNamesAt = -1;
        RT_REQUIRE(gapped.signalLabels.size() == cap20.capacityOf(DeviceTable::Signals));
        CHECK(gapped.signalLabels[a] == chan32.toUtf8());
        CHECK(gapped.signalLabels[70].isEmpty());
        CHECK(gapped.signalLabels[130] == QByteArrayLiteral("Past The Refused Chunk"));
    }

    // A name the unit holds wrongly fails the read-back, before the commit.
    LabelStoreUnit liar;
    FakeDeviceLink liarLink([&liar](quint8 cmd, const QByteArray &p) { return liar.answer(cmd, p); });
    liarLink.beforeEach = [&liar](quint8 cmd, const QByteArray &) {
        if (cmd == CMD_READ_LABELS && !liar.names[LABEL_KIND_RELAY].isEmpty())
            liar.names[LABEL_KIND_RELAY][0] = 'X';
    };
    CHECK(!runLabelTransfer(ConfigTransfer::send(&liarLink, mr.tables, /*verify=*/true), &error));
    CHECK(error.contains(QStringLiteral("relay names"))
          && error.contains(QStringLiteral("does not match")));
    CHECK(!liarLink.sentAny(CMD_SAVE_TO_FLASH));
    // And the model is the 2.0 it stands for: a 1.x's whole records are refused.
    LabelStoreUnit strict;
    FakeDeviceLink strictLink(
        [&strict](quint8 cmd, const QByteArray &p) { return strict.answer(cmd, p); });
    CHECK(!runLabelTransfer(ConfigTransfer::send(&strictLink, mr1.tables, /*verify=*/false),
                            &error));
    CHECK(error.contains(QStringLiteral("Sending messages")));

    // ---- names between the two formats (settleLabels) ----
    // Tables read from a 1.x have their names in the records alone: sent to a
    // 2.0, its label store gets the names those fields hold.
    DeviceTables from1x = mr1.tables;
    from1x.messageLabels.clear();
    from1x.signalLabels.clear();
    from1x.relayLabels.clear();
    from1x.capacity = cap20;
    const QList<PlannedFrame> to20 = planOf(from1x);
    CHECK(namesIn(to20, LABEL_KIND_MESSAGE) == QVector<QByteArray>{msgName.toUtf8().left(17)});
    CHECK(namesIn(to20, LABEL_KIND_RELAY) == QVector<QByteArray>{relayName.toUtf8().left(17)});
    CHECK(namesIn(to20, LABEL_KIND_SIGNAL).value(a) == chan32.toUtf8().left(31));
    // Tables read from a 2.0 have them in the lists alone: sent to a 1.x, the
    // records' fields carry them, each clipped to its field on a character
    // boundary.
    DeviceTables from20 = mr.tables;
    for (CanMessageConfig &m : from20.messages)
        std::memset(m.label, 0, sizeof(m.label));
    for (CanSignalConfig &s : from20.signalConfigs)
        std::memset(s.label, 0, sizeof(s.label));
    for (RelayConfig &r : from20.relays)
        std::memset(r.label, 0, sizeof(r.label));
    from20.messageLabels[0] = QByteArray("ABCDEFGHIJKLMNOP\xC3\xA9"); // byte 17 splits the é
    from20.capacity = DeviceCapacity::builtIn();
    const QList<PlannedFrame> to1x = planOf(from20);
    const QByteArray msgs = recordsOf(to1x, CMD_WRITE_MSG_CFG);
    const QByteArray sigs = recordsOf(to1x, CMD_WRITE_SIG_CFG);
    const QByteArray rels = recordsOf(to1x, CMD_WRITE_RELAY_CFG);
    RT_REQUIRE(msgs.size() == int(sizeof(CanMessageConfig)) && rels.size() == int(sizeof(RelayConfig)));
    RT_REQUIRE(sigs.size() == mr.tables.signalConfigs.size() * int(sizeof(CanSignalConfig)));
    CanMessageConfig m1{};
    std::memcpy(&m1, msgs.constData(), sizeof(m1));
    RelayConfig r1{};
    std::memcpy(&r1, rels.constData(), sizeof(r1));
    CanSignalConfig sa{}, sb{};
    std::memcpy(&sa, sigs.constData() + a * int(sizeof(CanSignalConfig)), sizeof(sa));
    std::memcpy(&sb, sigs.constData() + b * int(sizeof(CanSignalConfig)), sizeof(sb));
    CHECK(field(m1.label, sizeof(m1.label)) == QByteArray("ABCDEFGHIJKLMNOP"));
    CHECK(field(r1.label, sizeof(r1.label)) == relayName.toUtf8().left(17));
    CHECK(field(sa.label, sizeof(sa.label)) == chan32.toUtf8().left(31));
    CHECK(field(sb.label, sizeof(sb.label)) == chanKept.toUtf8());

    // ---- a Send takes the UNIT's form, whatever the document targets ----
    // (tablesForUnit: the Send command, a package installed unsealed, and the
    // update window's restore.) A document for a CAN Triple goes to this 2.0
    // with its names apart, as far as that document kept them...
    CHECK(!tablesForUnit(mr.tables, DeviceCapacity::builtIn()).capacity.labelsApart());
    CHECK(tablesForUnit(mr1.tables, cap20).capacity.labelsApart());
    const int a1 = mr1.channelToSignal.value(chan32.toLower(), -1);
    RT_REQUIRE(a1 >= 0);
    LabelStoreUnit retarget;
    FakeDeviceLink retargetLink(
        [&retarget](quint8 cmd, const QByteArray &p) { return retarget.answer(cmd, p); });
    CHECK(runLabelTransfer(
        ConfigTransfer::send(&retargetLink, tablesForUnit(mr1.tables, cap20), /*verify=*/true),
        &error));
    DeviceTables back1;
    CHECK(runLabelTransfer(ConfigTransfer::get(&retargetLink, nullptr, cap20), &error, &back1));
    CHECK(back1.messageLabels.value(0) == msgName.toUtf8().left(17));
    CHECK(back1.signalLabels.value(a1) == chan32.toUtf8().left(31));
    // ...and a 2.0 document's tables, put in a CAN Triple's form, are whole
    // records with the names in them and nothing sent apart.
    const QList<PlannedFrame> for1x = planOf(tablesForUnit(mr.tables, DeviceCapacity::builtIn()));
    CHECK(recordsExact(for1x, CMD_WRITE_SIG_CFG, int(sizeof(CanSignalConfig))));
    bool apartTo1x = false;
    for (const PlannedFrame &f : for1x)
        apartTo1x = apartTo1x || f.cmd == CMD_WRITE_LABELS;
    CHECK(!apartTo1x);
    const QByteArray msgs1x = recordsOf(for1x, CMD_WRITE_MSG_CFG);
    RT_REQUIRE(msgs1x.size() == int(sizeof(CanMessageConfig)));
    CanMessageConfig m1x{};
    std::memcpy(&m1x, msgs1x.constData(), sizeof(m1x));
    CHECK(field(m1x.label, sizeof(m1x.label)) == msgName.toUtf8().left(17));

    // ---- the plans' read classification, with the label reads in them ----
    CHECK(ConfigTransfer::planClassificationFaultForTest(false, cap20).isEmpty());
    CHECK(ConfigTransfer::planClassificationFaultForTest(true, cap20).isEmpty());
}

// The CAN Triple 2.0's CRC8: a 64-byte CAN FD message whose checksum is the
// whole identifier plus runs of frame bytes in both directions, stamped into
// byte 40. Offered only where the target states it: a 2.0 target maps it and
// reads it back unchanged; a 1.x target refuses every part of it by name, at
// Check Channels and at the mapper.
static void testTransmitCrc8Fd()
{
    DeviceCapacity cap20 = DeviceCapacity::builtIn();
    cap20.crc8Features = CAPACITY_CRC8_WHOLE_ID | CAPACITY_CRC8_DATA_RUNS;
    cap20.tables[int(DeviceTable::Crc8)].capacity = 100;
    cap20.reported = true;
    cap20.label = QStringLiteral("a CAN Triple 2.0");
    CHECK(cap20.crc8WholeId() && cap20.crc8DataRuns() && cap20.crc8MaxByte() == 63);
    CHECK(DeviceCapacity::builtIn().crc8MaxByte() == 7 && !DeviceCapacity::builtIn().crc8DataRuns());

    CommsSection sec;
    sec.name = QStringLiteral("FD Stamped");
    sec.device = SectionDevice::TransmitCrc8;
    sec.fd = true;
    sec.baseAddress = 0x18DAF110;
    sec.extended = true;
    sec.messageLengthBytes = 64;
    sec.transmitRateHz = 50;
    CommsChannelRow row;
    row.channelName = QStringLiteral("FD Counter");
    row.startBit = 0;
    row.bitLength = 8;
    row.dbcType = int(DbcType::Unsigned);
    row.dbcFactor = 1.0;
    sec.rows.append(row);
    sec.crcChannel = QStringLiteral("FD CRC");
    sec.crcByteLocation = 40;
    sec.crcPolynomial = 0x2F;
    sec.crcInitValue = 0xFF;
    sec.crcFinalXor = 0xFF;
    CommsSection::CrcElement idAll{CommsSection::CrcElement::IdAll, 0};
    CommsSection::CrcElement up{CommsSection::CrcElement::DataRun, 0};
    up.last = 63;
    CommsSection::CrcElement down{CommsSection::CrcElement::DataRun, 63};
    down.last = 41;
    CommsSection::CrcElement idLsb{CommsSection::CrcElement::IdAll, 3};
    idLsb.lsbFirst = true;
    sec.crcElements = {idAll, up, down, idLsb, {CommsSection::CrcElement::Data, 50}};

    // One CAN FD bus holding one section, sized against `target`.
    const auto build = [](Configuration &c, const DeviceCapacity &target, const CommsSection &s) {
        c.bus[0].enabled = true;
        c.bus[0].rateKbps = 500;
        c.bus[0].dataRateKbps = 2000;
        c.setCapacity(target);
        c.bus[0].sections.append(s);
    };
    Configuration cfg;
    build(cfg, cap20, sec);

    const auto crcIssues = [](const Configuration &c, ValidationIssue::Severity severity) {
        QStringList out;
        for (const ValidationIssue &vi : validateConfiguration(c))
            if (vi.severity == severity && vi.message.contains(QStringLiteral("CAN Triple 2.0")))
                out.append(vi.message);
        return out;
    };
    CHECK(crcIssues(cfg, ValidationIssue::Error).isEmpty()); // the 2.0 runs all of it

    // ---- the device tables: the wire's spelling of each element ----
    const MappingResult mr = mapToDevice(cfg);
    CHECK(mr.ok());
    CHECK(mr.tables.crc8.size() == 1);
    if (mr.tables.crc8.size() == 1) {
        const Crc8Config &cc = mr.tables.crc8[0];
        CHECK(cc.byte_location == 40);
        CHECK(cc.element_count == 5);
        CHECK(cc.elem_type[0] == CRC8_ELEM_ID_ALL && cc.elem_value[0] == 0);
        CHECK(cc.elem_type[1] == (CRC8_ELEM_DATA_RUN | 0) && cc.elem_value[1] == 63);
        CHECK(cc.elem_type[2] == (CRC8_ELEM_DATA_RUN | 63) && cc.elem_value[2] == 41);
        CHECK(cc.elem_type[3] == CRC8_ELEM_ID_ALL
              && cc.elem_value[3] == (CRC8_IDALL_LSB_FIRST | 3));
        CHECK(cc.elem_type[4] == CRC8_ELEM_DATA && cc.elem_value[4] == 50);
    }

    // ---- a Get restores the recipe as it was written ----
    const auto sameRecipe = [](const CommsSection &a, const CommsSection &b) {
        if (a.crcByteLocation != b.crcByteLocation || a.crcElements.size() != b.crcElements.size())
            return false;
        for (int e = 0; e < a.crcElements.size(); ++e) {
            const auto &x = a.crcElements[e], &y = b.crcElements[e];
            if (x.type != y.type || x.value != y.value
                || (x.type == CommsSection::CrcElement::DataRun && x.last != y.last)
                || (x.type == CommsSection::CrcElement::IdAll && x.lsbFirst != y.lsbFirst))
                return false;
        }
        return true;
    };
    Configuration back;
    mapFromDevice(mr.tables, back);
    CHECK(back.bus[0].sections.size() == 1);
    if (back.bus[0].sections.size() == 1)
        CHECK(sameRecipe(back.bus[0].sections[0], sec));

    // ---- the .ct3: the recipe and the target's CRC8 features survive ----
    QTemporaryFile file;
    CHECK(file.open());
    const QString path = file.fileName();
    file.close();
    QString error;
    CHECK(cfg.saveToFile(path, &error));
    Configuration loaded;
    CHECK(loaded.loadFromFile(path, &error));
    CHECK(loaded.capacity().crc8Features == cap20.crc8Features);
    CHECK(loaded.bus[0].sections.size() == 1);
    if (loaded.bus[0].sections.size() == 1) {
        CHECK(sameRecipe(loaded.bus[0].sections[0], sec));
        CHECK(loaded.bus[0].sections[0].toJson() == sec.toJson());
    }

    // ---- a CAN Triple (1.x) target refuses every part of it, by name ----
    Configuration old;
    build(old, DeviceCapacity::builtIn(), sec);
    const QStringList errors = crcIssues(old, ValidationIssue::Error);
    const auto said = [&errors](const QString &what) {
        for (const QString &e : errors)
            if (e.contains(what))
                return true;
        return false;
    };
    CHECK(said(QStringLiteral("CRC byte location 40 is past Byte 7")));
    CHECK(said(QStringLiteral("CRC element 1 feeds the whole identifier")));
    CHECK(said(QStringLiteral("CRC element 2 is a run of frame bytes")));
    CHECK(said(QStringLiteral("CRC element 5 reads frame byte 50, past Byte 7")));
    const MappingResult refused = mapToDevice(old);
    CHECK(!refused.ok());
    CHECK(refused.tables.crc8.isEmpty());
    bool sawNeeds = false;
    for (const QString &e : refused.errors)
        sawNeeds = sawNeeds || e.contains(QStringLiteral("needs a CAN Triple 2.0"));
    CHECK(sawNeeds);

    // ---- a run's own lint: past the message, and a run of only the CRC byte ----
    CommsSection ls = sec;
    ls.messageLengthBytes = 32;
    ls.crcByteLocation = 20;
    CommsSection::CrcElement past{CommsSection::CrcElement::DataRun, 0};
    past.last = 40;
    CommsSection::CrcElement self{CommsSection::CrcElement::DataRun, 20};
    self.last = 20;
    ls.crcElements = {past, self};
    Configuration lint;
    build(lint, cap20, ls);
    bool sawPast = false, sawSelf = false;
    for (const ValidationIssue &vi : validateConfiguration(lint)) {
        sawPast = sawPast || vi.message.contains(QStringLiteral("runs to frame byte 40, past the 32-byte"));
        sawSelf = sawSelf || vi.message.contains(QStringLiteral("a run of only the CRC's own byte"));
    }
    CHECK(sawPast);
    CHECK(sawSelf);
}

static void testTransmitCrc8()
{
    Configuration cfg;
    cfg.bus[0].enabled = true;

    CommsSection plain;
    plain.name = QStringLiteral("Plain TX");
    plain.device = SectionDevice::TransmitMessage;
    plain.alignment = SectionAlignment::WordSwap;
    plain.baseAddress = 0x300;
    plain.messageLengthBytes = 8;
    plain.transmitRateHz = 50;
    CommsChannelRow row;
    row.channelName = QStringLiteral("Counter Out");
    row.startBit = 0;
    row.bitLength = 16;
    row.dbcType = int(DbcType::Unsigned);
    row.dbcFactor = 1.0;
    plain.rows.append(row);
    cfg.bus[0].sections.append(plain);

    CommsSection sec = plain;
    sec.name = QStringLiteral("Stamped TX");
    sec.device = SectionDevice::TransmitCrc8;
    sec.baseAddress = 0x321;
    sec.crcChannel = QStringLiteral("Frame CRC");
    sec.crcByteLocation = 7;
    sec.crcPolynomial = 0x1D; // SAE J1850: 0x1D/0xFF/0xFF
    sec.crcInitValue = 0xFF;
    sec.crcFinalXor = 0xFF;
    sec.crcRefIn = true;
    sec.crcRefOut = true;
    sec.crcElements.append({CommsSection::CrcElement::Id, 0});    // (id >> 0) & 0xFF
    sec.crcElements.append({CommsSection::CrcElement::Data, 2});  // frame byte 2
    sec.crcElements.append({CommsSection::CrcElement::Raw, 0x5A}); // literal
    cfg.bus[0].sections.append(sec);

    // ---- .ct3 round trip: the whole recipe survives save/load ----
    QTemporaryFile file;
    CHECK(file.open());
    const QString path = file.fileName();
    file.close();
    QString error;
    CHECK(cfg.saveToFile(path, &error));
    Configuration loaded;
    CHECK(loaded.loadFromFile(path, &error));
    CHECK(loaded.bus[0].sections.size() == 2);
    if (loaded.bus[0].sections.size() == 2) {
        const CommsSection &s = loaded.bus[0].sections[1];
        CHECK(s.isCrc8());
        CHECK(s.isTransmit()); // a CRC8 section IS a transmit message
        CHECK(s.crcChannel == QStringLiteral("Frame CRC"));
        CHECK(s.crcByteLocation == 7);
        CHECK(s.crcPolynomial == 0x1D);
        CHECK(s.crcInitValue == 0xFF);
        CHECK(s.crcFinalXor == 0xFF);
        CHECK(s.crcRefIn);
        CHECK(s.crcRefOut);
        CHECK(s.crcElements.size() == 3);
        if (s.crcElements.size() == 3) {
            CHECK(s.crcElements[0].type == CommsSection::CrcElement::Id);
            CHECK(s.crcElements[0].value == 0);
            CHECK(s.crcElements[1].type == CommsSection::CrcElement::Data);
            CHECK(s.crcElements[1].value == 2);
            CHECK(s.crcElements[2].type == CommsSection::CrcElement::Raw);
            CHECK(s.crcElements[2].value == 0x5A);
        }
        // Byte-exact, not merely field-equal: re-serialising what was loaded
        // must reproduce the JSON the original produced, or the hex spellings
        // and element encoding are drifting on every save.
        CHECK(s.toJson() == sec.toJson());
        // The ordinary neighbour carries no trace of the feature.
        CHECK(!loaded.bus[0].sections[0].toJson().contains(QStringLiteral("crcChannel")));
    }

    // ---- device round trip: one Crc8Config, bound and restored ----
    const MappingResult mr = mapToDevice(cfg);
    CHECK(mr.ok());
    CHECK(mr.tables.messages.size() == 2);
    if (mr.tables.messages.size() == 2)
        CHECK(mr.tables.messages[1].flags & MSGFLAG_TRANSMIT); // an ordinary transmit record
    CHECK(mr.tables.crc8.size() == 1);
    if (mr.tables.crc8.size() == 1) {
        const Crc8Config &cc = mr.tables.crc8[0];
        CHECK(cc.msg_idx == 1); // the stamped message's own record, not slot 0
        CHECK(cc.flags & CRC8FLAG_ACTIVE);
        CHECK(cc.flags & CRC8FLAG_REF_IN);
        CHECK(cc.flags & CRC8FLAG_REF_OUT);
        CHECK(cc.byte_location == 7);
        CHECK(cc.polynomial == 0x1D);
        CHECK(cc.init_value == 0xFF);
        CHECK(cc.final_xor == 0xFF);
        CHECK(cc.element_count == 3);
        CHECK(cc.elem_type[0] == CRC8_ELEM_ID && cc.elem_value[0] == 0);
        CHECK(cc.elem_type[1] == CRC8_ELEM_DATA && cc.elem_value[1] == 2);
        CHECK(cc.elem_type[2] == CRC8_ELEM_RAW && cc.elem_value[2] == 0x5A);
        CHECK(cc.elem_type[3] == 0 && cc.elem_value[3] == 0); // zero-filled tail
        // dest is the CRC channel's value slot, allocated through the same
        // path a receive row uses — so the monitor's signal map labels it.
        CHECK(cc.dest_signal_idx < mr.tables.signalConfigs.size());
        CHECK(mr.signalToChannel.value(cc.dest_signal_idx) == QStringLiteral("Frame CRC"));
        // Device-written, not message-extracted: the slot stays virtual.
        CHECK(sigMsgIdx(mr.tables.signalConfigs[cc.dest_signal_idx]) == SIG_MSG_NONE);
    }

    Configuration back;
    mapFromDevice(mr.tables, back);
    CHECK(back.bus[0].sections.size() == 2);
    if (back.bus[0].sections.size() == 2) {
        // The flip lands on the stamped message only.
        CHECK(back.bus[0].sections[0].device == SectionDevice::TransmitMessage);
        const CommsSection &s = back.bus[0].sections[1];
        CHECK(s.isCrc8());
        CHECK(s.baseAddress == 0x321);
        CHECK(s.rows.size() == 1);
        CHECK(s.crcChannel == QStringLiteral("Frame CRC"));
        CHECK(s.crcByteLocation == 7);
        CHECK(s.crcPolynomial == 0x1D);
        CHECK(s.crcInitValue == 0xFF);
        CHECK(s.crcFinalXor == 0xFF);
        CHECK(s.crcRefIn);
        CHECK(s.crcRefOut);
        CHECK(s.crcElements.size() == 3);
        if (s.crcElements.size() == 3) {
            CHECK(s.crcElements[0].type == CommsSection::CrcElement::Id);
            CHECK(s.crcElements[1].type == CommsSection::CrcElement::Data);
            CHECK(s.crcElements[1].value == 2);
            CHECK(s.crcElements[2].type == CommsSection::CrcElement::Raw);
            CHECK(s.crcElements[2].value == 0x5A);
        }
    }

    // ---- a hand-edited recipe with no CRC channel refuses to map ----
    // The editor cannot produce one, so this only reaches the mapper from a
    // hand-edited .ct3 — and it must be refused rather than mapped to a rule
    // that stamps the wire and publishes nowhere.
    Configuration blankCh;
    blankCh.bus[0].enabled = true;
    CommsSection noCh = sec;
    noCh.crcChannel.clear();
    blankCh.bus[0].sections.append(noCh);
    const MappingResult refused = mapToDevice(blankCh);
    CHECK(!refused.ok());
    bool sawNoChannel = false;
    for (const QString &e : refused.errors)
        sawNoChannel = sawNoChannel || e.contains(QStringLiteral("no CRC channel"));
    CHECK(sawNoChannel);
    CHECK(refused.tables.crc8.isEmpty()); // refused means not half-mapped

    // ---- capacity: the 21st stamped message is an error naming the limit ----
    Configuration many;
    many.bus[0].enabled = true;
    for (int i = 0; i <= MAX_CRC8_MESSAGES; ++i) {
        CommsSection s2 = sec;
        s2.name = QStringLiteral("Stamped %1").arg(i + 1);
        s2.baseAddress = 0x400 + i;
        many.bus[0].sections.append(s2);
    }
    const MappingResult over = mapToDevice(many);
    CHECK(!over.ok());
    CHECK(over.tables.crc8.size() == MAX_CRC8_MESSAGES);
    bool sawTableFull = false;
    for (const QString &e : over.errors)
        sawTableFull = sawTableFull
                       || e.contains(QStringLiteral("CRC8 table is full (%1)")
                                         .arg(MAX_CRC8_MESSAGES));
    CHECK(sawTableFull);
    bool sawLimitError = false;
    for (const ValidationIssue &vi : validateConfiguration(many))
        sawLimitError = sawLimitError
                        || (vi.severity == ValidationIssue::Error
                            && vi.message.contains(QStringLiteral("at most %1 CRC8")
                                                       .arg(MAX_CRC8_MESSAGES)));
    CHECK(sawLimitError);

    // ---- validation: the stamp-vs-layout lint ----
    // One section, three deliberate mistakes: the CRC byte inside a channel
    // row's span (the stamp overwrites it), a Data element reading the CRC's
    // own byte (pre-stamp value), and one indexing past the frame (feeds 0).
    Configuration lint;
    lint.bus[0].enabled = true;
    CommsSection bad = sec;
    bad.crcByteLocation = 1; // inside Counter Out's bytes 0-1
    bad.crcElements.clear();
    bad.crcElements.append({CommsSection::CrcElement::Data, 1});
    bad.crcElements.append({CommsSection::CrcElement::Data, 12});
    lint.bus[0].sections.append(bad);
    // A CHANNEL IN THE STAMPED BYTE IS AN ERROR, not a warning, and that is a
    // deliberate change of contract. It used to be a Warning on the grounds
    // that "the section still maps" — which judged it by whether the mapper
    // survived rather than by what leaves the device. It maps, and then
    // transmits a channel the stamp has already overwritten, so the frame does
    // not carry what the configuration says it carries. See frame_layout.h.
    //
    // The other two stay Warnings: reading the CRC's own byte as a Data element
    // feeds the pre-stamp value (odd, occasionally intended) and an element
    // past the frame feeds 0. Neither corrupts a channel.
    //
    // Byte 12 is past Byte 7, which only a CAN Triple 2.0 target takes: on the
    // CAN Triple 1.x it is an error that names the 2.0, and the past-the-frame
    // warning is the 2.0's to give.
    const auto lintCounts = [&lint](int *overlapError, int *selfReadWarn, int *pastEndWarn,
                                    int *needs20) {
        *overlapError = *selfReadWarn = *pastEndWarn = *needs20 = 0;
        for (const ValidationIssue &vi : validateConfiguration(lint)) {
            if (vi.severity == ValidationIssue::Error
                && vi.message.contains(QStringLiteral("the CRC8 is stamped into")))
                ++*overlapError;
            if (vi.severity == ValidationIssue::Error
                && vi.message.contains(QStringLiteral("past Byte 7 — needs a CAN Triple 2.0")))
                ++*needs20;
            if (vi.severity != ValidationIssue::Warning)
                continue;
            if (vi.message.contains(QStringLiteral("the CRC's own byte")))
                ++*selfReadWarn;
            if (vi.message.contains(QStringLiteral("past the 8-byte message")))
                ++*pastEndWarn;
        }
    };
    int overlapError = 0, selfReadWarn = 0, pastEndWarn = 0, needs20 = 0;
    lintCounts(&overlapError, &selfReadWarn, &pastEndWarn, &needs20);
    CHECK(overlapError == 1);
    CHECK(selfReadWarn == 1);
    CHECK(needs20 == 1);
    CHECK(pastEndWarn == 0);
    DeviceCapacity cap20 = DeviceCapacity::builtIn();
    cap20.crc8Features = CAPACITY_CRC8_WHOLE_ID | CAPACITY_CRC8_DATA_RUNS;
    cap20.reported = true;
    lint.setCapacity(cap20);
    lintCounts(&overlapError, &selfReadWarn, &pastEndWarn, &needs20);
    CHECK(overlapError == 1);
    CHECK(selfReadWarn == 1);
    CHECK(needs20 == 0);
    CHECK(pastEndWarn == 1);

    // ---- zero elements: a real spelling, warned about, and round-trippable ----
    // The editor's Element Count starts at 0 and the wire carries it as
    // element_count 0 — the stamp degenerates to the constant init/final-XOR
    // value. It must map (not clamp to a phantom element), warn (a checksum
    // that checks nothing is usually a half-finished recipe), and survive the
    // device round trip as an EMPTY list rather than growing an element.
    Configuration zero;
    zero.bus[0].enabled = true;
    CommsSection none = sec;
    none.crcElements.clear();
    zero.bus[0].sections.append(none);
    const MappingResult zr = mapToDevice(zero);
    CHECK(zr.ok());
    CHECK(zr.tables.crc8.size() == 1);
    if (zr.tables.crc8.size() == 1) {
        CHECK(zr.tables.crc8[0].element_count == 0);
        CHECK(zr.tables.crc8[0].elem_type[0] == 0 && zr.tables.crc8[0].elem_value[0] == 0);
    }
    bool sawEmptyWarn = false;
    for (const ValidationIssue &vi : validateConfiguration(zero))
        sawEmptyWarn = sawEmptyWarn
                       || (vi.severity == ValidationIssue::Warning
                           && vi.message.contains(QStringLiteral("element count is 0")));
    CHECK(sawEmptyWarn);
    Configuration zeroBack;
    mapFromDevice(zr.tables, zeroBack);
    CHECK(zeroBack.bus[0].sections.size() == 1);
    if (zeroBack.bus[0].sections.size() == 1) {
        CHECK(zeroBack.bus[0].sections[0].isCrc8());
        CHECK(zeroBack.bus[0].sections[0].crcElements.isEmpty());
    }
}

static void testLookupTables()
{
    // Lookup tables map to device, reconstruct, and JSON round-trip: the v13
    // 1-axis 2x16, and the 2-axis 8x8 that replaced the v12 4x4.
    Configuration cfg;
    cfg.bus[0].enabled = true;
    // Axis inputs must be generated somewhere — use constants as sources.
    ConstantRow kx;
    kx.name = QStringLiteral("AxisX");
    kx.dataType = QStringLiteral("u16");
    kx.value = 15;
    cfg.constantRows.append(kx);
    ConstantRow ky;
    ky.name = QStringLiteral("AxisY");
    ky.dataType = QStringLiteral("u16");
    ky.value = 15;
    cfg.constantRows.append(ky);

    Table2x16Row t1;
    t1.outputChannel = QStringLiteral("Duty");
    t1.dataType = QStringLiteral("u8");
    t1.xChannel = QStringLiteral("AxisX");
    t1.xInterp = false; // discrete-centered
    for (int k = 0; k < TABLE_2X16_SITES; ++k) { // full v13 width
        t1.xSites.append(k * 10);
        t1.outputs.append(k * 100);
    }
    cfg.tables.append(LookupTable::fromTable2x16(t1));

    // The 8x8 that replaced the 4x4: 64 cells, row-major over the X width.
    // cell(x, y) = x + 10*y, so every cell names itself and a transposed or
    // mis-strided grid is obvious rather than plausible.
    Table8x8Row t2;
    t2.outputChannel = QStringLiteral("Ign");
    t2.xChannel = QStringLiteral("AxisX");
    t2.yChannel = QStringLiteral("AxisY");
    t2.xInterp = true;
    t2.yInterp = false;
    for (int k = 0; k < TABLE_8X8_SITES; ++k) {
        t2.xSites.append(k * 10);
        t2.ySites.append(k * 10);
    }
    for (int y = 0; y < TABLE_8X8_SITES; ++y)
        for (int x = 0; x < TABLE_8X8_SITES; ++x)
            t2.outputs.append(x + 10 * y);
    cfg.tables.append(LookupTable::fromTable8x8(t2));

    // ---- map to device ----
    const MappingResult mr = mapToDevice(cfg);
    CHECK(mr.ok());
    CHECK(mr.tables.tables2x16Def.size() == 1);
    // The split records are emitted in lockstep — one Out for every Def.
    CHECK(mr.tables.tables2x16Out.size() == mr.tables.tables2x16Def.size());
    CHECK(mr.tables.tables8x8Def.size() == 1);
    // One Def, EIGHT rows. The device addresses table t's grid as rows
    // t*8..t*8+7, so the row vector is not "one per table" and a mapper that
    // emitted fewer would leave the device evaluating against un-programmed
    // flash — the exact condition the torn-upload guard refuses to evaluate.
    CHECK(mr.tables.tables8x8Row.size() == TABLE_8X8_SITES);
    if (mr.tables.tables2x16Def.size() == 1 && mr.tables.tables2x16Out.size() == 1) {
        const Table2x16Def &def = mr.tables.tables2x16Def[0];
        const Table2x16Out &out = mr.tables.tables2x16Out[0];
        CHECK(def.flags & TABLEFLAG_ACTIVE);
        CHECK(!(def.flags & TABLEFLAG_X_INTERP)); // discrete
        CHECK(def.x_count == TABLE_2X16_SITES);
        CHECK(qFuzzyCompare(def.x_sites[3], 30.0f));
        CHECK(qFuzzyCompare(out.outputs[3], 300.0f));
        // The sites beyond the old 8-wide limit must survive the split.
        CHECK(qFuzzyCompare(def.x_sites[15], 150.0f));
        CHECK(qFuzzyCompare(out.outputs[15], 1500.0f));
    }
    if (mr.tables.tables8x8Def.size() == 1
        && mr.tables.tables8x8Row.size() == TABLE_8X8_SITES) {
        const Table8x8Def &tc = mr.tables.tables8x8Def[0];
        CHECK(tc.flags & TABLEFLAG_ACTIVE);
        CHECK(tc.flags & TABLEFLAG_X_INTERP);
        CHECK(!(tc.flags & TABLEFLAG_Y_INTERP));
        CHECK(tc.x_count == TABLE_8X8_SITES);
        CHECK(tc.y_count == TABLE_8X8_SITES);
        CHECK(qFuzzyCompare(tc.x_sites[7], 70.0f));
        CHECK(qFuzzyCompare(tc.y_sites[7], 70.0f));
        // Row y holds the cells of grid row y — the corners, plus one interior
        // cell whose row and column differ so a transposition cannot pass.
        CHECK(qFuzzyCompare(mr.tables.tables8x8Row[0].v[0], 0.0f));
        CHECK(qFuzzyCompare(mr.tables.tables8x8Row[0].v[7], 7.0f));
        CHECK(qFuzzyCompare(mr.tables.tables8x8Row[7].v[0], 70.0f));
        CHECK(qFuzzyCompare(mr.tables.tables8x8Row[7].v[7], 77.0f));
        CHECK(qFuzzyCompare(mr.tables.tables8x8Row[3].v[5], 35.0f));
    }

    // ---- reconstruct from device ----
    Configuration back;
    mapFromDevice(mr.tables, back);
    // The 2x16 and the 8x8 come back as one list, the 1-axis table first.
    CHECK(back.tables.size() == 2);
    if (back.tables.size() == 2) {
        const LookupTable &t = back.tables[0];
        CHECK(t.axes == 1);
        CHECK(t.outputChannel == QStringLiteral("Duty"));
        CHECK(t.x.channel == QStringLiteral("AxisX"));
        CHECK(!t.x.interp);
        CHECK(qFuzzyCompare(t.values.value(3), 300.0));
        // AxisX is a u16 of no decimals and every site is a whole number:
        // the axis is put on Default.
        CHECK(t.x.channelType);
    }
    if (back.tables.size() == 2) {
        const LookupTable &t = back.tables[1];
        CHECK(t.axes == 2);
        CHECK(t.x.channel == QStringLiteral("AxisX"));
        CHECK(t.y.channel == QStringLiteral("AxisY"));
        CHECK(t.x.interp);
        CHECK(!t.y.interp);
        CHECK(t.x.sites.size() == TABLE_8X8_SITES);
        CHECK(t.y.sites.size() == TABLE_8X8_SITES);
        CHECK(t.values.size() == TABLE_8X8_SITES * TABLE_8X8_SITES);
        CHECK(qFuzzyCompare(t.values.value(7 * TABLE_8X8_SITES + 7), 77.0));
    }

    // ---- map -> unmap -> map is byte-identical on BOTH 8x8 records ----
    // The grid crosses the wire as nine separate records that only mean
    // anything together, so "the document survived" is not the interesting
    // claim; "the same nine records come back out" is. A row dropped, padded
    // or reordered by the reconstruction would show here and nowhere else,
    // because a Get feeds this path and a Verify compares these exact bytes.
    {
        const MappingResult again = mapToDevice(back);
        CHECK(again.ok());
        CHECK(again.tables.tables8x8Def.size() == mr.tables.tables8x8Def.size());
        CHECK(again.tables.tables8x8Row.size() == mr.tables.tables8x8Row.size());
        for (int i = 0; i < qMin(again.tables.tables8x8Def.size(),
                                 mr.tables.tables8x8Def.size());
             ++i)
            CHECK(std::memcmp(&again.tables.tables8x8Def[i], &mr.tables.tables8x8Def[i],
                              sizeof(Table8x8Def))
                  == 0);
        for (int i = 0; i < qMin(again.tables.tables8x8Row.size(),
                                 mr.tables.tables8x8Row.size());
             ++i)
            CHECK(std::memcmp(&again.tables.tables8x8Row[i], &mr.tables.tables8x8Row[i],
                              sizeof(Table8x8GridRow))
                  == 0);
    }

    // ---- JSON round-trip ----
    const Table2x16Row r1 = Table2x16Row::fromJson(t1.toJson());
    CHECK(r1.outputChannel == QStringLiteral("Duty"));
    CHECK(!r1.xInterp);
    CHECK(qFuzzyCompare(r1.xSites.value(5), 50.0));
    CHECK(qFuzzyCompare(r1.outputs.value(5), 500.0));
    const Table8x8Row r2 = Table8x8Row::fromJson(t2.toJson());
    CHECK(r2.xInterp && !r2.yInterp);
    CHECK(r2.xSites.size() == TABLE_8X8_SITES);
    CHECK(r2.ySites.size() == TABLE_8X8_SITES);
    CHECK(r2.outputs.size() == 64);
    CHECK(qFuzzyCompare(r2.outputs.value(63), 77.0));

    // ---- validation: an axis with no generator is a NOTE, not an error ----
    // An axis reads its channel, so referencing one nothing writes yet is legal
    // (it reads its default value) and must not block Send.
    Configuration bad;
    bad.bus[0].enabled = true;
    Table2x16Row tb;
    tb.outputChannel = QStringLiteral("Z");
    tb.xChannel = QStringLiteral("NoSuchChannel");
    tb.xSites = {1.0, 2.0}; // non-empty so the axis check runs
    tb.outputs = {10.0, 20.0};
    bad.tables.append(LookupTable::fromTable2x16(tb));
    bool sawUngenerated = false;
    for (const ValidationIssue &vi : validateConfiguration(bad)) {
        if (vi.severity == ValidationIssue::Info && vi.message.contains("has no generator"))
            sawUngenerated = true;
        CHECK(vi.severity != ValidationIssue::Error);
    }
    CHECK(sawUngenerated);

    // ---- a BLANK axis is still an error: the lookup has no input at all ----
    Configuration blankAxis;
    Table2x16Row noAxis;
    noAxis.outputChannel = QStringLiteral("Z");
    noAxis.xSites = {1.0, 2.0};
    noAxis.outputs = {10.0, 20.0};
    blankAxis.tables.append(LookupTable::fromTable2x16(noAxis));
    bool sawBlankAxis = false;
    for (const ValidationIssue &vi : validateConfiguration(blankAxis))
        if (vi.severity == ValidationIssue::Error
            && vi.message.contains(QStringLiteral("no X axis channel selected")))
            sawBlankAxis = true;
    CHECK(sawBlankAxis);

    // ---- renameChannelReferences must follow a table's axis inputs + output ----
    Configuration rn;
    Table2x16Row rt;
    rt.outputChannel = QStringLiteral("Out");
    rt.xChannel = QStringLiteral("RPM");
    rn.tables.append(LookupTable::fromTable2x16(rt));
    Table8x8Row rt8;
    rt8.outputChannel = QStringLiteral("Out8");
    rt8.xChannel = QStringLiteral("RPM");
    rt8.yChannel = QStringLiteral("TPS");
    rn.tables.append(LookupTable::fromTable8x8(rt8));
    rn.renameChannelReferences(QStringLiteral("RPM"), QStringLiteral("EngineSpeed"));
    CHECK(rn.tables[0].x.channel == QStringLiteral("EngineSpeed"));
    CHECK(rn.tables[1].x.channel == QStringLiteral("EngineSpeed"));
    CHECK(rn.tables[1].y.channel == QStringLiteral("TPS")); // untouched
    rn.renameChannelReferences(QStringLiteral("Out"), QStringLiteral("Duty"));
    CHECK(rn.tables[0].outputChannel == QStringLiteral("Duty"));

    // ---- partial table: only 3 populated sites survive map + reconstruct ----
    Configuration part;
    ConstantRow px;
    px.name = QStringLiteral("PX");
    px.dataType = QStringLiteral("u16");
    part.constantRows.append(px);
    Table2x16Row pt;
    pt.outputChannel = QStringLiteral("POut");
    pt.xChannel = QStringLiteral("PX");
    pt.xSites = {10.0, 20.0, 30.0}; // 3 of 16
    pt.outputs = {1.0, 2.0, 3.0};
    part.tables.append(LookupTable::fromTable2x16(pt));
    const MappingResult pmr = mapToDevice(part);
    CHECK(pmr.ok());
    CHECK(pmr.tables.tables2x16Def.size() == 1);
    CHECK(pmr.tables.tables2x16Out.size() == 1);
    if (pmr.tables.tables2x16Def.size() == 1 && pmr.tables.tables2x16Out.size() == 1) {
        CHECK(pmr.tables.tables2x16Def[0].x_count == 3);
        CHECK(qFuzzyCompare(pmr.tables.tables2x16Def[0].x_sites[2], 30.0f));
        CHECK(pmr.tables.tables2x16Def[0].x_sites[3] == 0.0f);  // unused site zeroed
        CHECK(pmr.tables.tables2x16Out[0].outputs[3] == 0.0f);  // unused output zeroed
        CHECK(pmr.tables.tables2x16Def[0].x_sites[15] == 0.0f); // through the full width
    }
    Configuration pback;
    mapFromDevice(pmr.tables, pback);
    CHECK(pback.tables.size() == 1);
    if (pback.tables.size() == 1) {
        CHECK(pback.tables[0].x.sites.size() == 3);
        CHECK(pback.tables[0].values.size() == 3);
    }

    // A partial 8x8 (2 X sites, 3 Y sites) keeps its 2x3 grid row-major. The
    // document packs a partial grid tight — outputs[y*xSites.size() + x] — and
    // the wire always uses the full width, outputs[y*8 + x], so the two strides
    // differ and the mapper has to re-lay the rows rather than copy them. Every
    // partial table would be silently sheared if it did not.
    Configuration part8;
    ConstantRow qx, qy;
    qx.name = QStringLiteral("QX");
    qx.dataType = QStringLiteral("u16");
    qy.name = QStringLiteral("QY");
    qy.dataType = QStringLiteral("u16");
    part8.constantRows.append(qx);
    part8.constantRows.append(qy);
    Table8x8Row qt;
    qt.outputChannel = QStringLiteral("QOut");
    qt.xChannel = QStringLiteral("QX");
    qt.yChannel = QStringLiteral("QY");
    qt.xSites = {1.0, 2.0};         // 2 X sites
    qt.ySites = {10.0, 20.0, 30.0}; // 3 Y sites
    qt.outputs = {1, 2, 3, 4, 5, 6}; // row-major over X width 2: [y*2 + x]
    part8.tables.append(LookupTable::fromTable8x8(qt));
    const MappingResult qmr = mapToDevice(part8);
    CHECK(qmr.ok());
    CHECK(qmr.tables.tables8x8Def.size() == 1);
    // A partial table still occupies all eight row slots: the device's grid is
    // addressed at a fixed stride of 8, so table t always owns rows t*8..t*8+7
    // whether or not it fills them.
    CHECK(qmr.tables.tables8x8Row.size() == TABLE_8X8_SITES);
    if (qmr.tables.tables8x8Def.size() == 1
        && qmr.tables.tables8x8Row.size() == TABLE_8X8_SITES) {
        CHECK(qmr.tables.tables8x8Def[0].x_count == 2);
        CHECK(qmr.tables.tables8x8Def[0].y_count == 3);
        CHECK(qmr.tables.tables8x8Def[0].x_sites[2] == 0.0f); // unused site zeroed
        CHECK(qmr.tables.tables8x8Def[0].y_sites[3] == 0.0f);
        // model [y*2+x] -> wire row y, column x: cell (x=1,y=2) is model[5]=6.
        CHECK(qFuzzyCompare(qmr.tables.tables8x8Row[2].v[1], 6.0f));
        CHECK(qFuzzyCompare(qmr.tables.tables8x8Row[0].v[0], 1.0f));
        CHECK(qmr.tables.tables8x8Row[0].v[2] == 0.0f); // unused cell zeroed
        CHECK(qmr.tables.tables8x8Row[7].v[7] == 0.0f); // ...through the full width
    }
    Configuration q8back;
    mapFromDevice(qmr.tables, q8back);
    CHECK(q8back.tables.size() == 1);
    if (q8back.tables.size() == 1) {
        CHECK(q8back.tables[0].x.sites.size() == 2);
        CHECK(q8back.tables[0].y.sites.size() == 3);
        CHECK(q8back.tables[0].values.size() == 6); // packed back to 2x3
        CHECK(qFuzzyCompare(q8back.tables[0].values.value(5), 6.0)); // [y=2*2 + x=1]
    }

    // ---- one 8x8 too many is an error, not a silent truncation. Worth its own
    // case because this table has TWO capacities: a ninth table would overflow
    // the 8 Def slots and, less obviously, push the row vector past
    // MAX_TABLE_8X8_ROWS — and rows past 64 do not land in some other table's
    // grid, they land nowhere. ----
    {
        Configuration crowded;
        ConstantRow cx;
        cx.name = QStringLiteral("CX");
        cx.dataType = QStringLiteral("u16");
        crowded.constantRows.append(cx);
        for (int i = 0; i < MAX_TABLES_8X8 + 1; ++i) {
            Table8x8Row g;
            g.outputChannel = QStringLiteral("Grid %1").arg(i);
            g.xChannel = QStringLiteral("CX");
            g.yChannel = QStringLiteral("CX");
            g.xSites = {1.0, 2.0};
            g.ySites = {1.0, 2.0};
            g.outputs = {1, 2, 3, 4};
            crowded.tables.append(LookupTable::fromTable8x8(g));
        }
        const MappingResult cmr = mapToDevice(crowded);
        CHECK(!cmr.ok());
        CHECK(cmr.tables.tables8x8Def.size() == MAX_TABLES_8X8);
        CHECK(cmr.tables.tables8x8Row.size() == MAX_TABLE_8X8_ROWS);
    }

    // ---- an active but EMPTY table generates nothing (matches the mapper, which
    // skips empty tables): a downstream consumer must be NOTED, not blocked ----
    Configuration emptyTab;
    Table2x16Row et;
    et.outputChannel = QStringLiteral("EmptyOut");
    et.xChannel = QStringLiteral("SomeCh"); // no sites -> generates nothing
    emptyTab.tables.append(LookupTable::fromTable2x16(et));
    CHECK(!emptyTab.generatedChannelNames().contains(QStringLiteral("EmptyOut"),
                                                     Qt::CaseInsensitive));
    MathRow em;
    em.aIsChannel = true;
    em.aChannel = QStringLiteral("EmptyOut");
    em.destChannel = QStringLiteral("MathOut");
    emptyTab.mathRows.append(em);
    bool sawEmptyUngenerated = false;
    for (const ValidationIssue &vi : validateConfiguration(emptyTab)) {
        if (vi.severity == ValidationIssue::Info && vi.message.contains(QStringLiteral("EmptyOut"))
            && vi.message.contains(QStringLiteral("has no generator")))
            sawEmptyUngenerated = true;
        CHECK(vi.severity != ValidationIssue::Error);
    }
    CHECK(sawEmptyUngenerated);
}

// Referencing a channel vs. writing it. Reading a channel — transmitting it,
// feeding it to a calculation, driving a table axis — leaves its value alone,
// so any number of sites may read the same channel and none of that is an error
// or a warning. Writing it twice IS a conflict: the device has one slot per
// channel, so two writers overwrite each other.
static void testChannelReferenceVsWrite()
{
    const QString rpm = QStringLiteral("Engine RPM");

    Configuration cfg;
    cfg.bus[0].enabled = true;
    cfg.bus[1].enabled = true;
    const auto declare = [&](const QString &name) {
        Channel c;
        c.name = name;
        c.userDefined = true;
        cfg.catalog().addOrUpdateUserChannel(c);
    };
    declare(rpm);

    // The single writer: one receive row.
    CommsSection rx;
    rx.name = QStringLiteral("Receive 0x640");
    rx.device = SectionDevice::ReceiveMessage;
    rx.alignment = SectionAlignment::WordSwap;
    rx.baseAddress = 0x640;
    rx.messageLengthBytes = 8;
    CommsChannelRow rxRow;
    rxRow.channelName = rpm;
    rxRow.startBit = 0;
    rxRow.bitLength = 16;
    rx.rows.append(rxRow);
    cfg.bus[0].sections.append(rx);

    // Reader 1 + 2: the same channel transmitted in two different messages, on
    // two different buses. This is the case the old guard rails made awkward.
    const auto makeTx = [&](quint32 id) {
        CommsSection s;
        s.name = QStringLiteral("Transmit 0x%1").arg(id, 0, 16);
        s.device = SectionDevice::TransmitMessage;
        s.alignment = SectionAlignment::WordSwap;
        s.baseAddress = id;
        s.messageLengthBytes = 8;
        s.transmitRateHz = 50;
        CommsChannelRow r;
        r.channelName = rpm;
        r.startBit = 0;
        r.bitLength = 16;
        s.rows.append(r);
        return s;
    };
    cfg.bus[0].sections.append(makeTx(0x100));
    cfg.bus[1].sections.append(makeTx(0x200));

    // Readers 3..9: both math inputs, a condition, a counter trigger, a timer
    // start, a table axis and an integrator input — all on the same channel.
    MathRow m;
    m.op = MATH_OP_MUL;
    m.aIsChannel = true;
    m.aChannel = rpm;
    m.bIsChannel = true;
    m.bChannel = rpm; // read twice by ONE row, which is also fine
    m.destChannel = QStringLiteral("RPM Squared");
    cfg.mathRows.append(m);

    ConditionRow cond;
    cond.setTerms[0].aChannel = rpm;
    cond.setTerms[0].op = COND_OP_GT;
    cond.setTerms[0].bConst = 6000;
    giveInverseReset(cond);
    cond.outputChannel = QStringLiteral("Over Rev");
    cfg.conditionRows.append(cond);

    CounterRow cnt;
    cnt.outputChannel = QStringLiteral("Rev Events");
    cnt.upChannel = rpm;
    cfg.counterRows.append(cnt);

    TimerRow tmr;
    tmr.outputChannel = QStringLiteral("Rev Time");
    // Schema 20: the trigger is a comparison. This is the migration's own
    // shape — "that channel is non-zero" — so the row means exactly what it
    // meant when it was a bare channel name.
    tmr.startTerm.aChannel = rpm;
    tmr.startTerm.op = COND_OP_NEQ;
    cfg.timerRows.append(tmr);

    Table2x16Row tab;
    tab.outputChannel = QStringLiteral("Fuel Trim");
    tab.xChannel = rpm;
    tab.xSites = {0.0, 1000.0, 7000.0};
    tab.outputs = {0.0, 1.0, 2.0};
    cfg.tables.append(LookupTable::fromTable2x16(tab));

    IntegratorRow itg;
    itg.outputChannel = QStringLiteral("Rev Total");
    itg.inputChannel = rpm;
    itg.resetChannel = QStringLiteral("Over Rev");
    cfg.integratorRows.append(itg);

    // Nine readers, one writer: nothing to report about Engine RPM at all, and
    // nothing anywhere that would block Send.
    for (const ValidationIssue &vi : validateConfiguration(cfg)) {
        CHECK(vi.severity != ValidationIssue::Error);
        if (vi.message.contains(rpm))
            CHECK(vi.severity != ValidationIssue::Warning);
    }
    // ...and the mapper expresses it: every reader resolves to the ONE value
    // slot the receive row writes, which is what makes many readers harmless.
    const MappingResult many = mapToDevice(cfg);
    CHECK(many.ok());
    const int rpmSlot = many.channelToSignal.value(rpm.toLower(), -1);
    CHECK(rpmSlot >= 0);
    CHECK(many.tables.math.size() == 1);
    if (many.tables.math.size() == 1) {
        CHECK(many.tables.math[0].input_a_idx == rpmSlot);
        CHECK(many.tables.math[0].input_b_idx == rpmSlot); // same slot, read twice
    }
    CHECK(many.tables.conditions.size() == 1);
    if (many.tables.conditions.size() == 1)
        CHECK(many.tables.conditions[0].set_terms[0].input_a_signal_idx == rpmSlot);
    CHECK(many.tables.counters.size() == 1);
    if (many.tables.counters.size() == 1)
        CHECK(many.tables.counters[0].up_signal_idx == rpmSlot);
    CHECK(many.tables.tables2x16Def.size() == 1);
    if (many.tables.tables2x16Def.size() == 1)
        CHECK(many.tables.tables2x16Def[0].x_signal_idx == rpmSlot);
    CHECK(many.tables.integrators.size() == 1);
    if (many.tables.integrators.size() == 1)
        CHECK(many.tables.integrators[0].input_signal_idx == rpmSlot);

    // The same configuration with NOTHING writing the channel still maps: every
    // reader resolves to a virtual slot holding the default. This is the case
    // the old guard rails refused outright, at the picker and at the mapper.
    Configuration noWriter;
    cfg.copyContentTo(noWriter);
    noWriter.bus[0].sections.removeFirst(); // drop the only receive row
    const MappingResult openRefs = mapToDevice(noWriter);
    CHECK(openRefs.ok());
    CHECK(openRefs.tables.math.size() == 1);
    CHECK(openRefs.tables.conditions.size() == 1);
    CHECK(openRefs.tables.counters.size() == 1);
    CHECK(openRefs.tables.timers.size() == 1);
    CHECK(openRefs.tables.tables2x16Def.size() == 1);
    CHECK(openRefs.tables.integrators.size() == 1);
    // Still one shared slot, and still virtual (no message owns it).
    const int openSlot = openRefs.channelToSignal.value(rpm.toLower(), -1);
    CHECK(openSlot >= 0);
    if (openSlot >= 0)
        CHECK(sigMsgIdx(openRefs.tables.signalConfigs[openSlot]) == SIG_MSG_NONE);
    if (openRefs.tables.math.size() == 1)
        CHECK(openRefs.tables.math[0].input_a_idx == openSlot);
    // Validation says the same thing: notes, no errors, no warnings.
    for (const ValidationIssue &vi : validateConfiguration(noWriter)) {
        CHECK(vi.severity != ValidationIssue::Error);
        if (vi.message.contains(rpm))
            CHECK(vi.severity == ValidationIssue::Info);
    }

    // Add a SECOND writer and the warning appears — naming both writers.
    MathRow clash;
    clash.aIsChannel = false;
    clash.aConst = 1;
    clash.bIsChannel = false;
    clash.bConst = 2;
    clash.destChannel = rpm;
    cfg.mathRows.append(clash);
    int rpmWarnings = 0;
    for (const ValidationIssue &vi : validateConfiguration(cfg)) {
        CHECK(vi.severity != ValidationIssue::Error); // a warning, never a block
        if (vi.severity == ValidationIssue::Warning && vi.message.contains(rpm)
            && vi.message.contains(QStringLiteral("written by 2 things"))) {
            ++rpmWarnings;
            CHECK(vi.message.contains(QStringLiteral("CAN 1 · Receive 0x640")));
            CHECK(vi.message.contains(QStringLiteral("Math 2")));
        }
    }
    CHECK(rpmWarnings == 1); // one warning for the pair, not one per writer

    // Table outputs count as writers too — a table and a math row aimed at the
    // same channel is the same conflict, and used to go unreported.
    Configuration dup;
    Table2x16Row dt;
    dt.outputChannel = QStringLiteral("Duty");
    dt.xChannel = QStringLiteral("Load");
    dt.xSites = {0.0, 100.0};
    dt.outputs = {0.0, 100.0};
    dup.tables.append(LookupTable::fromTable2x16(dt));
    MathRow dm;
    dm.aIsChannel = false;
    dm.bIsChannel = false;
    dm.destChannel = QStringLiteral("Duty");
    dup.mathRows.append(dm);
    bool sawTableClash = false;
    for (const ValidationIssue &vi : validateConfiguration(dup))
        if (vi.severity == ValidationIssue::Warning
            && vi.message.contains(QStringLiteral("Table 1"))
            && vi.message.contains(QStringLiteral("Math 1")))
            sawTableClash = true;
    CHECK(sawTableClash);

    // An INACTIVE row writes nothing on the device, so it is not a second
    // writer — deactivating one of a clashing pair is a real fix.
    dup.mathRows[0].active = false;
    for (const ValidationIssue &vi : validateConfiguration(dup))
        CHECK(!vi.message.contains(QStringLiteral("written by")));

    // A row left half-finished is still an error: "channel" selected, no channel.
    Configuration blank;
    MathRow unfinished;
    unfinished.aIsChannel = true; // no aChannel
    unfinished.destChannel = QStringLiteral("Out");
    blank.mathRows.append(unfinished);
    bool sawUnfinished = false;
    for (const ValidationIssue &vi : validateConfiguration(blank))
        if (vi.severity == ValidationIssue::Error
            && vi.message.contains(QStringLiteral("no input A channel selected")))
            sawUnfinished = true;
    CHECK(sawUnfinished);
}

// rowBitPositions: the walk behind the section editor's frame layout map AND
// the overlap warning. It has to agree with computeExtraction exactly, or the
// picture the user is shown and the problem they are told about are different
// things.
static void testBitLayout()
{
    const auto make = [](int startBit, int bitLength, DbcType type = DbcType::Unsigned) {
        CommsChannelRow r;
        r.channelName = QStringLiteral("Ch");
        r.startBit = startBit;
        r.bitLength = bitLength;
        r.dbcType = int(type);
        return r;
    };

    // Intel / Word Swap: bits ascend straight through the frame.
    const QList<int> intel = rowBitPositions(make(0, 16), SectionAlignment::WordSwap);
    CHECK(intel.size() == 16);
    for (int i = 0; i < intel.size(); ++i)
        CHECK(intel[i] == i);

    // Motorola / Normal: the start bit is still the signal's LSB, but the walk
    // steps BACKWARDS a byte at a time — so "start bit 8, 16 bits" is byte 1
    // then byte 0, which is the shape two numbers alone never convey.
    const QList<int> motorola = rowBitPositions(make(8, 16), SectionAlignment::Normal);
    CHECK(motorola.size() == 16);
    CHECK(motorola.first() == 8);
    CHECK(motorola.value(7) == 15);
    CHECK(motorola.value(8) == 0);  // stepped down into byte 0
    CHECK(motorola.value(15) == 7);

    // The same Motorola field started one byte lower walks off the front of the
    // frame. It comes back SHORT rather than wrapping, which is how the map
    // detects "this doesn't fit" — and computeExtraction must refuse it too.
    const QList<int> under = rowBitPositions(make(0, 16), SectionAlignment::Normal);
    CHECK(under.size() == 8);
    for (int pos : under)
        CHECK(pos >= 0 && pos < 8);
    CHECK(!computeExtraction(make(0, 16), SectionAlignment::Normal, 8, nullptr, nullptr));
    CHECK(computeExtraction(make(8, 16), SectionAlignment::Normal, 8, nullptr, nullptr));

    // IEEE754 is 32 bits whatever the row's bit length says, matching
    // computeExtraction's override.
    CHECK(rowBitPositions(make(0, 8, DbcType::IEEE754), SectionAlignment::WordSwap).size() == 32);

    // A 64-byte CAN FD frame is the ceiling; nothing may be reported past it.
    const QList<int> last = rowBitPositions(make(504, 8), SectionAlignment::WordSwap);
    CHECK(last.size() == 8);
    CHECK(last.last() == MAX_FRAME_BITS - 1);
    CHECK(rowBitPositions(make(508, 8), SectionAlignment::WordSwap).size() == 4); // half over

    // Nonsense lengths yield nothing rather than a partial run.
    CHECK(rowBitPositions(make(0, 0), SectionAlignment::WordSwap).isEmpty());
    CHECK(rowBitPositions(make(0, 65), SectionAlignment::WordSwap).isEmpty());
    CHECK(rowBitPositions(make(-1, 8), SectionAlignment::WordSwap).isEmpty());

    // Overlap: what the map paints red is exactly what validation warns about.
    Configuration cfg;
    cfg.bus[0].enabled = true;
    CommsSection s;
    s.name = QStringLiteral("Receive 0x100");
    s.device = SectionDevice::ReceiveMessage;
    s.alignment = SectionAlignment::WordSwap;
    s.baseAddress = 0x100;
    s.messageLengthBytes = 8;
    CommsChannelRow a = make(0, 16);
    a.channelName = QStringLiteral("A");
    CommsChannelRow b = make(8, 16); // shares bits 8..15 with A
    b.channelName = QStringLiteral("B");
    s.rows = {a, b};
    cfg.bus[0].sections.append(s);

    QSet<int> aBits;
    for (int pos : rowBitPositions(a, s.alignment))
        aBits.insert(pos);
    int shared = 0;
    for (int pos : rowBitPositions(b, s.alignment))
        if (aBits.contains(pos))
            ++shared;
    CHECK(shared == 8);
    bool warned = false;
    for (const ValidationIssue &vi : validateConfiguration(cfg))
        if (vi.severity == ValidationIssue::Warning
            && vi.message.contains(QStringLiteral("overlap")))
            warned = true;
    CHECK(warned);

    // Non-overlapping neighbours must NOT be flagged — an off-by-one in the
    // walk would show up here as a phantom conflict in the map.
    cfg.bus[0].sections[0].rows[1].startBit = 16;
    for (const ValidationIssue &vi : validateConfiguration(cfg))
        CHECK(!vi.message.contains(QStringLiteral("overlap")));
}

// The crypto primitives, which now serve the .ct3s container rather than the
// retired configuration password. Two things are being checked: that they are
// the real algorithms (known-answer vectors, so a broken build is caught rather
// than a self-consistently wrong one), and that the authenticated encryption
// built on them actually protects — wrong keys rejected, tampering detected,
// and the three derived keys genuinely independent of one another.
//
// The password machinery that used to sit on top of this is gone; these
// functions are not, because writeSecureFile() seals every .ct3s body with
// exactly them. Deleting this coverage along with the feature would have left
// the secure format resting on untested code.
static void testCryptoPrimitives()
{
    // ---- HMAC-SHA256 against RFC 4231 test case 1 ----
    // Everything here is built on this one primitive; if it is not real HMAC,
    // nothing above it means anything.
    {
        const QByteArray key(20, char(0x0b));
        const QByteArray data = QByteArrayLiteral("Hi There");
        const QByteArray mac =
            QMessageAuthenticationCode::hash(data, key, QCryptographicHash::Sha256);
        CHECK(mac.toHex()
              == QByteArrayLiteral(
                     "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"));
    }

    // ---- PBKDF2-HMAC-SHA256 published vector: P="password", S="salt", c=1 ----
    {
        const QByteArray dk = QPasswordDigestor::deriveKeyPbkdf2(
            QCryptographicHash::Sha256, QByteArrayLiteral("password"),
            QByteArrayLiteral("salt"), 1, 32);
        CHECK(dk.toHex()
              == QByteArrayLiteral(
                     "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b"));
    }

    const QString pass = QStringLiteral("correct horse battery staple");

    // ---- derivation is deterministic, salted, and yields independent keys ----
    {
        const QByteArray salt(kLockSaltBytes, char(0x5A));
        const ConfigKeys a = deriveKeys(pass, salt, 1000);
        const ConfigKeys b = deriveKeys(pass, salt, 1000);
        CHECK(a.isValid());
        CHECK(a.encKey == b.encKey && a.macKey == b.macKey && a.verifier == b.verifier);
        // The three must differ, or storing the verifier would hand over the
        // encryption key with it.
        CHECK(a.encKey != a.macKey);
        CHECK(a.encKey != a.verifier);
        CHECK(a.macKey != a.verifier);
        // A different salt gives different keys, so two configs sharing a
        // password do not share a keystream.
        QByteArray other(kLockSaltBytes, char(0x5A));
        other[0] = char(0x5B);
        CHECK(deriveKeys(pass, other, 1000).encKey != a.encKey);
        // Iteration count is part of the derivation.
        CHECK(deriveKeys(pass, salt, 1001).encKey != a.encKey);
        // Malformed input yields nothing usable rather than a weak key.
        CHECK(!deriveKeys(pass, QByteArray(4, 'x'), 1000).isValid());
        CHECK(!deriveKeys(pass, salt, 0).isValid());
    }

    // ---- seal / open ----
    {
        const QByteArray salt(kLockSaltBytes, char(0x11));
        const ConfigKeys keys = deriveKeys(pass, salt, 1000);
        // Deliberately longer than one 32-byte keystream block, and not a
        // multiple of it, so a block-boundary bug shows up.
        QByteArray plain;
        for (int i = 0; i < 1000; ++i)
            plain.append(char('A' + (i % 26)));

        const QByteArray sealed = sealPayload(plain, keys);
        CHECK(sealed.size() == plain.size() + kLockNonceBytes + 32);
        // The body must not be sitting there in the clear.
        CHECK(!sealed.contains(plain.left(64)));

        QByteArray out;
        QString error;
        CHECK(openPayload(sealed, keys, &out, &error));
        CHECK(out == plain);

        // A fresh nonce per seal: the same plaintext under the same key must
        // not produce the same bytes twice.
        CHECK(sealPayload(plain, keys) != sealed);

        // Empty payload is still a valid sealed blob.
        const QByteArray emptySealed = sealPayload(QByteArray(), keys);
        QByteArray emptyOut(1, 'x');
        CHECK(openPayload(emptySealed, keys, &emptyOut, nullptr));
        CHECK(emptyOut.isEmpty());

        // The wrong password cannot open it, and fails on the tag rather than
        // handing back garbage.
        const ConfigKeys wrong = deriveKeys(QStringLiteral("nope"), salt, 1000);
        QByteArray junk;
        CHECK(!openPayload(sealed, wrong, &junk, &error));
        CHECK(!error.isEmpty());

        // Tamper detection: every byte is covered, nonce and tag included.
        const QList<int> spots = {0, kLockNonceBytes, int(sealed.size() / 2),
                                  int(sealed.size() - 1)};
        for (int i : spots) {
            QByteArray bad = sealed;
            bad[i] = char(bad[i] ^ 0x01);
            CHECK(!openPayload(bad, keys, &junk, nullptr));
        }
        // Truncation is rejected, not silently short-read.
        CHECK(!openPayload(sealed.left(sealed.size() - 1), keys, &junk, nullptr));
        CHECK(!openPayload(QByteArray(), keys, &junk, nullptr));
        CHECK(!openPayload(sealed, ConfigKeys{}, &junk, nullptr));
    }

    // ---- constant-time compare still compares correctly ----
    {
        CHECK(constantTimeEquals(QByteArrayLiteral("abc"), QByteArrayLiteral("abc")));
        CHECK(!constantTimeEquals(QByteArrayLiteral("abc"), QByteArrayLiteral("abd")));
        CHECK(!constantTimeEquals(QByteArrayLiteral("abc"), QByteArrayLiteral("ab")));
        CHECK(constantTimeEquals(QByteArray(), QByteArray()));
    }
}

// The three access passwords. The device compares four bytes and nothing else,
// so all of this is about those four bytes being the RIGHT four: identical on
// every machine that types the password (a fleet update depends on it),
// different for every password that is not it, and never the "no password"
// sentinel by accident.
//
// The file-side verifier is checked alongside, because the pair only works if
// the two derivations stay unrelated: a .ct3 lying on a desk must be able to
// answer "was that the right password" without carrying anything that opens
// hardware.
static void testAccessKeys()
{
    // The three are a wire enum as well as a UI list, so their order and their
    // stable keys are part of the format. A renamed key silently orphans the
    // verifier in every file already written.
    const AccessFunction *all = allAccessFunctions();
    for (int i = 0; i < kAccessFunctionCount; ++i)
        CHECK(int(all[i]) == i);
    CHECK(int(AccessFunction::SendConfiguration) == ACCESS_FN_SEND);
    CHECK(int(AccessFunction::GetConfiguration) == ACCESS_FN_GET);
    CHECK(int(AccessFunction::EditProtectedComms) == ACCESS_FN_EDIT_COMMS);
    CHECK(kAccessFunctionCount == ACCESS_FN_COUNT);
    CHECK(kAccessKeyBytes == ACCESS_KEY_LEN);
    CHECK(kAccessChallengeBytes == ACCESS_CHALLENGE_LEN);
    CHECK(accessFunctionKey(AccessFunction::SendConfiguration)
          == QStringLiteral("sendConfiguration"));
    CHECK(accessFunctionKey(AccessFunction::GetConfiguration)
          == QStringLiteral("getConfiguration"));
    CHECK(accessFunctionKey(AccessFunction::EditProtectedComms)
          == QStringLiteral("editProtectedComms"));
    CHECK(int(AccessFunction::CanViewer) == ACCESS_FN_CAN_VIEWER);
    CHECK(accessFunctionKey(AccessFunction::CanViewer) == QStringLiteral("canViewer"));
    for (int i = 0; i < kAccessFunctionCount; ++i) {
        CHECK(!accessFunctionLabel(all[i]).isEmpty());
        CHECK(!accessFunctionDescription(all[i]).isEmpty());
    }

    const QString pass = QStringLiteral("edit-protected-comms");

    // ---- deriveAccessKey ----
    const AccessKey key = deriveAccessKey(pass);
    // The fixed application salt is what makes one password fold to one key on
    // every installation, which is the whole reason a single .ct3s can update a
    // hundred devices. A per-machine salt would break the fleet story silently.
    CHECK(deriveAccessKey(pass) == key);
    CHECK(key != kNoAccessKey);
    const AccessKey sendKey = deriveAccessKey(QStringLiteral("send-a-configuration"));
    CHECK(sendKey != kNoAccessKey);
    CHECK(sendKey != key);
    // Case is part of a password, not decoration.
    CHECK(deriveAccessKey(QStringLiteral("Edit-Protected-Comms")) != key);
    // An empty password is how every caller says "no password here". If it
    // stretched into a real key, clearing a password would set one instead.
    CHECK(deriveAccessKey(QString()) == kNoAccessKey);
    CHECK(deriveAccessKey(QStringLiteral("")) == kNoAccessKey);

    // ---- the four bytes on the wire ----
    const QByteArray bytes = accessKeyBytes(key);
    CHECK(bytes.size() == kAccessKeyBytes);
    CHECK(accessKeyFromBytes(bytes) == key);
    // Big-endian, so the key reads the same way here, in the firmware's
    // AccessKeyRecord and in a hex dump of flash.
    CHECK(quint8(bytes[0]) == quint8((key >> 24) & 0xFF));
    CHECK(quint8(bytes[3]) == quint8(key & 0xFF));
    CHECK(accessKeyFromBytes(bytes.left(3)) == kNoAccessKey);
    CHECK(accessKeyFromBytes(QByteArray()) == kNoAccessKey);

    // ---- accessResponse IS HMAC-SHA256 over those four bytes ----
    // Computed here straight from Qt rather than by calling the same function
    // twice: the device computes it from the key it stored, so the two halves
    // of the exchange only agree if this is the exact construction.
    {
        const QByteArray challenge(kAccessChallengeBytes, char(0xA5));
        const QByteArray expected = QMessageAuthenticationCode::hash(
            challenge, accessKeyBytes(key), QCryptographicHash::Sha256);
        const QByteArray answer = accessResponse(key, challenge);
        CHECK(answer.size() == 32);
        CHECK(answer == expected);

        // A fresh nonce gives a different answer, which is what makes a serial
        // capture worthless on the next connection.
        QByteArray other = challenge;
        other[0] = char(other[0] ^ 0x01);
        CHECK(accessResponse(key, other) != answer);
        // A different key gives a different answer, which is what makes the
        // three passwords independent rather than three names for one gate.
        CHECK(accessResponse(sendKey, challenge) != answer);

        // No key, no answer. Returning an empty response rather than a
        // well-formed HMAC over four zero bytes is deliberate: a caller holding
        // nothing must not be able to put something plausible on the wire by
        // accident, and an empty result is a mistake it cannot help but notice.
        CHECK(accessResponse(kNoAccessKey, challenge).isEmpty());
        CHECK(accessResponse(key, QByteArray()).isEmpty());
        CHECK(accessResponse(key, challenge.left(kAccessChallengeBytes - 1)).isEmpty());
        CHECK(accessResponse(key, challenge + QByteArray(1, '\0')).isEmpty());
    }

    // ---- AccessKeySet: three slots that know nothing about each other ----
    {
        AccessKeySet set;
        CHECK(!set.any());
        CHECK(set.mask() == 0);
        CHECK(set.key(AccessFunction::SendConfiguration) == kNoAccessKey);

        set.setKey(AccessFunction::GetConfiguration, key);
        CHECK(set.any());
        CHECK(set.isSet(AccessFunction::GetConfiguration));
        // Holding one proves nothing about the others. This is the property the
        // whole design turns on — v18's single password made the weakest of
        // them the only one that mattered.
        CHECK(!set.isSet(AccessFunction::SendConfiguration));
        CHECK(!set.isSet(AccessFunction::EditProtectedComms));
        CHECK(set.mask() == ACCESS_MASK_GET);

        set.setKey(AccessFunction::SendConfiguration, sendKey);
        CHECK(set.mask() == (ACCESS_MASK_SEND | ACCESS_MASK_GET));
        CHECK(set.key(AccessFunction::SendConfiguration) == sendKey);
        CHECK(set.key(AccessFunction::GetConfiguration) == key);
        set.setKey(AccessFunction::GetConfiguration, kNoAccessKey);
        CHECK(set.mask() == ACCESS_MASK_SEND);
        set.clear();
        CHECK(!set.any() && set.mask() == 0);
    }

    // ---- AccessVerifier: what a FILE stores, and what it cannot become ----
    {
        const AccessVerifier v = AccessVerifier::make(pass);
        CHECK(v.isSet() && v.isValid());
        CHECK(v.salt.size() == kAccessVerifierSaltBytes);
        CHECK(v.verifier.size() == kAccessVerifierBytes);
        CHECK(v.iterations == kAccessVerifierIterations);
        CHECK(v.verify(pass));
        CHECK(!v.verify(QStringLiteral("nope")));
        // A random per-file salt, unlike the device key's fixed one: two
        // documents locked with the same password must not advertise the fact.
        const AccessVerifier second = AccessVerifier::make(pass);
        CHECK(second.salt != v.salt);
        CHECK(second.verifier != v.verifier);
        // ...and the verifier is not the key in disguise. A file left on a desk
        // must not hand over the four bytes that open hardware.
        CHECK(!v.verifier.contains(accessKeyBytes(key)));

        // An unset or malformed verifier verifies NOTHING. "No password" must
        // never be mistaken for "correct password", in either direction.
        CHECK(!AccessVerifier().isSet());
        CHECK(!AccessVerifier().isValid());
        CHECK(!AccessVerifier().verify(pass));
        CHECK(!AccessVerifier().verify(QString()));
        CHECK(!AccessVerifier::make(QString()).isSet());
        AccessVerifier broken = v;
        broken.verifier.chop(1);
        CHECK(!broken.isValid());
        CHECK(!broken.verify(pass));

        // The clear-text record round-trips through JSON and still verifies.
        const AccessVerifier back = AccessVerifier::fromJson(v.toJson());
        CHECK(back.salt == v.salt);
        CHECK(back.iterations == v.iterations);
        CHECK(back.verifier == v.verifier);
        CHECK(back.verify(pass));

        // The set only writes the functions that carry a password, so an
        // unprotected document does not read as a protected one.
        AccessVerifierSet set;
        CHECK(!set.any());
        set.setVerifier(AccessFunction::EditProtectedComms, v);
        CHECK(set.any());
        CHECK(set.isSet(AccessFunction::EditProtectedComms));
        CHECK(!set.isSet(AccessFunction::SendConfiguration));
        const QJsonObject json = set.toJson();
        CHECK(json.contains(accessFunctionKey(AccessFunction::EditProtectedComms)));
        CHECK(!json.contains(accessFunctionKey(AccessFunction::SendConfiguration)));
        const AccessVerifierSet reloaded = AccessVerifierSet::fromJson(json);
        CHECK(reloaded.isSet(AccessFunction::EditProtectedComms));
        CHECK(!reloaded.isSet(AccessFunction::GetConfiguration));
        CHECK(reloaded.verifier(AccessFunction::EditProtectedComms).verifier == v.verifier);
        set.clear();
        CHECK(!set.any());
    }
}

// The .ct3s container. The format's whole claim is that the bytes on disk say
// nothing, so the sharpest test here is the opacity one: a marker string sitting
// in the plaintext must not survive anywhere in the file. Everything else —
// round trip, wrong password, tampering — is what makes that opacity worth
// having rather than a party trick.
// FORMAT 1 — every .ct3 and .ct3s Manager 1.1.1-1.1.14 wrote. From 1.1.15
// until 1.2.6 the reader refused the container version outright, and the .ct3
// path reworded the refusal as "damaged": a customer's saved configurations
// and the Manager's own pre-update backups simply stopped opening. Found by
// sweeping every .ct3 on a development machine (2026-09-22): all eight that
// failed were format 1, written by 1.1.1 through 1.1.14.
//
// The three fixtures below were written by the v1.1.14 WRITER ITSELF — its
// secure_file / config_file / config_lock / access_keys compiled from git
// (e7ba9d6^) into a throwaway generator — so this is the current reader
// against the real old format, not against a re-creation of it. Body: the
// CANTripleConfig marker, schema 20 (what v1-era files carry), and a title.
// Both .ct3s carry the embedded comms key deriveAccessKey("legacy-comms");
// the protected one's password is "legacy-v1".
static void testLegacyFormat1Files()
{
    static const char kCt3[] =
        "43414e20547269706c6520446576696365204d616e6167657220636f6e66696775726174696f6e0d0a666f726d617420"
        "320d0a736368656d612032300d0a7772697474656e2d627920312e312e31340d0a1a0000000000000000000000000000"
        "00000000000000000000000000000000000000000000000000000000000000008ac7b21d0d0a1a0a01000000d3e1d6f0"
        "aca614b288e12f7bb972106650340300100100008b0000005dced75d4ce452308b02e1ce2748a8fd40982578bb3f8634"
        "e7dcbfca1e8a811ac04564371b0d9d7845a882652be5847a0f4720b59b5f710476e9fc4bf2791df56f6caaf34c9e2eb2"
        "0af733b080ad6a4244118f0ba32a693d87fcb6066d77d0fa1b1901f4818d27aef75d33acc1314e39a0953fcb7fd54b95"
        "54744138dc097fb91b48868c52be7b26ec0c5e7925d49d927a409ff3b1f517158b6066d6137f21a7ef5efeca8fae7661"
        "c725eb23853c20a1423ebdfe4204ebb0c30a19fd3de4fd3b15efa43b4d8e3b27d094a97ff2d20071b06523059bb8be0a"
        "fbd67465ccbea5194a140d5fd4b43ca088d6f111fc2ef3e188cd5b0000000000ab555399249519d1c7c89ea6a9ba9037"
        "f8223393a5b4e8d8c6bc1b0017399564b66fbbf399d1fa51c1bc6defa4d13dab";
    static const char kOpenCt3s[] =
        "8ac7b21d0d0a1a0a010000006c99286f9efde6be4e8a6a2c7a9db5d450340300100100008b000000c3d5be85a5e535d4"
        "48c196c6eb41810ea739ec5be70e688d42d97192a2da6dca56fd547d167fd19a9f9e90afcba74e531cfa7975ae784868"
        "6ec7bca4990a243d7e197eaa8b3c0e49b6d8eccea26da1c5e445a06602f29e5db6b41bda52f44dafc3b3cecc92c9839f"
        "720cd903f575b67c885d7986de548021f1ce860cf1564871cece1de93d4e384a7a2e436b38548ea7bacb411be2522082"
        "ff0e8aab973b70a36a6b3d0a1fe75d6b0f2c8706bcc47a29a2be8c552132237fcee48f57b94a066c3a95be906ce723cf"
        "6cf8b130167123a955bdced2b2727970cd5695e44ebe7973e34eac00000000004949c484ce3a87ff6006678de8803aa6"
        "0f63c5f43117de607f9f47f513e7da198f3e813d308406a89f6a93b632b254e50b3b50c4b50dd6bc8f69a5d3ac177e2e";
    static const char kPasswordCt3s[] =
        "8ac7b21d0d0a1a0a01000100ef2a8e50b58914c9e2b227cdc2ef0db650340300400100008b0000005c97f3344869aa6b"
        "c45c109b3b53e7efe8877902b68c1c0c42ee88b5a563ffb15f255af2f1fef34e38f5816d6576598bf2df3a4b9d3687bc"
        "fb12bcb2daf039c2717dca0353e41681ee6c0fef8a63ea72b67961f6a50ddf1e9596450055f63bcd4382f0274c6f26cf"
        "fd639bd9d24ac8df9d076ad6749ef5fe2228fbdd0f7f7d8960aa792d0aab24172ea2c5adcfda2fbeb2d6360000000000"
        "a070951d5f6534375802371ab269e9200a3fa5249114a95a93b573444dae473afcc4591de6885ee5d9e136a062adbb06"
        "ab4b4d2e27d4465f7e0b2d31a9a059b65092998446b9b8eead663931733523a7e12515cc21a01aa870038c6ceae997e6"
        "5c89a7b3a2f96e51fc715de04b1723b9d3110a5dafe45744fb14e2cc7ffa0ce421a1dc6c37a29fe917443b50a6ecd12d"
        "df6a009edd50b5f363934d37e2764522bb15ec49a4359ac434816f0441fd42efb362f1fdb7b266980caf3f88603f98cb";

    QTemporaryDir dir;
    CHECK(dir.isValid());
    const auto put = [&dir](const char *name, const char *hex) {
        const QString path = dir.filePath(QString::fromLatin1(name));
        QFile f(path);
        if (f.open(QIODevice::WriteOnly))
            f.write(QByteArray::fromHex(QByteArray(hex)));
        return path;
    };
    const QString ct3 = put("legacy-v1.ct3", kCt3);
    const QString openCt3s = put("legacy-v1-open.ct3s", kOpenCt3s);
    const QString lockedCt3s = put("legacy-v1-password.ct3s", kPasswordCt3s);
    const QString title = QStringLiteral("Legacy format-1 fixture");
    const AccessKey embedded = deriveAccessKey(QStringLiteral("legacy-comms"));
    CHECK(embedded == AccessKey(0x5BCD5881u)); // what the generator printed
    QString err;

    // ---- the .ct3: a plain configuration, no password, ever ----
    {
        Configuration::FilePeek peek;
        CHECK(Configuration::peekFile(ct3, &peek, &err));
        CHECK(!peek.secure && !peek.requiresPassword && !peek.installOnly);
        Configuration cfg;
        CHECK(cfg.loadFromFile(ct3, &err));
        if (!err.isEmpty())
            std::printf("  legacy .ct3 load said: %s\n", qPrintable(err));
        CHECK(cfg.configTitle() == title);
    }

    // ---- the open .ct3s: opens with no password, embedded key intact ----
    {
        SecureFileInfo info;
        CHECK(peekSecureFile(openCt3s, &info, &err));
        CHECK(info.formatVersion == kSecureFormatV1 && !info.requiresPassword
              && !info.installOnly && !info.hasInstallStream);
        QByteArray body;
        CHECK(readSecureFile(openCt3s, &body, &info, &err));
        CHECK(body.contains("Legacy format-1 fixture"));
        CHECK(info.embeddedCommsKey == embedded);
        CHECK(!info.policy.isValid()); // format 1 carries no install policy
        Configuration cfg;
        CHECK(cfg.loadFromFile(openCt3s, &err));
        CHECK(cfg.configTitle() == title);
        CHECK(cfg.commsKey() == embedded);
        // Not installable: no stream, and Send Secure refuses format 1 by name.
        SecureFileInfo install;
        CHECK(!readSecureInstall(openCt3s, &install, &err));
    }

    // ---- the protected .ct3s: the v1 password wrap, reproduced exactly ----
    {
        Configuration::FilePeek peek;
        CHECK(Configuration::peekFile(lockedCt3s, &peek, &err));
        CHECK(peek.secure && peek.requiresPassword && !peek.installOnly);
        Configuration none;
        CHECK(!none.loadFromFile(lockedCt3s, &err));
        CHECK(err.contains(QStringLiteral("requires a password")));
        Configuration wrong;
        CHECK(!wrong.loadFromFile(lockedCt3s, &err, QStringLiteral("not-it")));
        CHECK(err.contains(QStringLiteral("not correct")));
        Configuration right;
        CHECK(right.loadFromFile(lockedCt3s, &err, QStringLiteral("legacy-v1")));
        CHECK(right.configTitle() == title);
        CHECK(right.commsKey() == embedded);
    }

    // ---- what format 1 never had stays refused ----
    {
        // A flag format 1 never defined (format 3's install-only bit).
        QByteArray raw = QByteArray::fromHex(QByteArray(kOpenCt3s));
        raw[10] = char(0x04);
        const QString path = dir.filePath(QStringLiteral("v1-bad-flag.ct3s"));
        QFile f(path);
        CHECK(f.open(QIODevice::WriteOnly));
        f.write(raw);
        f.close();
        QByteArray body;
        CHECK(!readSecureFile(path, &body, nullptr, &err));
        // And a container from a NEWER Manager inside a .ct3 says so, rather
        // than calling the file damaged.
        QByteArray newer = QByteArray::fromHex(QByteArray(kCt3));
        newer[kConfigPreambleBytes + 8] = char(kSecureFormatVersion + 1);
        const QString npath = dir.filePath(QStringLiteral("newer.ct3"));
        QFile nf(npath);
        CHECK(nf.open(QIODevice::WriteOnly));
        nf.write(newer);
        nf.close();
        Configuration cfg;
        CHECK(!cfg.loadFromFile(npath, &err));
        CHECK(err.contains(QStringLiteral("newer version")));
    }

    // ---- and a Save writes the CURRENT format, never format 1 ----
    {
        Configuration cfg;
        CHECK(cfg.loadFromFile(ct3, &err));
        const QString saved = dir.filePath(QStringLiteral("resaved.ct3"));
        CHECK(cfg.saveToFile(saved, &err));
        QFile f(saved);
        CHECK(f.open(QIODevice::ReadOnly));
        const QByteArray raw = f.readAll();
        CHECK(secureBlobFormatVersion(raw.mid(kConfigPreambleBytes)) >= kSecureFormatV2);
        Configuration back;
        CHECK(back.loadFromFile(saved, &err));
        CHECK(back.configTitle() == title);
    }
}

static void testSecureFile()
{
    QTemporaryDir dir;
    CHECK(dir.isValid());
    QString err;

    // A body shaped like the JSON a .ct3 would carry, with a marker no
    // encoding could plausibly leave intact by accident and enough bulk to
    // spread across many carrier chunks.
    const QByteArray marker = QByteArrayLiteral("PROPRIETARY-ECU-FEED-0x7AB-MARKER");
    QByteArray body = QByteArrayLiteral("{\"fileType\":\"CANTripleConfig\",\"comments\":\"");
    body += marker;
    body += QByteArrayLiteral("\",\"filler\":\"");
    for (int i = 0; i < 600; ++i)
        body.append(char('a' + (i % 26)));
    body += QByteArrayLiteral("\"}");

    // ---- standard mode: opens for anyone holding this app ----
    const QString standard = dir.filePath(QStringLiteral("standard.ct3s"));
    SecureSaveOptions opts;
    opts.embeddedCommsKey = AccessKey(0x1A2B3C4Du);
    CHECK(writeSecureFile(standard, body, opts, &err));
    CHECK(isSecureFile(standard));

    SecureFileInfo peek;
    CHECK(peekSecureFile(standard, &peek, &err));
    CHECK(peek.formatVersion == kSecureFormatVersion);
    // Peeking reads the header alone; the key lives in the carrier, so it
    // cannot come back from a peek even though the file carries one.
    CHECK(peek.embeddedCommsKey == kNoAccessKey);

    QByteArray out;
    SecureFileInfo info;
    CHECK(readSecureFile(standard, &out, &info, &err));
    CHECK(out == body); // byte-identical, not merely parseable
    CHECK(info.embeddedCommsKey == opts.embeddedCommsKey);
    // A password nobody asked for is ignored rather than refused: EVERY package
    // opens unattended now, on a customer's machine, with nothing typed. The
    // parameter survives on readSecureFile only so the call sites did not all
    // have to change; nothing reads it.
    out.clear();
    CHECK(readSecureFile(standard, &out, &info, &err));
    CHECK(out == body);

    // ---- opacity: the test the format exists to pass ----
    QFile f(standard);
    CHECK(f.open(QIODevice::ReadOnly));
    const QByteArray raw = f.readAll();
    f.close();
    CHECK(raw.size() > kSecureHeaderBytes);
    CHECK(raw.startsWith(QByteArray(reinterpret_cast<const char *>(kSecureMagic),
                                    kSecureMagicBytes)));
    CHECK(!raw.contains(marker));
    CHECK(!raw.contains(QByteArrayLiteral("CANTripleConfig")));
    CHECK(!raw.contains(QByteArrayLiteral("fileType")));
    CHECK(!raw.contains(body.mid(60, 48))); // an arbitrary interior run
    // Not even the four embedded key bytes are lying there in the clear.
    CHECK(!raw.contains(accessKeyBytes(opts.embeddedCommsKey)));
    // The magic is deliberately not ASCII: a file that announces itself in a
    // hex dump invites the next question.
    for (int i = 0; i < kSecureMagicBytes; ++i)
        CHECK(!(kSecureMagic[i] >= 0x20 && kSecureMagic[i] < 0x7F));

    // ---- non-determinism: saving twice must not produce the same file ----
    const QString twin = dir.filePath(QStringLiteral("standard-again.ct3s"));
    CHECK(writeSecureFile(twin, body, opts, &err));
    QFile g(twin);
    CHECK(g.open(QIODevice::ReadOnly));
    const QByteArray raw2 = g.readAll();
    g.close();
    // Fresh salt, fresh file key, fresh noise. Identical bytes would mean two
    // customers shipped the same configuration could tell it was the same one,
    // and that a diff of two saves would show where the changes are.
    CHECK(raw2 != raw);
    CHECK(raw2.mid(12, 16) != raw.mid(12, 16)); // the salt itself
    CHECK(!raw2.contains(marker));
    QByteArray out2;
    CHECK(readSecureFile(twin, &out2, &info, &err));
    CHECK(out2 == body); // ...and both still open

    // ---- the install policy, sealed with the configuration ----
    //
    // The policy is what decides where a package may install and what it changes
    // there, so the properties worth pinning are that it survives the round trip
    // EXACTLY and that it is not readable without opening the file.
    {
        const QString packaged = dir.filePath(QStringLiteral("policy.ct3s"));
        SecureSaveOptions po;
        po.embeddedCommsKey = AccessKey(0x5A5A5A5Au);
        po.policy.matchManufacturer = QStringLiteral("Minton Performance");
        po.policy.matchModel = QStringLiteral("CAN Triple TD");
        // Version deliberately LEFT EMPTY: an optional match that was not asked
        // for must come back not-asked-for, rather than as an empty string that
        // no device could ever equal.
        po.policy.key = deriveLicenseKey(QStringLiteral("fleet master phrase"));
        CHECK(po.policy.isValid());
        // The revision the package stamps on the unit. It used to be a document
        // field; a package is the deployable revision, so this is its home now.
        po.policy.configVersion = 4242;
        // Passwords enter the policy already DERIVED. The phrase is what the
        // Builder types; the policy never sees it — the struct has no field that
        // could hold one, which is the compile-time half of this guarantee.
        const AccessKey sendKey = deriveAccessKey(QStringLiteral("new-send-secret"));
        const AccessKey slotKey = deriveAccessKey(QStringLiteral("slot-three"));
        // The two hardware matches ride in the same sealed policy. The serial
        // is written as a string, so a 64-bit value must come back whole.
        po.policy.matchMcuId = QStringLiteral("0123456789abcdef01234567");
        po.policy.matchSerialSet = true;
        po.policy.matchSerial = quint64(0xFFFFFFFFFFFFFFF1ull);
        po.policy.setSend = true;
        po.policy.sendKey = sendKey;
        // Ticked with kNoAccessKey means CLEAR, and that is a different
        // instruction from "leave it alone". If these two ever collapse, a
        // package meant to remove a password would silently preserve it.
        po.policy.setGet = true;
        po.policy.getKey = kNoAccessKey;
        po.policy.setCommsSlot[2] = true;
        po.policy.commsSlotKey[2] = slotKey;
        // Firmware 1.0.14's CAN Viewer password rides the same way.
        const AccessKey viewerKey = deriveAccessKey(QStringLiteral("viewer-secret"));
        po.policy.setViewer = true;
        po.policy.viewerKey = viewerKey;

        CHECK(writeSecureFile(packaged, body, po, &err));

        SecureFileInfo pinfo;
        QByteArray pbody;
        CHECK(readSecureFile(packaged, &pbody, &pinfo, &err));
        CHECK(pbody == body); // the body still comes back byte-identical
        const SecurePackagePolicy &got = pinfo.policy;
        CHECK(got.isValid());
        CHECK(got.key == po.policy.key);
        CHECK(got.configVersion == 4242);
        CHECK(got.matchManufacturer == QStringLiteral("Minton Performance"));
        CHECK(got.matchModel == QStringLiteral("CAN Triple TD"));
        CHECK(got.matchVersion.isEmpty());
        CHECK(got.matchMcuId == QStringLiteral("0123456789ABCDEF01234567")); // upper-cased
        CHECK(got.matchSerialSet);
        CHECK(got.matchSerial == quint64(0xFFFFFFFFFFFFFFF1ull));
        CHECK(got.wantsHardwareMatch());
        CHECK(got.setSend);
        CHECK(got.sendKey == sendKey);
        CHECK(got.setGet);                   // ticked...
        CHECK(got.getKey == kNoAccessKey);   // ...with nothing, i.e. CLEAR
        CHECK(!got.setCommsSlot[0]);
        CHECK(!got.setCommsSlot[1]);
        CHECK(got.setCommsSlot[2]);
        CHECK(got.commsSlotKey[2] == slotKey);
        CHECK(!got.setCommsSlot[3]);
        CHECK(got.setViewer);
        CHECK(got.viewerKey == viewerKey);
        CHECK(got.changesPasswords());
        {
            // The CAN Viewer password alone is a password change, and a policy
            // that leaves it alone does not name it.
            SecurePackagePolicy only;
            only.setViewer = true;
            CHECK(only.changesPasswords());
            SecurePackagePolicy none;
            CHECK(!none.changesPasswords());
            CHECK(!none.toJson().contains(QStringLiteral("viewerKey")));
            CHECK(!SecurePackagePolicy::fromJson(none.toJson()).setViewer);
        }

        // NOT READABLE WITHOUT OPENING THE FILE. A peek reads the cleartext
        // header alone, and the policy is sealed with the body — so a package
        // lying on a disk does not announce which fleet it is for.
        SecureFileInfo peeked;
        CHECK(peekSecureFile(packaged, &peeked, &err));
        CHECK(!peeked.policy.isValid());

        // ...and none of it is in the bytes. The phrases are the important
        // half: they never entered the policy at all (there is no field for
        // them), so they cannot be in the file even DECRYPTED — which is the
        // whole point, since the file's key travels inside it. The check on the
        // raw bytes is a belt over those braces.
        QFile pf(packaged);
        CHECK(pf.open(QIODevice::ReadOnly));
        const QByteArray praw = pf.readAll();
        pf.close();
        CHECK(!praw.contains(QByteArrayLiteral("Minton Performance")));
        CHECK(!praw.contains(QByteArrayLiteral("new-send-secret")));
        CHECK(!praw.contains(QByteArrayLiteral("slot-three")));
        CHECK(!praw.contains(po.policy.key));
        // The DERIVED keys are in the sealed body and that is accepted — they
        // open one function on one fleet and nothing else. But they must not be
        // in the cleartext header or carrier noise, which this also covers.
        CHECK(!praw.contains(accessKeyBytes(sendKey)));
    }

    // ---- the install verdict: the decision, pinned without a device ----
    //
    // This is the gate Send Secure Configuration applies before it touches a
    // unit. It used to be inline in the window and therefore untested — the same
    // shape that let the licence-key oracle ship. Each refusal is a separate
    // outcome and each is pinned separately.
    {
        SecurePackagePolicy demands;
        demands.key = deriveLicenseKey(QStringLiteral("fleet master phrase"));
        demands.matchManufacturer = QStringLiteral("Minton Performance");
        demands.matchModel = QStringLiteral("CAN Triple TD");
        // version deliberately not asked for

        // The good case: every asked-for field matches, the unasked one is free.
        InstallVerdict v = packageInstallVerdict(demands, true, QStringLiteral("Minton Performance"),
                                                 QStringLiteral("CAN Triple TD"),
                                                 QStringLiteral("anything at all"));
        CHECK(v.ok());
        CHECK(v.mismatches.isEmpty());

        // No policy is fatal on its own, before anything is compared.
        SecurePackagePolicy none;
        CHECK(!none.isValid());
        v = packageInstallVerdict(none, true, QStringLiteral("Minton Performance"),
                                  QStringLiteral("CAN Triple TD"), QString());
        CHECK(!v.ok());
        CHECK(v.noPolicy);
        CHECK(!v.deviceUnlicensed);

        // A unit that cannot be asked is refused, and is NOT reported as a
        // mismatch — only one of those is fixed by updating the firmware.
        v = packageInstallVerdict(demands, false, QString(), QString(), QString());
        CHECK(!v.ok());
        CHECK(v.deviceUnlicensed);
        CHECK(!v.noPolicy);
        CHECK(v.mismatches.isEmpty());

        // ALL mismatches are listed, not the first. Wrong file or wrong unit is
        // a question the person answers by reading both lines at once.
        v = packageInstallVerdict(demands, true, QStringLiteral("Somebody Else"),
                                  QStringLiteral("Their Model"), QString());
        CHECK(!v.ok());
        CHECK(v.mismatches.size() == 2);
        CHECK(v.mismatches[0].field == QStringLiteral("manufacturer"));
        CHECK(v.mismatches[0].wanted == QStringLiteral("Minton Performance"));
        CHECK(v.mismatches[0].actual == QStringLiteral("Somebody Else"));
        CHECK(v.mismatches[1].field == QStringLiteral("model"));

        // Exact and case-sensitive: a licence is not a search.
        v = packageInstallVerdict(demands, true, QStringLiteral("minton performance"),
                                  QStringLiteral("CAN Triple TD"), QString());
        CHECK(!v.ok());
        CHECK(v.mismatches.size() == 1);

        // An unlicensed-but-answering unit (all fields empty) fails every asked
        // match by name rather than by a special case, so the message still
        // says what the package wanted.
        v = packageInstallVerdict(demands, true, QString(), QString(), QString());
        CHECK(!v.ok());
        CHECK(v.mismatches.size() == 2);
        CHECK(v.mismatches[0].actual.isEmpty());
    }

    // ---- the hardware matches: which UNIT, not which fleet ----
    {
        SecurePackagePolicy demands;
        demands.key = deriveLicenseKey(QStringLiteral("fleet master phrase"));
        demands.matchMcuId = QStringLiteral("0123456789abcdef01234567");
        demands.matchSerialSet = true;
        demands.matchSerial = 1001;
        CHECK(demands.wantsHardwareMatch());

        DeviceMatchFacts unit;
        unit.licensed = true;
        unit.identityKnown = true;
        unit.mcuId = QStringLiteral("0123456789ABCDEF01234567");
        unit.serialKnown = true;
        unit.serial = 1001;

        // The good case, and the ID compares without regard to case: it is a
        // hex number, and Device Status prints it upper-case.
        InstallVerdict v = packageInstallVerdict(demands, unit);
        CHECK(v.ok());

        // The wrong unit, both ways, and both named.
        DeviceMatchFacts other = unit;
        other.mcuId = QStringLiteral("00000000000000000000FFFF");
        other.serial = 1002;
        v = packageInstallVerdict(demands, other);
        CHECK(!v.ok());
        CHECK(v.mismatches.size() == 2);
        CHECK(v.mismatches[0].field == QStringLiteral("mcuId"));
        CHECK(v.mismatches[0].wanted == QStringLiteral("0123456789abcdef01234567"));
        CHECK(v.mismatches[0].actual == QStringLiteral("00000000000000000000FFFF"));
        CHECK(v.mismatches[1].field == QStringLiteral("hwSerial"));
        CHECK(v.mismatches[1].wanted == QStringLiteral("1001"));
        CHECK(v.mismatches[1].actual == QStringLiteral("1002"));

        // A unit that cannot answer — pre-v18 firmware for the ID, an unburned
        // OTP for the serial — is refused by name with an empty "actual", not
        // waved through and not reported as a fault of the firmware.
        DeviceMatchFacts mute;
        mute.licensed = true;
        v = packageInstallVerdict(demands, mute);
        CHECK(!v.ok());
        CHECK(!v.deviceUnlicensed);
        CHECK(v.mismatches.size() == 2);
        CHECK(v.mismatches[0].actual.isEmpty());
        CHECK(v.mismatches[1].actual.isEmpty());

        // The licence-only form is the same decision with nothing known about
        // the hardware, so a package asking for it is refused there too.
        v = packageInstallVerdict(demands, true, QString(), QString(), QString());
        CHECK(!v.ok());
        CHECK(v.mismatches.size() == 2);

        // And a package that asks for neither never notices any of this.
        SecurePackagePolicy fleetOnly;
        fleetOnly.key = demands.key;
        CHECK(!fleetOnly.wantsHardwareMatch());
        CHECK(packageInstallVerdict(fleetOnly, mute).ok());
    }

    // ---- a CAN Viewer password needs firmware that can hold one ----
    // Firmware before 1.0.14 knows three access functions. A package that sets
    // the fourth is refused BEFORE anything is sent, on its own flag, because
    // the fix is a firmware update rather than a different package or unit.
    {
        SecurePackagePolicy viewer;
        viewer.key = deriveLicenseKey(QStringLiteral("fleet master phrase"));
        viewer.setViewer = true;
        viewer.viewerKey = deriveAccessKey(QStringLiteral("viewer-secret"));

        DeviceMatchFacts older;
        older.licensed = true; // viewerPasswordSupported left false
        InstallVerdict v = packageInstallVerdict(viewer, older);
        CHECK(!v.ok());
        CHECK(v.viewerPasswordUnsupported);
        CHECK(!v.deviceUnlicensed && v.mismatches.isEmpty() && v.shortfalls.isEmpty());

        DeviceMatchFacts current = older;
        current.viewerPasswordSupported = true;
        CHECK(packageInstallVerdict(viewer, current).ok());

        // A clear is still a CAN Viewer password instruction, so it needs the
        // same firmware; a package that leaves it alone never asks.
        SecurePackagePolicy clearIt = viewer;
        clearIt.viewerKey = kNoAccessKey;
        CHECK(packageInstallVerdict(clearIt, older).viewerPasswordUnsupported);
        SecurePackagePolicy untouched;
        untouched.key = viewer.key;
        CHECK(packageInstallVerdict(untouched, older).ok());
    }

    // ---- a configuration reading Tx Dropped needs firmware 1.0.15 ----
    // The same shape as the CAN Viewer password: its own flag, judged before
    // anything is sent, and a package that does not need it never asks.
    {
        SecurePackagePolicy reads;
        reads.key = deriveLicenseKey(QStringLiteral("fleet master phrase"));
        reads.needsExtendedDeviceChannels = true;

        DeviceMatchFacts older;
        older.licensed = true; // extendedDeviceChannelsSupported left false
        InstallVerdict v = packageInstallVerdict(reads, older);
        CHECK(!v.ok());
        CHECK(v.extendedDeviceChannelsUnsupported);
        CHECK(!v.viewerPasswordUnsupported && v.mismatches.isEmpty() && v.shortfalls.isEmpty());

        DeviceMatchFacts current = older;
        current.extendedDeviceChannelsSupported = true;
        CHECK(packageInstallVerdict(reads, current).ok());

        SecurePackagePolicy plain;
        plain.key = reads.key;
        CHECK(packageInstallVerdict(plain, older).ok());

        // The flag survives the file, and a package that does not need it
        // writes nothing: its policy is the one an older Builder wrote.
        CHECK(SecurePackagePolicy::fromJson(reads.toJson()).needsExtendedDeviceChannels);
        CHECK(!plain.toJson().contains(QStringLiteral("needsExtendedDeviceChannels")));
        CHECK(!SecurePackagePolicy::fromJson(plain.toJson()).needsExtendedDeviceChannels);
        SecurePackagePolicy withheld = reads;
        withheld.keysWithheld = true;
        CHECK(SecurePackagePolicy::fromJson(withheld.toJson()).needsExtendedDeviceChannels);
    }

    // ---- the sealed install stream, and the format-3 container around it ----
    //
    // The Builder's half (buildSealedStream) and the device's half (seal_open,
    // the firmware's own code) meet here without a device: what one seals the
    // other opens, index by index, and every kind of tampering is refused
    // before a byte is decrypted.
    {
        const QByteArray fleetKey = deriveLicenseKey(QStringLiteral("fleet master phrase"));
        QList<PlannedFrame> frames;
        for (int i = 0; i < 3; ++i) {
            PlannedFrame f;
            f.cmd = quint8(0x10 + i);
            f.payload = QByteArray(40 + i, char('a' + i));
            f.flashTimeout = (i == 1);
            frames.append(f);
        }
        QString why;
        const QByteArray stream = buildSealedStream(fleetKey, frames, &why);
        CHECK(!stream.isEmpty());
        QByteArray salt;
        QList<SealedFrame> parsed;
        CHECK(parseSealedStream(stream, &salt, &parsed, &why));
        CHECK(salt.size() == int(SEAL_SALT_LEN));
        CHECK(parsed.size() == 3);
        CHECK(parsed[1].flashTimeout && !parsed[0].flashTimeout);

        SealKeys keys{};
        seal_derive(reinterpret_cast<const uint8_t *>(fleetKey.constData()),
                    uint32_t(fleetKey.size()),
                    reinterpret_cast<const uint8_t *>(salt.constData()), &keys);
        const auto open = [&](const SealKeys &k, quint32 index, const QByteArray &in,
                              QByteArray *out) {
            QByteArray plain(in.size(), '\0');
            uint32_t n = 0;
            const bool ok = seal_open(&k, index, reinterpret_cast<const uint8_t *>(in.constData()),
                                      uint32_t(in.size()), reinterpret_cast<uint8_t *>(plain.data()),
                                      &n);
            if (ok && out)
                *out = plain.left(int(n));
            return ok;
        };
        for (int i = 0; i < 3; ++i) {
            QByteArray plain;
            CHECK(open(keys, quint32(i), parsed[i].bytes, &plain));
            CHECK(plain.size() == 1 + frames[i].payload.size());
            CHECK(quint8(plain[0]) == frames[i].cmd);
            CHECK(plain.mid(1) == frames[i].payload);
        }
        CHECK(!open(keys, 1, parsed[0].bytes, nullptr)); // wrong position
        {
            QByteArray bad = parsed[0].bytes;
            bad[6] = char(quint8(bad[6]) ^ 0x01); // a ciphertext byte
            CHECK(!open(keys, 0, bad, nullptr));
            QByteArray badTag = parsed[0].bytes;
            badTag[badTag.size() - 1] = char(quint8(badTag[badTag.size() - 1]) ^ 0x01);
            CHECK(!open(keys, 0, badTag, nullptr));
        }
        {
            SealKeys other{};
            const QByteArray otherKey = deriveLicenseKey(QStringLiteral("somebody else's fleet"));
            seal_derive(reinterpret_cast<const uint8_t *>(otherKey.constData()),
                        uint32_t(otherKey.size()),
                        reinterpret_cast<const uint8_t *>(salt.constData()), &other);
            CHECK(!open(other, 0, parsed[0].bytes, nullptr));
        }

        // The container. A policy with a key proof and withheld password keys,
        // the stream, and an editable copy under a package password.
        SecurePackagePolicy sealedPolicy;
        sealedPolicy.matchModel = QStringLiteral("CAN Triple TD");
        sealedPolicy.configVersion = 9;
        sealedPolicy.setSend = true;
        sealedPolicy.sendKey = deriveAccessKey(QStringLiteral("new-send-secret"));
        sealedPolicy.setViewer = true;
        sealedPolicy.viewerKey = deriveAccessKey(QStringLiteral("viewer-secret"));
        sealedPolicy.keysWithheld = true;
        sealedPolicy.keyProofNonce = QByteArray(kAccessChallengeBytes, char(0x5A));
        sealedPolicy.keyProofMac = licenseProveExpected(fleetKey, sealedPolicy.keyProofNonce);
        CHECK(sealedPolicy.hasKeyProof());
        CHECK(sealedPolicy.isValid()); // valid WITHOUT a key
        CHECK(sealedPolicy.key.isEmpty());
        {
            const QJsonObject pj = sealedPolicy.toJson();
            CHECK(!pj.contains(QStringLiteral("key")));
            CHECK(!pj.contains(QStringLiteral("sendKey"))); // withheld
            CHECK(pj.contains(QStringLiteral("passwordUpdates")));
            CHECK(!pj.contains(QStringLiteral("viewerKey"))); // withheld too
            const SecurePackagePolicy back = SecurePackagePolicy::fromJson(pj);
            CHECK(back.keysWithheld && back.setSend && !back.setGet);
            CHECK(back.sendKey == kNoAccessKey); // the key did not travel
            CHECK(back.setViewer && back.viewerKey == kNoAccessKey);
            CHECK(back.hasKeyProof() && back.keyProofMac == sealedPolicy.keyProofMac);
        }
        const QString sealedPath = dir.filePath(QStringLiteral("sealed.ct3s"));
        SecureSaveOptions so;
        so.policy = sealedPolicy;
        so.installStream = stream;
        so.includeEditable = true;
        so.openPassword = QStringLiteral("open-sesame-2026");
        CHECK(writeSecureFile(sealedPath, body, so, &err));

        SecureFileInfo peeked;
        CHECK(peekSecureFile(sealedPath, &peeked, &err));
        CHECK(peeked.formatVersion == kSecureFormatVersion);
        CHECK(peeked.requiresPassword && peeked.hasInstallStream && !peeked.installOnly);

        // The install half: no password, the stream and the policy, no keys.
        SecureFileInfo inst;
        CHECK(readSecureInstall(sealedPath, &inst, &err));
        CHECK(inst.hasInstallStream && inst.installStream == stream);
        CHECK(inst.policy.isValid() && inst.policy.key.isEmpty() && inst.policy.hasKeyProof());
        CHECK(inst.policy.keysWithheld && inst.policy.setSend && inst.policy.setViewer);
        CHECK(inst.policy.sendKey == kNoAccessKey);
        CHECK(inst.policy.matchModel == QStringLiteral("CAN Triple TD"));
        CHECK(inst.policy.configVersion == 9);

        // The editable half: the password, and only the right one.
        QByteArray got;
        SecureFileInfo oi;
        CHECK(!readSecureFile(sealedPath, &got, &oi, &err));
        CHECK(oi.requiresPassword);
        CHECK(!readSecureFile(sealedPath, &got, &oi, &err, QStringLiteral("wrong password")));
        CHECK(readSecureFile(sealedPath, &got, &oi, &err, QStringLiteral("open-sesame-2026")));
        CHECK(got == body);
        {
            QFile pf(sealedPath);
            CHECK(pf.open(QIODevice::ReadOnly));
            const QByteArray raw = pf.readAll();
            CHECK(!raw.contains(fleetKey));
            CHECK(!raw.contains(QByteArrayLiteral("open-sesame-2026")));
            CHECK(!raw.contains(QByteArrayLiteral("new-send-secret")));
        }

        // Install-only: the same stream, nothing to open, and it says so.
        const QString ioPath = dir.filePath(QStringLiteral("installonly.ct3s"));
        SecureSaveOptions io = so;
        io.includeEditable = false;
        io.openPassword.clear();
        CHECK(writeSecureFile(ioPath, body, io, &err));
        SecureFileInfo ioPeek;
        CHECK(peekSecureFile(ioPath, &ioPeek, &err));
        CHECK(ioPeek.installOnly && !ioPeek.requiresPassword && ioPeek.hasInstallStream);
        CHECK(!readSecureFile(ioPath, &got, &oi, &err, QStringLiteral("open-sesame-2026")));
        CHECK(err.contains(QStringLiteral("install-only")));
        SecureFileInfo inst2;
        CHECK(readSecureInstall(ioPath, &inst2, &err) && inst2.installStream == stream);

        // And a plain Save Secure Config — no stream, no password — is a
        // format-3 file that opens as it always did and cannot be installed.
        const QString plainPath = dir.filePath(QStringLiteral("plain3.ct3s"));
        SecureSaveOptions ps;
        CHECK(writeSecureFile(plainPath, body, ps, &err));
        CHECK(readSecureFile(plainPath, &got, &oi, &err) && got == body);
        CHECK(!oi.hasInstallStream && !oi.requiresPassword && !oi.installOnly);
        CHECK(!readSecureInstall(plainPath, &inst2, &err));
    }

    // ---- a file with NO policy is still a valid file ----
    //
    // Every writer that is not the Builder passes an invalid policy, and those
    // files must keep working: a comms template and a plain sealed .ct3 both go
    // through this same container.
    {
        const QString plainPkg = dir.filePath(QStringLiteral("nopolicy.ct3s"));
        SecureSaveOptions np;
        np.embeddedCommsKey = AccessKey(0x01020304u);
        CHECK(!np.policy.isValid()); // the default
        CHECK(writeSecureFile(plainPkg, body, np, &err));

        SecureFileInfo ninfo;
        QByteArray nbody;
        CHECK(readSecureFile(plainPkg, &nbody, &ninfo, &err));
        CHECK(nbody == body);
        CHECK(!ninfo.policy.isValid());
        CHECK(ninfo.embeddedCommsKey == np.embeddedCommsKey);
    }

    // ---- there is no password mode any more ----
    //
    // v2 removed it. The block that used to live here proved the good half of
    // this format: a file whose key was wrapped under a passphrase could not be
    // opened by anyone without it, not even by this application's own reader.
    // That was the only mode that withheld anything from a determined reader,
    // and removing it was a deliberate product decision, not an oversight.
    //
    // What remains is stated plainly by the opacity check above and by
    // buildWrapMask's comment: the key travels in the file. A .ct3s defeats a
    // hex editor and any tool that does not implement the format. It does not
    // defeat someone who reads this source. What stops a package being USED
    // where it should not be is the licence match at install, which is a
    // different guarantee from being unreadable and must not be mistaken for it.
    {
        // A CURRENT file relabelled as v1 is refused: format 3 binds its version
        // into the wrap mask, so editing the header byte derives the wrong key
        // and the tag fails. (Genuine v1 files are read — see
        // testLegacyFormat1Files, whose fixtures the v1.1.14 writer produced.)
        const QString old = dir.filePath(QStringLiteral("v1.ct3s"));
        QByteArray legacy;
        {
            SecureSaveOptions o;
            o.embeddedCommsKey = AccessKey(0x11223344u);
            CHECK(writeSecureFile(old, body, o, &err));
            QFile lf(old);
            CHECK(lf.open(QIODevice::ReadOnly));
            legacy = lf.readAll();
            lf.close();
        }
        legacy[8] = char(1); // formatVersion 2 -> 1, in the cleartext header
        legacy[9] = char(0);
        {
            QFile lf(old);
            CHECK(lf.open(QIODevice::WriteOnly));
            lf.write(legacy);
            lf.close();
        }
        QByteArray got;
        CHECK(!readSecureFile(old, &got, &info, &err));
        CHECK(!err.isEmpty());
    }

    // ---- tampering ----
    // Every byte the format actually USES is covered by the payload's HMAC tag.
    // The ones that are not are noise by construction, and they are counted
    // here rather than glossed over: the chaff around the wrapped access key,
    // the zero padding in the final payload chunk, and any unclaimed noise slot.
    // The bound is computed from the file's OWN header, so it stays honest if
    // the writer's noise ratio changes — and if a future change stopped
    // covering something else, the count would climb past it.
    {
        SecureSaveOptions tight = opts;
        tight.noiseRatio = 0.0; // claim every slot, so the bound below is tight
        QByteArray small = QByteArrayLiteral("{\"comments\":\"");
        small += marker;
        small += QByteArrayLiteral("\"}");
        const QString tpath = dir.filePath(QStringLiteral("tamper.ct3s"));
        CHECK(writeSecureFile(tpath, small, tight, &err));

        QFile tf(tpath);
        CHECK(tf.open(QIODevice::ReadOnly));
        const QByteArray good = tf.readAll();
        tf.close();
        CHECK(!good.contains(marker));

        // Rewrite the file with one bit flipped at `offset`; true when the
        // reader refused it.
        const auto flipRejected = [&](int offset) {
            QByteArray bad = good;
            bad[offset] = char(bad[offset] ^ 0x01);
            QFile bf(tpath);
            if (!bf.open(QIODevice::WriteOnly | QIODevice::Truncate))
                return false;
            bf.write(bad);
            bf.close();
            QByteArray scratch;
            SecureFileInfo si;
            return !readSecureFile(tpath, &scratch, &si, nullptr);
        };

        const auto headerU32 = [&good](int off) {
            return quint32(quint8(good[off])) | (quint32(quint8(good[off + 1])) << 8)
                   | (quint32(quint8(good[off + 2])) << 16)
                   | (quint32(quint8(good[off + 3])) << 24);
        };
        const int carrierLength = int(headerU32(32));
        const int payloadLength = int(headerU32(36));
        CHECK(carrierLength == good.size() - kSecureHeaderBytes);
        CHECK(payloadLength > 0 && payloadLength <= carrierLength);

        // The cleartext header fields the reader depends on. The salt matters
        // most: it seeds both the key wrap and the chunk placement, so one
        // flipped bit relocates every chunk in the file.
        bool headerCovered = true;
        for (int i = 0; i < kSecureMagicBytes; ++i) // magic
            headerCovered = flipRejected(i) && headerCovered;
        for (int i = 8; i < 10; ++i) // format version
            headerCovered = flipRejected(i) && headerCovered;
        for (int i = 12; i < 28; ++i) // salt
            headerCovered = flipRejected(i) && headerCovered;
        for (int i = 32; i < 40; ++i) // carrier / payload lengths
            headerCovered = flipRejected(i) && headerCovered;
        CHECK(headerCovered);
        // Claiming a password the writer never applied cannot open it either:
        // the wrap mask gains a term the file was not built with.
        CHECK(flipRejected(10));

        // Now every byte of the carrier.
        const auto roundUp = [](int n) {
            return ((n + kSecureChunkBytes - 1) / kSecureChunkBytes) * kSecureChunkBytes;
        };
        const int claimed = 2 * kSecureChunkBytes // wrapped file key
                            + roundUp(payloadLength);
        // Only two kinds of byte in this file may be flipped without the reader
        // noticing: a slot no chunk ever claimed, and the zero padding in the
        // final payload chunk. Notably NOT the embedded access key — it lives
        // inside the sealed plaintext, so the payload's tag covers it like
        // everything else, and a flip there must be caught.
        const int slack = qMax(0, carrierLength - claimed)            // unclaimed noise
                          + (roundUp(payloadLength) - payloadLength); // final-chunk padding
        int undetected = 0;
        for (int i = kSecureHeaderBytes; i < good.size(); ++i)
            if (!flipRejected(i))
                ++undetected;
        CHECK(undetected <= slack);

        // ...and the sweep has to have been worth running: a test where slack
        // covered the whole file would pass without detecting anything.
        //
        // This deliberately does NOT assert "most of the carrier was detected".
        // That was the first formulation and it was FLAKY: the noise a save
        // draws is randomised (a floor of kMinNoiseChunks plus a random spread,
        // so two saves of one document differ in length), and a small
        // configuration legitimately ends up with more unclaimed slots than
        // claimed ones. It passed or failed on the draw, which is the worst kind
        // of test — it had already passed once here before failing on a clean
        // build of identical code.
        //
        // The honest invariant does not mention the noise at all: there must be
        // a real amount of material, and every byte of it must have been caught.
        const int padding = roundUp(payloadLength) - payloadLength;
        CHECK(claimed >= 3 * kSecureChunkBytes);       // key + at least some payload
        CHECK(carrierLength - undetected >= claimed - padding);
    }

    // ---- a file that is not one of ours ----
    {
        const QString bogus = dir.filePath(QStringLiteral("plain.ct3"));
        QFile bf(bogus);
        CHECK(bf.open(QIODevice::WriteOnly));
        bf.write(QByteArrayLiteral("{\"fileType\":\"CANTripleConfig\"}\n"));
        bf.close();
        CHECK(!isSecureFile(bogus));
        CHECK(!peekSecureFile(bogus, &peek, &err));
        QByteArray scratch;
        CHECK(!readSecureFile(bogus, &scratch, &info, &err));
        CHECK(!isSecureFile(dir.filePath(QStringLiteral("no-such-file.ct3s"))));
    }
}

// testFleetIdentity is GONE with the block it tested. Two of the properties it
// pinned survived in other clothes and are pinned elsewhere:
//
//   - the byte-budget clamp on a fixed-width wire string is now
//     limitToUtf8Bytes() (test_name_limits), applied to the licence fields;
//   - "a plain .ct3 must never carry the secret" became "the secret lives in
//     the .ct3s policy, sealed" — the policy round-trip beside the secure-file
//     cases checks the key is not in the bytes.
//
// What was deliberately NOT carried forward: sameFleetAs(). Vendor/model
// equality is now packageInstallVerdict(), tested where it lives.

// A retained device script as it reaches disk.
//
// This is the ONLY copy of that script in existence: the device stores bytecode
// and bytecode does not decompile, so there is no source to rebuild it from.
// Losing it in the file loses it entirely — which is what makes the schema bump
// below load-bearing rather than bookkeeping.
//
// The image is assembled here rather than compiled, because this binary has no
// Lua in it and does not need any: what is on trial is whether the BYTES survive
// a file, and a hand-built image that the device's own verifier accepts proves
// that better than a compiler dependency would.
static QByteArray minimalScriptImage()
{
    ScriptInstr halt{};
    halt.op = SCRIPT_OP_HALT;

    QByteArray image;
    image.resize(int(sizeof(ScriptHeader) + sizeof(ScriptInstr)));
    std::memcpy(image.data() + sizeof(ScriptHeader), &halt, sizeof(halt));

    ScriptHeader h{};
    h.magic = SCRIPT_MAGIC;
    h.version = SCRIPT_BYTECODE_VERSION;
    h.num_state = 0;
    h.code_bytes = SCRIPT_INSTR_SIZE;
    h.entry_tick = 0;
    h.entry_rx = SCRIPT_NO_ENTRY;
    h.entry_tx = SCRIPT_NO_ENTRY;
    h.links = 0;
    h.code_crc32 = script_crc32(image.constData() + sizeof(ScriptHeader), h.code_bytes);
    std::memcpy(image.data(), &h, sizeof(h));

    // If this ever stops holding, every check below is testing base64 rather
    // than a script.
    CHECK(validateScriptImage(image, nullptr));
    return image;
}

static void testRetainedScriptDocument()
{
    QTemporaryDir dir;
    CHECK(dir.isValid());
    QString error;

    const QByteArray image = minimalScriptImage();

    Configuration cfg;
    cfg.setScriptBytecode(image);
    CHECK(cfg.scriptBytecode() == image);

    // ---- plain .ct3 ----
    const QString plain = dir.filePath(QStringLiteral("retained.ct3"));
    CHECK(cfg.saveToFile(plain, &error));

    const QJsonObject root = configBodyOf(plain);
    // The bump is the point: a shipped 2.3.2 build knows nothing of
    // "scriptBytecode", would load this document as scriptless, and the next
    // Send would STRIP THE SCRIPT off the unit. The version guard refuses the
    // file to that build instead.
    CHECK(root.value(QStringLiteral("fileVersion")).toInt() == kCurrentSchemaVersion);
    CHECK(root.contains(QStringLiteral("scriptBytecode")));
    // No source is written beside it — the two are mutually exclusive, so a
    // file cannot record the stale pair the document cannot hold.
    CHECK(!root.contains(QStringLiteral("scriptSource")));

    Configuration loaded;
    CHECK(loaded.loadFromFile(plain, &error));
    // The BYTES, not the length: a file that round-tripped a re-encoding would
    // pass a size check and put a different script on the unit.
    CHECK(loaded.scriptBytecode() == image);
    CHECK(loaded.scriptSource().isEmpty());

    // ---- secure .ct3s ----
    // The secure container has to carry it too. It did not come free: the body
    // is buildBody()'s output, so this is the check that the two writers share
    // one body rather than two that drift.
    const QString secure = dir.filePath(QStringLiteral("retained.ct3s"));
    SecureSaveOptions opts;
    CHECK(cfg.saveSecureToFile(secure, opts, &error));
    Configuration reopened;
    CHECK(reopened.loadFromFile(secure, &error));
    CHECK(reopened.scriptBytecode() == image);
    CHECK(reopened.scriptSource().isEmpty());

    // ---- a source document writes no bytecode key at all ----
    Configuration sourceCfg;
    sourceCfg.setScriptSource(QStringLiteral("function on_tick()\nend\n"));
    const QString sourcePath = dir.filePath(QStringLiteral("source.ct3"));
    CHECK(sourceCfg.saveToFile(sourcePath, &error));
    const QJsonObject sourceRoot = configBodyOf(sourcePath);
    CHECK(sourceRoot.contains(QStringLiteral("scriptSource")));
    CHECK(!sourceRoot.contains(QStringLiteral("scriptBytecode")));

    // ---- a file carrying BOTH resolves through the same precedence rule ----
    // Nothing this application writes looks like this; a hand-merge does. The
    // loader must not be the one place a stale pair can enter the document.
    QJsonObject mixed = root;
    mixed[QStringLiteral("scriptSource")] = QStringLiteral("function on_tick()\nend\n");
    const QString mixedPath = dir.filePath(QStringLiteral("mixed.ct3"));
    QFile mf(mixedPath);
    CHECK(mf.open(QIODevice::WriteOnly));
    mf.write(QJsonDocument(mixed).toJson());
    mf.close();
    Configuration mixedLoaded;
    CHECK(mixedLoaded.loadFromFile(mixedPath, &error));
    CHECK(mixedLoaded.scriptSource() == QLatin1String("function on_tick()\nend\n"));
    CHECK(mixedLoaded.scriptBytecode().isEmpty());

    // ---- a schema-14 file still opens ----
    // The bump refuses NEWER files to OLDER builds. It must not refuse older
    // files to this one, which is the mistake a version guard makes when the
    // comparison slips from > to >=.
    QJsonObject old = root;
    old.remove(QStringLiteral("scriptBytecode"));
    old[QStringLiteral("fileVersion")] = 14;
    const QString oldPath = dir.filePath(QStringLiteral("schema14.ct3"));
    QFile of(oldPath);
    CHECK(of.open(QIODevice::WriteOnly));
    of.write(QJsonDocument(old).toJson());
    of.close();
    Configuration oldLoaded;
    CHECK(oldLoaded.loadFromFile(oldPath, &error));
    CHECK(oldLoaded.scriptBytecode().isEmpty());
}


// ---------------------------------------------------------------- format 2
//
// The .ct3 container itself: the preamble, the refusals, and — the case that
// matters most to anyone upgrading — that every format-1 file still opens.
//
// v1.1.3 shipped JSON .ct3 files to real users. If this function ever starts
// failing, those people cannot open their configurations, so it is written to
// build the old format by hand rather than by asking any current code to
// produce it: a migration test whose "old" input comes from the new writer
// tests nothing.
static void testBinaryConfigFormat()
{
    QTemporaryDir dir;
    CHECK(dir.isValid());
    QString error;

    Configuration cfg;
    cfg.setConfigTitle(QStringLiteral("Format Two"));
    Channel ch;
    ch.name = QStringLiteral("Distinctive Channel Name");
    ch.unit = QStringLiteral("rpm");
    ch.quantity = QStringLiteral("Rotational Speed");
    ch.dataType = QStringLiteral("u16");
    cfg.catalog().addOrUpdateUserChannel(ch);

    const QString path = dir.filePath(QStringLiteral("fmt2.ct3"));
    CHECK(cfg.saveToFile(path, &error));

    // ---- the preamble says what it should, and is readable without the key --
    QFile f(path);
    CHECK(f.open(QIODevice::ReadOnly));
    const QByteArray raw = f.readAll();
    f.close();

    CHECK(raw.startsWith(ct::kConfigPreambleMagic));
    CHECK(raw.size() > ct::kConfigPreambleBytes);
    const QByteArray preamble = raw.left(ct::kConfigPreambleBytes);
    CHECK(preamble.contains("format 3\r\n"));
    CHECK(preamble.contains("schema "));
    CHECK(preamble.contains("written-by "));
    // DOS end-of-file, so `type` at a command prompt stops here instead of
    // spraying ciphertext over the terminal.
    CHECK(preamble.contains('\x1a'));
    // Everything after the preamble is the sealed container, which begins with
    // the .ct3s magic — the same bytes, deliberately, because it is the same
    // container and there is only one implementation of it.
    CHECK(!raw.mid(ct::kConfigPreambleBytes).isEmpty());

    ct::ConfigFileInfo info;
    CHECK(ct::peekBinaryConfigFile(path, &info, &error));
    CHECK(info.formatVersion == ct::kConfigFileFormatVersion);
    CHECK(info.schemaVersion == kCurrentSchemaVersion);
    CHECK(!info.writtenBy.isEmpty());

    // The channel name is in the document and not in the file.
    Configuration back;
    CHECK(back.loadFromFile(path, &error));
    CHECK(back.configTitle() == QStringLiteral("Format Two"));
    CHECK(back.catalog().findByName(QStringLiteral("Distinctive Channel Name")).isValid());
    CHECK(!raw.contains("Distinctive Channel Name"));

    // ---- routing: a .ct3 is not a .ct3s and neither is mistaken for the other
    CHECK(ct::isBinaryConfigFile(path));
    CHECK(!ct::isSecureFile(path));
    Configuration::FilePeek peek;
    CHECK(Configuration::peekFile(path, &peek, &error));
    CHECK(!peek.secure);
    CHECK(!peek.requiresPassword); // a .ct3 has never needed one and still does not

    const QString securePath = dir.filePath(QStringLiteral("also.ct3s"));
    SecureSaveOptions opts;
    CHECK(cfg.saveSecureToFile(securePath, opts, &error));
    CHECK(ct::isSecureFile(securePath));
    CHECK(!ct::isBinaryConfigFile(securePath));

    // ---- a damaged body is refused WHOLE, not half-parsed -------------------
    //
    // Aimed at the SALT rather than at a byte picked by position, and the first
    // draft of this test got that wrong in an instructive way: most of the
    // carrier is unclaimed CSPRNG noise, so a bit flipped at the midpoint has
    // roughly even odds of landing somewhere that carries nothing, and the file
    // opens — correctly, because none of its content changed. A tamper test
    // that passes at random is worse than none.
    //
    // The salt is material by construction: it seeds both the chunk placement
    // and the wrap mask, so changing it moves every chunk and produces a wrong
    // file key. It sits at offset 12 of the container's own header, which
    // begins where the preamble ends.
    const auto writeFile = [&](const QString &name, const QByteArray &bytes) {
        const QString p = dir.filePath(name);
        QFile out(p);
        CHECK(out.open(QIODevice::WriteOnly));
        out.write(bytes);
        out.close();
        return p;
    };
    {
        QByteArray torn = raw;
        const int saltByte = ct::kConfigPreambleBytes + 12;
        torn[saltByte] = char(torn.at(saltByte) ^ 0x40);
        const QString tornPath = writeFile(QStringLiteral("torn.ct3"), torn);

        Configuration ruined;
        QString why;
        CHECK(!ruined.loadFromFile(tornPath, &why));
        CHECK(!why.isEmpty());
        // Still recognisably a configuration file, so the message is about
        // damage rather than about the file being some other thing entirely.
        CHECK(ct::isBinaryConfigFile(tornPath));
    }

    // NOT tested here, deliberately: that a byte changed in a slot the
    // container never claimed leaves the file openable. It is true, and it is
    // the reason the case above had to aim at the salt — but there is no slot a
    // test can name as unclaimed without reimplementing buildPlacement, because
    // the placement is a shuffle and material can land in the last slot as
    // readily as the first. An attempt at it here picked the final sixteen
    // bytes and failed, which is the flaky test this note exists to stop
    // somebody rewriting.

    // ---- truncation is refused too -----------------------------------------
    {
        const QString cutPath = dir.filePath(QStringLiteral("cut.ct3"));
        QFile cf(cutPath);
        CHECK(cf.open(QIODevice::WriteOnly));
        cf.write(raw.left(raw.size() / 2));
        cf.close();
        Configuration ruined;
        QString why;
        CHECK(!ruined.loadFromFile(cutPath, &why));
    }

    // ---- a preamble claiming the future is refused before anything decrypts -
    {
        QByteArray future = raw;
        future.replace("format 3\r\n", "format 9\r\n");
        const QString futurePath = dir.filePath(QStringLiteral("future.ct3"));
        QFile ff(futurePath);
        CHECK(ff.open(QIODevice::WriteOnly));
        ff.write(future);
        ff.close();
        Configuration ruined;
        QString why;
        CHECK(!ruined.loadFromFile(futurePath, &why));
        CHECK(why.contains(QLatin1String("newer version")));
    }

    // ---- FORMAT 1 STILL OPENS ----------------------------------------------
    //
    // Format 1 was an INDENTED JSON object: fileType, fileVersion, writtenBy,
    // and then the body's own keys at the top level. The body is unchanged
    // between the two formats by design — only the container moved — so it is
    // taken from the real writer here and re-wrapped, rather than re-spelled by
    // hand. Re-spelling it is what the first draft did, and it tested the
    // spelling: it named the catalog "channels" when the key is "userChannels",
    // so the channel silently did not survive a load that otherwise looked
    // fine. The hand-built old BODIES that pin the schema migrations belong to
    // those migrations' own tests and stay there.
    {
        QJsonObject legacy = configBodyOf(path);
        CHECK(legacy.value(QStringLiteral("fileType")).toString()
              == QLatin1String("CANTripleConfig"));
        legacy[QStringLiteral("writtenBy")] = QStringLiteral("1.1.3");
        legacy[QStringLiteral("configTitle")] = QStringLiteral("Written By The Old Build");

        const QString legacyPath = dir.filePath(QStringLiteral("format1.ct3"));
        QFile lf(legacyPath);
        CHECK(lf.open(QIODevice::WriteOnly));
        lf.write(QJsonDocument(legacy).toJson(QJsonDocument::Indented));
        lf.close();
        // Legible, which is the whole reason this is being left behind.
        QFile check1(legacyPath);
        CHECK(check1.open(QIODevice::ReadOnly));
        CHECK(check1.readAll().contains("Distinctive Channel Name"));
        check1.close();

        // Not mistaken for either binary format on the way in.
        CHECK(!ct::isBinaryConfigFile(legacyPath));
        CHECK(!ct::isSecureFile(legacyPath));
        Configuration::FilePeek oldPeek;
        CHECK(Configuration::peekFile(legacyPath, &oldPeek, &error));
        CHECK(!oldPeek.secure);
        CHECK(!oldPeek.requiresPassword);

        Configuration opened;
        CHECK(opened.loadFromFile(legacyPath, &error));
        CHECK(opened.configTitle() == QStringLiteral("Written By The Old Build"));
        CHECK(opened.catalog().findByName(QStringLiteral("Distinctive Channel Name")).isValid());

        // ---- and saving it converts it, with no user action ----------------
        // The whole migration story is this line: open the old one, save, and
        // the file on disk is format 2. There is deliberately no way back.
        const QString convertedPath = dir.filePath(QStringLiteral("converted.ct3"));
        CHECK(opened.saveToFile(convertedPath, &error));
        CHECK(ct::isBinaryConfigFile(convertedPath));
        QFile cvf(convertedPath);
        CHECK(cvf.open(QIODevice::ReadOnly));
        const QByteArray convertedRaw = cvf.readAll();
        cvf.close();
        CHECK(!convertedRaw.contains("Distinctive Channel Name"));
        CHECK(!convertedRaw.contains("Written By The Old Build"));

        Configuration reopened;
        CHECK(reopened.loadFromFile(convertedPath, &error));
        CHECK(reopened.configTitle() == QStringLiteral("Written By The Old Build"));
        CHECK(reopened.catalog()
                  .findByName(QStringLiteral("Distinctive Channel Name"))
                  .isValid());

        // Saving IN PLACE over the original works too, which is what File >
        // Save does to an old file and the one path a user actually takes.
        CHECK(opened.saveToFile(legacyPath, &error));
        CHECK(ct::isBinaryConfigFile(legacyPath));
        Configuration inPlace;
        CHECK(inPlace.loadFromFile(legacyPath, &error));
        CHECK(inPlace.configTitle() == QStringLiteral("Written By The Old Build"));
    }

    // ---- FORMAT 3: compressed inside the seal; format 2 still opens ----------
    // The sealed payload's stated length (the container header's payloadLength,
    // offset 36) against the compact JSON it holds: compressed, it is a fraction.
    {
        const auto payloadOf = [](const QByteArray &file) {
            const QByteArray h = file.mid(ct::kConfigPreambleBytes, 64);
            return h.size() == 64 ? int(qFromLittleEndian<quint32>(h.constData() + 36)) : -1;
        };
        const QByteArray json =
            QJsonDocument(configBodyOf(path)).toJson(QJsonDocument::Compact);
        CHECK(json.contains("Distinctive Channel Name")); // the body, inflated
        CHECK(payloadOf(raw) > 0);
        // This document is a few hundred bytes, so the difference shows on a real
        // one: three hundred channels compressed, against the same body sealed as
        // format 2 sealed it.
        {
            Configuration big;
            big.setConfigTitle(QStringLiteral("Three Hundred Channels"));
            for (int i = 0; i < 300; ++i) {
                Channel c = ch;
                c.name = QStringLiteral("Engine Channel %1").arg(i);
                big.catalog().addOrUpdateUserChannel(c);
            }
            const QString big3 = dir.filePath(QStringLiteral("big3.ct3"));
            const QString big2 = dir.filePath(QStringLiteral("big2.ct3"));
            CHECK(big.saveToFile(big3, &error));
            const QByteArray bigJson =
                QJsonDocument(configBodyOf(big3)).toJson(QJsonDocument::Compact);
            CHECK(ct::writeBinaryConfigFile(big2, bigJson, kCurrentSchemaVersion,
                                            QStringLiteral("1.2.7"), &error, 2));
            const auto bytesAt = [](const QString &file) {
                QFile in(file);
                return in.open(QIODevice::ReadOnly) ? in.readAll() : QByteArray();
            };
            const int p3 = payloadOf(bytesAt(big3)), p2 = payloadOf(bytesAt(big2));
            std::printf("  300 channels sealed            : format 3 %d B, format 2 %d B "
                        "(compact JSON %d B)\n",
                        p3, p2, int(bigJson.size()));
            CHECK(p3 > 0 && p2 > int(bigJson.size()) && p3 * 8 < p2);
        }

        // Format 2, as versions up to 1.2.7 wrote it: the JSON sealed as it is. It opens,
        // and it is the bigger of the two.
        const QString twoPath = dir.filePath(QStringLiteral("format2.ct3"));
        CHECK(ct::writeBinaryConfigFile(twoPath, json, kCurrentSchemaVersion,
                                        QStringLiteral("1.2.7"), &error, 2));
        ct::ConfigFileInfo twoInfo;
        CHECK(ct::peekBinaryConfigFile(twoPath, &twoInfo, &error) && twoInfo.formatVersion == 2);
        QFile tf(twoPath);
        CHECK(tf.open(QIODevice::ReadOnly));
        const QByteArray twoRaw = tf.readAll();
        tf.close();
        CHECK(payloadOf(twoRaw) > json.size() && !twoRaw.contains("Distinctive Channel Name"));
        Configuration two;
        CHECK(two.loadFromFile(twoPath, &error));
        CHECK(two.configTitle() == QStringLiteral("Format Two")
              && two.catalog().findByName(QStringLiteral("Distinctive Channel Name")).isValid());
        // ...and saved, it comes back as format 3.
        CHECK(two.saveToFile(twoPath, &error));
        CHECK(ct::peekBinaryConfigFile(twoPath, &twoInfo, &error) && twoInfo.formatVersion == 3);

        // The preamble is a label: lying about the format changes nothing, since
        // the marker inside the seal decides how the body is read.
        QByteArray relabelled = raw;
        relabelled.replace("format 3\r\n", "format 2\r\n");
        Configuration fromRelabelled;
        CHECK(fromRelabelled.loadFromFile(writeFile(QStringLiteral("relabelled.ct3"), relabelled),
                                          &error));
        CHECK(fromRelabelled.configTitle() == QStringLiteral("Format Two"));

        // A compressed body that would inflate past the 64 MB cap, or not to the
        // length it states, is refused by the reader itself (whatever the body
        // would have parsed as), and so the file is.
        const auto sealedWith = [&](const QByteArray &body) {
            SecureSaveOptions o;
            o.embeddedCommsKey = ct::kNoAccessKey;
            QByteArray blob;
            CHECK(ct::sealSecureBlob(body, o, &blob, &error));
            return raw.left(ct::kConfigPreambleBytes) + blob;
        };
        // A true stream of a byte past the cap: only the cap refuses it.
        QByteArray past = ct::kConfigPackedBodyMagic;
        past += qCompress(QByteArray(64 * 1024 * 1024 + 1, ' '), 1);
        QByteArray cut = ct::kConfigPackedBodyMagic;
        cut += qCompress(json, 9);
        cut.chop(8); // the stream cut short
        for (const QByteArray &bad : {past, cut}) {
            const QString badPath = writeFile(QStringLiteral("bad3.ct3"), sealedWith(bad));
            QByteArray body;
            QString why;
            CHECK(!ct::readBinaryConfigFile(badPath, &body, nullptr, &why) && body.isEmpty()
                  && why.contains(QLatin1String("damaged")));
            Configuration refused;
            CHECK(!refused.loadFromFile(badPath, &why));
        }
    }

    // ---- a file something else holds open still saves -----------------------
    // The reason config_file.cpp writes in place instead of using QSaveFile: an
    // atomic replace cannot overwrite a target another handle owns, which on
    // Windows means any folder OneDrive or Dropbox is syncing. QTemporaryFile
    // is the smallest honest stand-in for that, and this exact shape is what
    // caught the mistake the first time.
    {
        QTemporaryFile held;
        CHECK(held.open());
        const QString heldPath = held.fileName();
        held.close(); // closed, but the QTemporaryFile still owns the path
        CHECK(cfg.saveToFile(heldPath, &error));
        Configuration fromHeld;
        CHECK(fromHeld.loadFromFile(heldPath, &error));
        CHECK(fromHeld.configTitle() == QStringLiteral("Format Two"));
    }
}

// SCHEMA 20: a timer's trigger became a comparison, and every timer already on
// a user's disk is a channel name. The migration has to be exact rather than
// approximate — "start when this channel is non-zero" IS (channel NEQ 0) — and
// this is the case that proves it, because getting it wrong silently changes
// when somebody's timer runs.
static void testTimerTriggerMigration()
{
    // The pre-20 shape, spelled by hand. Taking it from the current writer
    // would test nothing: the writer no longer emits these keys.
    QJsonObject legacy;
    legacy[QStringLiteral("output")] = QStringLiteral("Lap Time");
    legacy[QStringLiteral("start")] = QStringLiteral("Beacon");
    legacy[QStringLiteral("stop")] = QStringLiteral("Pit Entry");
    legacy[QStringLiteral("countDown")] = false;
    legacy[QStringLiteral("active")] = true;

    const TimerRow t = TimerRow::fromJson(legacy);
    CHECK(t.outputChannel == QStringLiteral("Lap Time"));
    CHECK(t.startTerm.aChannel == QStringLiteral("Beacon"));
    CHECK(t.startTerm.op == COND_OP_NEQ);
    CHECK(!t.startTerm.bIsChannel);
    CHECK(qFuzzyIsNull(t.startTerm.bConst));
    CHECK(t.stopTerm.aChannel == QStringLiteral("Pit Entry"));
    CHECK(t.stopTerm.op == COND_OP_NEQ);

    // An ABSENT half stays absent. An empty "start" must not become a term
    // comparing the empty channel against zero, which would be a trigger the
    // mapper then refuses on a document that used to map cleanly.
    QJsonObject halfLegacy;
    halfLegacy[QStringLiteral("output")] = QStringLiteral("Stint");
    halfLegacy[QStringLiteral("start")] = QStringLiteral("Green Flag");
    const TimerRow half = TimerRow::fromJson(halfLegacy);
    CHECK(half.startTerm.aChannel == QStringLiteral("Green Flag"));
    CHECK(half.stopTerm.aChannel.isEmpty());
    CHECK(!half.stopTerm.isMessageOp());

    // And the new form round-trips, including a message operator, so the
    // written file says what was configured.
    TimerRow modern;
    modern.outputChannel = QStringLiteral("Since Frame");
    modern.startTerm.op = COND_OP_MSG_RX;
    modern.startTerm.aMessageBus = 2;
    modern.startTerm.aMessage = QStringLiteral("ECU Status");
    modern.stopTerm.aChannel = QStringLiteral("Engine RPM");
    modern.stopTerm.op = COND_OP_GT;
    modern.stopTerm.bConst = 4000;
    const TimerRow back = TimerRow::fromJson(modern.toJson());
    CHECK(back.startTerm.op == COND_OP_MSG_RX);
    CHECK(back.startTerm.aMessageBus == 2);
    CHECK(back.startTerm.aMessage == QStringLiteral("ECU Status"));
    CHECK(back.stopTerm.aChannel == QStringLiteral("Engine RPM"));
    CHECK(back.stopTerm.op == COND_OP_GT);
    CHECK(qAbs(back.stopTerm.bConst - 4000.0) < 0.0001);
}

// The "for" qualifier as it reaches disk. A new persisted field is worth its own
// case: absent must mean OFF, because that is what every file written before it
// existed says, and a default of anything else silently changes when those
// conditions fire.
// A hold time can only be asked of something that can HOLD. The Conditions
// editor refuses to tick one onto a message comparison, but the editor is only
// one road to the device: a file written before that rule, a package installed
// without opening the row, a readback from a device an older build configured.
// mapToDevice() is the chokepoint they all cross, so the rule has to hold here
// or it does not really hold at all.
// A COUNTER'S UNUSED INPUTS ARE DORMANT, NOT LIVE.
//
// Switching a counter's type keeps the inputs the old type used, so that
// switching back does not destroy what was typed. That only works if everything
// downstream agrees on which inputs the CURRENT type reads. They did not: the
// mapper, the validator and both cross-reference walks each excluded Rate and
// let Follow and Up/Down see each other's leftovers.
// RENAMING A MESSAGE REPOINTS WHAT NAMED IT.
//
// Message references are held by name and bus — there is no stable id to hold
// instead — so a rename in Communications Setup used to orphan every condition,
// timer trigger and counter input that keyed off it, silently. The row still
// read "when Engine Data is received" for a message that no longer existed and
// the first report was the Send refusing the whole configuration.
static void testRenamingAMessageRepointsWhatNamedIt()
{
    Configuration cfg;
    cfg.bus[0].enabled = true;
    cfg.bus[1].enabled = true;

    CommsSection rx;
    rx.name = QStringLiteral("Engine Data");
    rx.device = SectionDevice::ReceiveMessage;
    rx.baseAddress = 0x640;
    rx.messageLengthBytes = 8;
    cfg.bus[0].sections.append(rx);
    // A SAME-NAMED MESSAGE ON ANOTHER BUS, so the walk has to key on the bus and
    // not just the name. Renaming this one at the end must leave bus 1 alone.
    CommsSection other = rx;
    other.baseAddress = 0x641;
    cfg.bus[1].sections.append(other);

    for (const char *n : {"Frame Seen", "Since Frame", "Frames"}) {
        Channel ch;
        ch.name = QString::fromLatin1(n);
        ch.userDefined = true;
        cfg.catalog().addOrUpdateUserChannel(ch);
    }

    ConditionRow c;
    c.mode = ConditionMode::Momentary;
    c.outputChannel = QStringLiteral("Frame Seen");
    c.setTerms[0].op = COND_OP_MSG_RX;
    c.setTerms[0].aMessageBus = 1;
    c.setTerms[0].aMessage = QStringLiteral("Engine Data");
    cfg.conditionRows.append(c);

    TimerRow t;
    t.outputChannel = QStringLiteral("Since Frame");
    t.startTerm.op = COND_OP_MSG_RX;
    t.startTerm.aMessageBus = 1;
    t.startTerm.aMessage = QStringLiteral("Engine Data");
    cfg.timerRows.append(t);

    CounterRow n;
    n.outputChannel = QStringLiteral("Frames");
    n.mode = int(COUNTER_MODE_UPDOWN);
    n.upSource.kind = int(COUNTER_SRC_MSG_RX);
    n.upSource.messageBus = 1;
    n.upSource.message = QStringLiteral("Engine Data");
    cfg.counterRows.append(n);

    CHECK(mapToDevice(cfg).ok()); // sound before the rename

    // The rename exactly as Communications Setup commits one: the whole bus,
    // through applyBusSections.
    QList<CommsSection> next = cfg.bus[0].sections;
    next[0].name = QStringLiteral("Engine Status");
    QString refusal;
    const bool applied = cfg.applyBusSections(0, next, &refusal);
    if (!applied)
        std::printf("FAIL  applyBusSections refused the rename: %s\n", qPrintable(refusal));
    CHECK(applied);

    CHECK(cfg.conditionRows[0].setTerms[0].aMessage == QStringLiteral("Engine Status"));
    CHECK(cfg.timerRows[0].startTerm.aMessage == QStringLiteral("Engine Status"));
    CHECK(cfg.counterRows[0].upSource.message == QStringLiteral("Engine Status"));
    // Which is the point: it still maps, and Check Channels is quiet.
    CHECK(mapToDevice(cfg).ok());
    for (const ValidationIssue &v : validateConfiguration(cfg))
        CHECK(!v.message.contains(QStringLiteral("Engine Data")));

    // BUS 1's same-named message is renamed now. Nothing above pointed at bus 2,
    // so nothing above may move.
    QList<CommsSection> next2 = cfg.bus[1].sections;
    next2[0].name = QStringLiteral("Something Else");
    CHECK(cfg.applyBusSections(1, next2, &refusal));
    CHECK(cfg.conditionRows[0].setTerms[0].aMessage == QStringLiteral("Engine Status"));
    CHECK(cfg.timerRows[0].startTerm.aMessage == QStringLiteral("Engine Status"));
    CHECK(cfg.counterRows[0].upSource.message == QStringLiteral("Engine Status"));

    // DELETING one is the case a rename cannot cover, and it must be reported at
    // the rows that have the problem rather than by the Send refusing. All three
    // are asked — timers used to defer this to the mapper and say nothing here.
    QList<CommsSection> gone;
    CHECK(cfg.applyBusSections(0, gone, &refusal));
    int condSaid = 0, timerSaid = 0, counterSaid = 0;
    for (const ValidationIssue &v : validateConfiguration(cfg)) {
        if (v.severity != ValidationIssue::Error
            || !v.message.contains(QStringLiteral("has no message named")))
            continue;
        if (v.location.startsWith(QStringLiteral("User Condition")))
            ++condSaid;
        else if (v.location.startsWith(QStringLiteral("Timer")))
            ++timerSaid;
        else if (v.location.startsWith(QStringLiteral("Counter")))
            ++counterSaid;
    }
    CHECK(condSaid == 1);
    CHECK(timerSaid == 1);
    CHECK(counterSaid == 1);
}

static void testCounterUnusedInputsStayDormant()
{
    Configuration cfg;
    cfg.bus[0].enabled = true;

    Channel out;
    out.name = QStringLiteral("Trip Count");
    out.userDefined = true;
    cfg.catalog().addOrUpdateUserChannel(out);
    Channel src;
    src.name = QStringLiteral("Door Sw");
    src.userDefined = true;
    cfg.catalog().addOrUpdateUserChannel(src);
    Channel fol;
    fol.name = QStringLiteral("Gear");
    fol.userDefined = true;
    cfg.catalog().addOrUpdateUserChannel(fol);

    // A Follow counter carrying an Up left over from when it was an Up/Down
    // counter — and the message that Up names does not exist. Resolving it
    // used to be an ERROR, and main_window treats any mapper error as fatal, so
    // the whole configuration could not be sent because of an input this
    // counter does not read.
    CounterRow c;
    c.outputChannel = QStringLiteral("Trip Count");
    c.mode = int(COUNTER_MODE_FOLLOW);
    c.followChannel = QStringLiteral("Gear");
    c.upSource.kind = int(COUNTER_SRC_MSG_RX);
    c.upSource.messageBus = 1;
    c.upSource.message = QStringLiteral("LongGone");
    c.downChannel = QStringLiteral("Door Sw");
    cfg.counterRows.append(c);

    const MappingResult mr = mapToDevice(cfg);
    CHECK(mr.ok());
    CHECK(mr.tables.counters.size() == 1);
    if (!mr.tables.counters.isEmpty()) {
        const CounterConfig &wc = mr.tables.counters[0];
        CHECK(wc.up_signal_idx == SIG_MSG_NONE);
        CHECK(wc.down_signal_idx == SIG_MSG_NONE);
        CHECK(wc.input_kinds == 0); // the dead message left no kind behind
        CHECK(wc.follow_signal_idx != SIG_MSG_NONE);
    }
    // Check Channels must not claim the counter reads Door Sw either, or the
    // channel can never be tidied away.
    for (const ValidationIssue &v : validateConfiguration(cfg))
        CHECK(!v.message.contains(QStringLiteral("LongGone")));

    // The mirror image: an Up/Down counter whose Follow is left over. A stale
    // Follow channel used to be resolved, which spent a device signal slot on
    // an input the counter does not read.
    cfg.counterRows[0].mode = int(COUNTER_MODE_UPDOWN);
    cfg.counterRows[0].upSource = CounterSource{};
    cfg.counterRows[0].upChannel = QStringLiteral("Door Sw");
    const MappingResult ud = mapToDevice(cfg);
    CHECK(ud.ok());
    if (!ud.tables.counters.isEmpty()) {
        CHECK(ud.tables.counters[0].follow_signal_idx == SIG_MSG_NONE);
        CHECK(ud.tables.counters[0].up_signal_idx != SIG_MSG_NONE);
    }
}

// Message inputs were never validated at all, so the first report of a broken
// one was the Send refusing the whole configuration and naming the mapper.
static void testCounterMessageInputsAreValidated()
{
    Configuration cfg;
    cfg.bus[0].enabled = true;
    Channel out;
    out.name = QStringLiteral("Frames");
    out.userDefined = true;
    cfg.catalog().addOrUpdateUserChannel(out);

    CommsSection rx;
    rx.name = QStringLiteral("Engine Data");
    rx.device = SectionDevice::ReceiveMessage;
    rx.baseAddress = 0x640;
    rx.messageLengthBytes = 8;
    cfg.bus[0].sections.append(rx);

    const auto errorsFor = [](const Configuration &doc, const QString &needle) {
        int n = 0;
        for (const ValidationIssue &v : validateConfiguration(doc))
            if (v.severity == ValidationIssue::Error && v.message.contains(needle))
                ++n;
        return n;
    };

    // A message kind with nothing selected. Reachable directly: the picker is
    // empty on a document with no sections, so OK is accepted with no message.
    CounterRow c;
    c.outputChannel = QStringLiteral("Frames");
    c.mode = int(COUNTER_MODE_UPDOWN);
    c.upSource.kind = int(COUNTER_SRC_MSG_RX);
    cfg.counterRows.append(c);
    CHECK(errorsFor(cfg, QStringLiteral("no message selected")) == 1);

    // A message that named a section which has since gone.
    cfg.counterRows[0].upSource.messageBus = 1;
    cfg.counterRows[0].upSource.message = QStringLiteral("Deleted Msg");
    CHECK(errorsFor(cfg, QStringLiteral("has no message named")) == 1);

    // A real one is clean — and specifically must NOT be warned about as a
    // counter with neither an Up nor a Down, which it plainly has.
    cfg.counterRows[0].upSource.message = QStringLiteral("Engine Data");
    CHECK(errorsFor(cfg, QStringLiteral("message")) == 0);
    for (const ValidationIssue &v : validateConfiguration(cfg))
        CHECK(!v.message.contains(QStringLiteral("neither an Up nor a Down")));
}

// A CAN Triple (1.x), and a 2.0 before 2.0.3, read a timer's message triggers
// on the 10 ms pass alone, after each frame has spent its event, and step a
// counter on an event only when its previous evaluation saw none: a Message
// Received trigger never fires there, and back-to-back frames count once. That
// firmware is frozen, so validation says so, on those targets alone and of the
// inputs a row reads (DeviceCapacity::actsOnEveryMessageEvent).
static void testMessageEventsWarnOnOlderTargets()
{
    Configuration cfg;
    cfg.bus[0].enabled = true;
    cfg.bus[1].enabled = true;
    for (const char *n : {"Since Frame", "Until Sent", "Frames", "Changes", "Gear", "Run"}) {
        Channel ch;
        ch.name = QString::fromLatin1(n);
        ch.userDefined = true;
        cfg.catalog().addOrUpdateUserChannel(ch);
    }
    CommsSection rx;
    rx.name = QStringLiteral("Engine Data");
    rx.device = SectionDevice::ReceiveMessage;
    rx.baseAddress = 0x640;
    rx.messageLengthBytes = 8;
    cfg.bus[0].sections.append(rx);
    CommsSection tx;
    tx.name = QStringLiteral("Status Out");
    tx.device = SectionDevice::TransmitMessage;
    tx.baseAddress = 0x700;
    tx.messageLengthBytes = 8;
    cfg.bus[1].sections.append(tx);

    TimerRow onRx; // starts on a received message
    onRx.outputChannel = QStringLiteral("Since Frame");
    onRx.startTerm.op = COND_OP_MSG_RX;
    onRx.startTerm.aMessageBus = 1;
    onRx.startTerm.aMessage = QStringLiteral("Engine Data");
    cfg.timerRows.append(onRx);
    TimerRow onTx; // runs from a channel, stops on a transmitted message
    onTx.outputChannel = QStringLiteral("Until Sent");
    onTx.startTerm.aChannel = QStringLiteral("Run");
    onTx.startTerm.op = COND_OP_NEQ;
    onTx.stopTerm.op = COND_OP_MSG_TX;
    onTx.stopTerm.aMessageBus = 2;
    onTx.stopTerm.aMessage = QStringLiteral("Status Out");
    cfg.timerRows.append(onTx);

    CounterRow frames; // up on a received message, down on a transmitted one
    frames.outputChannel = QStringLiteral("Frames");
    frames.mode = int(COUNTER_MODE_UPDOWN);
    frames.upSource.kind = int(COUNTER_SRC_MSG_RX);
    frames.upSource.messageBus = 1;
    frames.upSource.message = QStringLiteral("Engine Data");
    frames.downSource.kind = int(COUNTER_SRC_MSG_TX);
    frames.downSource.messageBus = 2;
    frames.downSource.message = QStringLiteral("Status Out");
    cfg.counterRows.append(frames);
    // A Follow counter with an Up left over from Up/Down, and an Enable on a
    // frame: neither is a count, so neither is warned about.
    CounterRow follow;
    follow.outputChannel = QStringLiteral("Changes");
    follow.mode = int(COUNTER_MODE_FOLLOW);
    follow.followChannel = QStringLiteral("Gear");
    follow.upSource = frames.upSource;
    follow.enableSource = frames.upSource;
    cfg.counterRows.append(follow);

    const auto warned = [](const Configuration &doc, const QString &where, const QString &needle) {
        int n = 0;
        for (const ValidationIssue &v : validateConfiguration(doc))
            if (v.severity == ValidationIssue::Warning && v.location == where
                && v.message.contains(needle))
                ++n;
        return n;
    };

    // The original CAN Triple: a document's built-in target.
    CHECK(!cfg.capacity().actsOnEveryMessageEvent());
    CHECK(warned(cfg, QStringLiteral("Timer 1"),
                 QStringLiteral("start: CAN 1 'Engine Data' received never fires on a CAN "
                                "Triple, which"))
          == 1);
    CHECK(warned(cfg, QStringLiteral("Timer 2"),
                 QStringLiteral("stop: CAN 2 'Status Out' transmitted fires on a CAN Triple "
                                "only when"))
          == 1);
    CHECK(warned(cfg, QStringLiteral("Timer 2"), QStringLiteral("start:")) == 0); // a channel
    CHECK(warned(cfg, QStringLiteral("Counter 1"),
                 QStringLiteral("up: on a CAN Triple, frames of CAN 1 'Engine Data'"))
          == 1);
    CHECK(warned(cfg, QStringLiteral("Counter 1"),
                 QStringLiteral("down: on a CAN Triple, transmissions of CAN 2 'Status Out'"))
          == 1);
    CHECK(warned(cfg, QStringLiteral("Counter 2"), QStringLiteral("Engine Data")) == 0);

    // An inactive row says nothing.
    cfg.timerRows[0].active = false;
    CHECK(warned(cfg, QStringLiteral("Timer 1"), QStringLiteral("never fires")) == 0);
    cfg.timerRows[0].active = true;

    // A CAN Triple 2.0 before 2.0.3 (its names in the label store, no plan)
    // does the same, and is named for what it is.
    cfg.setCapacity(labelStoreTarget());
    CHECK(warned(cfg, QStringLiteral("Timer 1"),
                 QStringLiteral("never fires on a CAN Triple 2.0 before firmware 2.0.3,"))
          == 1);
    CHECK(warned(cfg, QStringLiteral("Counter 1"),
                 QStringLiteral("up: on a CAN Triple 2.0 before firmware 2.0.3,"))
          == 1);

    // From 2.0.3, which came with the plan, every event counts: nothing to say.
    cfg.setCapacity(planTarget());
    CHECK(cfg.capacity().actsOnEveryMessageEvent());
    for (const char *row : {"Timer 1", "Timer 2", "Counter 1", "Counter 2"})
        CHECK(warned(cfg, QString::fromLatin1(row), QStringLiteral("10 ms")) == 0);
}

static void testQualifyMaskDropsMessageComparisonsAtTheMapper()
{
    Configuration cfg;
    cfg.bus[0].enabled = true;

    CommsSection rx;
    rx.name = QStringLiteral("Engine Data");
    rx.device = SectionDevice::ReceiveMessage;
    rx.baseAddress = 0x640;
    rx.messageLengthBytes = 8;
    cfg.bus[0].sections.append(rx);

    Channel out;
    out.name = QStringLiteral("Frame Seen");
    out.userDefined = true;
    cfg.catalog().addOrUpdateUserChannel(out);
    Channel src;
    src.name = QStringLiteral("Coolant");
    src.userDefined = true;
    cfg.catalog().addOrUpdateUserChannel(src);

    // Comparison 1 is a channel test, which CAN be held. Comparison 2 is a
    // received frame, which cannot — it is true for one evaluation pass by
    // construction. The document asks for both to be timed, which is the state
    // a pre-fix build could write.
    ConditionRow c;
    c.mode = ConditionMode::Momentary;
    c.outputChannel = QStringLiteral("Frame Seen");
    c.setTerms.clear();
    ConditionTermRow chan;
    chan.aChannel = QStringLiteral("Coolant");
    chan.op = COND_OP_GT;
    chan.bConst = 105.0;
    ConditionTermRow msg;
    msg.op = COND_OP_MSG_RX;
    msg.aMessageBus = 1;
    msg.aMessage = QStringLiteral("Engine Data");
    c.setTerms << chan << msg;
    c.setJoiners << int(COND_JOIN_AND);
    c.qualifySetMs = 2000;
    c.qualifySetTerms = 0x03;
    cfg.conditionRows.append(c);

    const MappingResult mr = mapToDevice(cfg);
    CHECK(mr.ok());
    CHECK(mr.tables.conditions.size() == 1);
    if (!mr.tables.conditions.isEmpty()) {
        const ConditionConfig &cc = mr.tables.conditions[0];
        // The duration survives...
        CHECK(cc.set_qualify_cs == 200);
        // ...the channel comparison keeps its bit, and the message comparison
        // loses it. 0x03 would have made the device wait forever.
        CHECK(cc.set_qualify_terms == 0x01);
    }

    // And a mask naming ONLY message comparisons comes out empty rather than
    // being passed along to a device that cannot satisfy any of it.
    cfg.conditionRows[0].qualifySetTerms = 0x02;
    const MappingResult only = mapToDevice(cfg);
    CHECK(only.ok());
    if (!only.tables.conditions.isEmpty())
        CHECK(only.tables.conditions[0].set_qualify_terms == 0x00);
}

static void testConditionQualifierPersists()
{
    QJsonObject legacy;
    legacy[QStringLiteral("output")] = QStringLiteral("Overheat");
    legacy[QStringLiteral("mode")] = 1;
    const ConditionRow old = ConditionRow::fromJson(legacy);
    CHECK(old.qualifySetMs == 0);
    CHECK(old.qualifyResetMs == 0);
    CHECK(old.qualifySetTerms == 0);
    CHECK(old.qualifyResetTerms == 0);

    // BOTH SIDES, INDEPENDENTLY — the shape this exists for is "set at once,
    // clear only after the fault has been gone a while", so a writer that
    // collapsed the two into one would pass a same-value test and fail this.
    ConditionRow c;
    c.outputChannel = QStringLiteral("Overheat");
    c.setTerms[0].aChannel = QStringLiteral("Coolant");
    c.setTerms[0].op = COND_OP_GT;
    c.setTerms[0].bConst = 105;
    c.resetTerms[0].aChannel = QStringLiteral("Coolant");
    c.resetTerms[0].op = COND_OP_LT;
    c.resetTerms[0].bConst = 95;
    c.qualifySetMs = 5000;
    c.qualifySetTerms = 0x01;
    c.qualifyResetMs = 30000;
    c.qualifyResetTerms = 0;
    const ConditionRow back = ConditionRow::fromJson(c.toJson());
    CHECK(back.qualifySetMs == 5000);
    CHECK(back.qualifySetTerms == 0x01);
    CHECK(back.qualifyResetMs == 30000);
    CHECK(back.qualifyResetTerms == 0);

    // The one-sided spelling this briefly had, never released, reads as the SET
    // side. Anything written in that window meant exactly that.
    QJsonObject oneSided;
    oneSided[QStringLiteral("output")] = QStringLiteral("Overheat");
    // WITH a mode, because the qualifier only ever existed in the modes form —
    // fromJson routes the older shapes down a different branch entirely, and a
    // fixture without it tests that branch rather than this migration.
    oneSided[QStringLiteral("mode")] = 1;
    oneSided[QStringLiteral("qualifyMs")] = 2500;
    oneSided[QStringLiteral("qualifyTerms")] = 0x02;
    const ConditionRow migrated = ConditionRow::fromJson(oneSided);
    CHECK(migrated.qualifySetMs == 2500);
    CHECK(migrated.qualifySetTerms == 0x02);
    CHECK(migrated.qualifyResetMs == 0);

    // Off carries NO trace of the feature, per side: a condition that qualifies
    // only its Set writes no Reset keys at all.
    ConditionRow setOnly = c;
    setOnly.qualifyResetMs = 0;
    setOnly.qualifyResetTerms = 0x01; // set, but meaningless without a duration
    const QJsonObject o = setOnly.toJson();
    CHECK(o.contains(QStringLiteral("qualifySetMs")));
    CHECK(!o.contains(QStringLiteral("qualifyResetMs")));
    CHECK(!o.contains(QStringLiteral("qualifyResetTerms")));
    CHECK(ConditionRow::fromJson(o).qualifyResetTerms == 0);
}

// testFleetDocument is GONE. It pinned that a plain .ct3 dropped the fleet key
// while a .ct3s kept it. Neither file carries any fleet field now; a .ct3s
// carries a SecurePackagePolicy in its sealed payload prefix instead, and the
// round-trip beside the secure-file cases is what pins that.

static void testProtectedDocument()
{
    const QString pass = QStringLiteral("vendor-comms-secret");

    Configuration cfg;
    cfg.bus[0].enabled = true;
    for (const char *name : {"Secret RPM", "Secret Temp", "Open Speed"}) {
        Channel c;
        c.name = QString::fromUtf8(name);
        c.userDefined = true;
        cfg.catalog().addOrUpdateUserChannel(c);
    }

    CommsSection secret;
    secret.name = QStringLiteral("Proprietary ECU Feed");
    secret.device = SectionDevice::ReceiveMessage;
    secret.alignment = SectionAlignment::WordSwap;
    secret.baseAddress = 0x7AB;
    secret.messageLengthBytes = 8;
    secret.protection = CommsProtection::Protected;
    for (const auto &spec : {std::make_pair(QStringLiteral("Secret RPM"), 0),
                             std::make_pair(QStringLiteral("Secret Temp"), 16)}) {
        CommsChannelRow r;
        r.channelName = spec.first;
        r.startBit = spec.second;
        r.bitLength = 16;
        secret.rows.append(r);
    }
    cfg.bus[0].sections.append(secret);

    CommsSection open;
    open.name = QStringLiteral("Wheel Speeds");
    open.device = SectionDevice::ReceiveMessage;
    open.baseAddress = 0x123;
    open.messageLengthBytes = 8;
    CommsChannelRow openRow;
    openRow.channelName = QStringLiteral("Open Speed");
    openRow.startBit = 0;
    openRow.bitLength = 16;
    open.rows.append(openRow);
    cfg.bus[0].sections.append(open);

    // ---- a marking with NOTHING BEHIND IT conceals, even here ----
    // This block asserted the reverse until 2.3.2: "with no password nothing is
    // withheld, and that is deliberate — there is nobody a password-less
    // document could sensibly be withheld from." The reasoning failed in the one
    // case that matters. Every section a Get produces is exactly this shape — a
    // tier with no key, because the wire's field is reserved[4] — so the rule
    // handed back every message its author had marked. No password existing is
    // not a reason to show the protocol; it is the reason nothing can open it.
    CHECK(!cfg.hasCommsPassword());
    CHECK(cfg.commsRevealed());
    CHECK(cfg.bus[0].sections[0].messageKey == kNoAccessKey);
    CHECK(cfg.isChannelConcealed(QStringLiteral("Secret RPM")));
    CHECK(cfg.concealedChannelNames().contains(QStringLiteral("Secret RPM")));
    // The unmarked message beside it is untouched throughout: the point is to
    // protect the protocol, not the outputs.
    CHECK(!cfg.isChannelConcealed(QStringLiteral("Open Speed")));

    // The MARKING'S OWN password, which is what guards a Protected section as of
    // 2.3.1 and, as of 2.3.2, the only thing that does. The document-wide Edit
    // Protected Comms password reveals nothing at any tier now: a keyless
    // Protected section used to fall back to it, and since the wire carries no
    // key that arm published every section any Get produced.
    const AccessKey secretKey = deriveAccessKey(QStringLiteral("proprietary-own"));
    cfg.bus[0].sections[0].messageKey = secretKey;
    CHECK(cfg.isChannelConcealed(QStringLiteral("Secret RPM")));
    cfg.grantSectionAccess(0, cfg.bus[0].sections[0]);
    CHECK(!cfg.isChannelConcealed(QStringLiteral("Secret RPM")));
    CHECK(!cfg.bus[0].sections[0].isConcealed(cfg.isSectionRevealed(cfg.bus[0].sections[0])));

    // ---- setting the password ----
    CHECK(cfg.setCommsPassword(pass));
    CHECK(cfg.hasCommsPassword());
    CHECK(cfg.accessVerifiers().isSet(AccessFunction::EditProtectedComms));
    // Only that one function is a document concern. Send and Get say what a
    // UNIT will do for you, not what a file will show you, so a .ct3 has no
    // business holding them.
    CHECK(!cfg.accessVerifiers().isSet(AccessFunction::SendConfiguration));
    CHECK(!cfg.accessVerifiers().isSet(AccessFunction::GetConfiguration));
    // Setting a password must not lock its author out of the document they were
    // editing a moment ago.
    CHECK(cfg.commsRevealed());

    // ---- concealed: the message and its channels are both withheld ----
    // Every assertion below follows the CONCEALMENT half of the old
    // isChannelProtected(), which 2.3.0 split in two. The old predicate was
    // lifted by the password, and that is what these lines have always pinned,
    // so isChannelConcealed is the one that inherits them. The other half —
    // isChannelEditLocked, which the password does NOT lift — has no coverage
    // here; see the note at the head of this function.
    // concealProtectedComms() drops every per-section grant as well as the
    // document flag, which is what re-conceals the section here.
    cfg.concealProtectedComms();
    CHECK(!cfg.commsRevealed());
    CHECK(cfg.bus[0].sections[0].isConcealed(cfg.isSectionRevealed(cfg.bus[0].sections[0])));
    CHECK(!cfg.bus[0].sections[1].isConcealed(cfg.isSectionRevealed(cfg.bus[0].sections[1])));
    CHECK(cfg.isChannelConcealed(QStringLiteral("Secret RPM")));
    CHECK(cfg.isChannelConcealed(QStringLiteral("Secret Temp")));
    // A channel carried only by an unprotected message is withheld from nobody —
    // the point is to protect the protocol, not the outputs.
    CHECK(!cfg.isChannelConcealed(QStringLiteral("Open Speed")));
    CHECK(!cfg.isChannelConcealed(QStringLiteral("Nothing Uses This")));
    // Matching is by channel, not by spelling of the moment: the grids look
    // names up however the user typed them.
    CHECK(cfg.isChannelConcealed(QStringLiteral("secret rpm")));
    const QStringList locked = cfg.concealedChannelNames();
    CHECK(locked.size() == 2);
    CHECK(locked.contains(QStringLiteral("Secret RPM")));
    CHECK(!locked.contains(QStringLiteral("Open Speed")));

    // ---- the wrong document password changes nothing; the right one changes
    // ---- nothing either, and that is 2.3.2 ----
    // revealProtectedComms still verifies what it always verified, and it still
    // gates setCommsPassword. What it no longer does is open a section: this
    // message is guarded by ITS OWN password, and one password sitting in the
    // same file as every Protected message in it was never a proof about any of
    // them individually.
    CHECK(!cfg.revealProtectedComms(QStringLiteral("not it")));
    CHECK(!cfg.commsRevealed());
    CHECK(cfg.isChannelConcealed(QStringLiteral("Secret RPM")));
    CHECK(cfg.revealProtectedComms(pass));
    CHECK(cfg.commsRevealed());
    CHECK(cfg.isChannelConcealed(QStringLiteral("Secret RPM")));

    // The section's own password, proved, is what withholds nothing any more.
    // Note what this does NOT say as of 2.3.0: those channels are still
    // EDIT-LOCKED, and stay so until the section's tier is actually lowered.
    // Unlocking buys viewing and the right to untick the box, nothing more.
    cfg.grantSectionAccess(0, cfg.bus[0].sections[0]);
    CHECK(!cfg.isChannelConcealed(QStringLiteral("Secret RPM")));
    CHECK(!cfg.isChannelConcealed(QStringLiteral("Secret Temp")));
    CHECK(cfg.concealedChannelNames().isEmpty());

    QTemporaryDir dir;
    CHECK(dir.isValid());
    QString err;
    const QString path = dir.filePath(QStringLiteral("protected.ct3"));

    // ---- the tier and the verifier survive a plain .ct3 round trip ----
    {
        CHECK(cfg.saveToFile(path, &err));
        Configuration back;
        CHECK(back.loadFromFile(path, &err));
        CHECK(back.bus[0].sections.size() == 2);
        if (back.bus[0].sections.size() == 2) {
            CHECK(back.bus[0].sections[0].protection == CommsProtection::Protected);
            // Not merely "less than Protected": None is spelled by OMITTING the
            // key, so an ordinary section must come back with no trace of the
            // feature rather than with some weaker tier read out of a default.
            CHECK(back.bus[0].sections[1].protection == CommsProtection::None);
        }
        // A session grant is not something a file can carry, so it opens
        // concealed however it was saved.
        CHECK(back.hasCommsPassword());
        CHECK(!back.commsRevealed());
        CHECK(back.isChannelConcealed(QStringLiteral("Secret RPM")));
        // ...and the document password still verifies out of the file's own
        // verifier, while opening nothing. The SECTION's key came through the
        // round trip too, which is what makes the message openable again — a
        // grant taken against the key the file carries.
        CHECK(back.revealProtectedComms(pass));
        CHECK(back.isChannelConcealed(QStringLiteral("Secret RPM")));
        CHECK(back.bus[0].sections[0].messageKey == secretKey);
        back.grantSectionAccess(0, back.bus[0].sections[0]);
        CHECK(!back.isChannelConcealed(QStringLiteral("Secret RPM")));

        // THE POINT OF FORMAT 2, asserted against the bytes on disk rather
        // than inferred from the fact that a container was used. A format-1
        // .ct3 carried every one of these strings in the clear; this file
        // carries none of them, so the channel name and the message structure
        // are no longer findable with a text search of the drive.
        QFile f(path);
        CHECK(f.open(QIODevice::ReadOnly));
        const QByteArray raw = f.readAll();
        f.close();
        CHECK(!raw.contains("Secret RPM"));
        CHECK(!raw.contains("sections"));
        CHECK(!raw.contains("fileVersion"));
        // The CAN ID is checked as the JSON spelling rather than as the bare
        // three characters "7AB". Three bytes turn up in forty kilobytes of
        // CSPRNG noise about once in four hundred runs, and a suite that fails
        // one build in four hundred teaches people to re-run it.
        CHECK(!raw.contains("\"7AB\""));
        // Never in any format, and the reason this line predates the change:
        // the password is not in the file, sealed or otherwise.
        CHECK(!raw.contains(pass.toUtf8()));

        // The preamble IS legible, and only the preamble. That is deliberate:
        // a person, a support ticket or a script can see what the file is and
        // which schema it holds without this program and without the key.
        CHECK(raw.startsWith(ct::kConfigPreambleMagic));
        CHECK(raw.contains("schema "));
        CHECK(!raw.mid(ct::kConfigPreambleBytes).contains("schema "));
        // Two saves of the same document share no bytes: the container keys
        // and pads each one independently. Worth pinning, because a writer that
        // quietly became deterministic would be one that stopped encrypting.
        const QString twin = dir.filePath(QStringLiteral("twin.ct3"));
        CHECK(cfg.saveToFile(twin, &err));
        QFile tf(twin);
        CHECK(tf.open(QIODevice::ReadOnly));
        const QByteArray twinRaw = tf.readAll();
        tf.close();
        CHECK(twinRaw.mid(ct::kConfigPreambleBytes) != raw.mid(ct::kConfigPreambleBytes));
        // ...while the preamble, which says nothing secret, is identical.
        CHECK(twinRaw.left(ct::kConfigPreambleBytes) == raw.left(ct::kConfigPreambleBytes));

        Configuration::FilePeek fp;
        CHECK(Configuration::peekFile(path, &fp, &err));
        CHECK(!fp.secure);
        CHECK(!fp.requiresPassword);
        CHECK(fp.commsProtected); // what the Open path prompts off
    }

    // ---- a pre-v19 file wrote the flag as "hidden" ----
    // The rename is a source-level one. A file written by the old build has to
    // still open with its message protected, or every configuration already on
    // a customer's disk silently loses the protection it was saved with.
    //
    // 2.3.0 makes this the sharpest trap in the whole migration, so read the
    // assertion below carefully before "fixing" it: the legacy key is literally
    // spelled "hidden" and the new tier ladder has a Hidden in it, but they are
    // NOT the same thing. This key is the direct ancestor of protectedComms, so
    // it maps to Protected. Re-pointing it at CommsProtection::Hidden because
    // the names match would look like a tidy-up in review and would silently
    // downgrade every schema-7 file on disk.
    {
        QJsonObject section;
        section["name"] = QStringLiteral("Legacy Secret");
        section["device"] = QStringLiteral("receive");
        section["baseAddress"] = QStringLiteral("6A1");
        section["messageLength"] = 8;
        section["hidden"] = true;
        QJsonObject busObj;
        busObj["enabled"] = true;
        busObj["sections"] = QJsonArray{section};
        QJsonObject root;
        root["fileType"] = QStringLiteral("CANTripleConfig");
        root["fileVersion"] = 2;
        root["buses"] = QJsonArray{busObj};
        const QString legacyPath = dir.filePath(QStringLiteral("legacy-hidden.ct3"));
        QFile lf(legacyPath);
        CHECK(lf.open(QIODevice::WriteOnly));
        lf.write(QJsonDocument(root).toJson());
        lf.close();

        Configuration legacy;
        CHECK(legacy.loadFromFile(legacyPath, &err));
        CHECK(legacy.bus[0].sections.size() == 1);
        if (legacy.bus[0].sections.size() == 1)
            CHECK(legacy.bus[0].sections[0].protection == CommsProtection::Protected);
    }

    // ---- the same document as a .ct3s: nothing legible left on disk ----
    {
        const QString spath = dir.filePath(QStringLiteral("protected.ct3s"));
        SecureSaveOptions opts;
        opts.embeddedCommsKey = AccessKey(0x0BADC0DEu);

        // Saving secure is refused while the protected messages are concealed:
        // the body has to be assembled in full to be sealed, and a session that
        // cannot see those messages must not be the one that rewrites the file
        // carrying them.
        Configuration concealed;
        CHECK(concealed.loadFromFile(path, &err));
        CHECK(!concealed.commsRevealed());
        // KEYED and concealed, and it SAVES. The refusal this used to assert
        // is gone: a .ct3s was always sealed, so writing one discloses nothing
        // the session could read, and what comes back out carries the same tier
        // and the same messageKey. The marking is enforced at the editor, not
        // at the writer.
        CHECK(concealed.anyKeyedSectionConcealed());
        const QString stillLocked = dir.filePath(QStringLiteral("still-locked.ct3s"));
        CHECK(concealed.saveSecureToFile(stillLocked, opts, &err));
        {
            // And it comes back locked. A writer that quietly dropped the tier
            // or the key would pass the line above and be the actual disaster.
            Configuration reread;
            CHECK(reread.loadFromFile(stillLocked, &err));
            CHECK(reread.anyKeyedSectionConcealed());
            // Compared against what went IN rather than against a literal
            // count: this document's shape belongs to the case above and a
            // hard-coded 1 was simply wrong about it.
            for (int b = 0; b < 3; ++b) {
                CHECK(reread.bus[b].sections.size() == concealed.bus[b].sections.size());
                for (int i = 0; i < reread.bus[b].sections.size()
                     && i < concealed.bus[b].sections.size(); ++i) {
                    CHECK(reread.bus[b].sections[i].protection
                          == concealed.bus[b].sections[i].protection);
                    CHECK(reread.bus[b].sections[i].messageKey
                          == concealed.bus[b].sections[i].messageKey);
                }
            }
        }

        CHECK(!cfg.anyKeyedSectionConcealed()); // the grant taken above
        CHECK(cfg.saveSecureToFile(spath, opts, &err));
        CHECK(cfg.isSecureFile());
        CHECK(ct::isSecureFile(spath));
        QFile f(spath);
        CHECK(f.open(QIODevice::ReadOnly));
        const QByteArray raw = f.readAll();
        f.close();
        CHECK(!raw.contains("7AB"));
        CHECK(!raw.contains("Secret RPM"));
        CHECK(!raw.contains("CANTripleConfig"));
        // The unprotected message goes opaque with the rest of it: the format
        // hides the document, not the ticked boxes inside it.
        CHECK(!raw.contains("Wheel Speeds"));

        Configuration::FilePeek fp;
        CHECK(Configuration::peekFile(spath, &fp, &err));
        CHECK(fp.secure);
        CHECK(!fp.requiresPassword);

        Configuration reopened;
        CHECK(reopened.loadFromFile(spath, &err));
        CHECK(reopened.isSecureFile());
        CHECK(reopened.bus[0].sections.size() == 2);
        if (reopened.bus[0].sections.size() == 2)
            CHECK(reopened.bus[0].sections[0].protection == CommsProtection::Protected);
        // The file carries the 4-byte key so a customer can satisfy a DEVICE's
        // protected-comms gate without ever holding the password...
        CHECK(reopened.commsKey() == opts.embeddedCommsKey);
        // ...which is not the same as being allowed to read the protocol. The
        // document still opens concealed, and the key is no way round that.
        CHECK(!reopened.commsRevealed());
        CHECK(reopened.isChannelConcealed(QStringLiteral("Secret RPM")));
    }
}

// Two ways the protection used to come apart in the writer rather than in the
// format. Both were real, both were found by audit rather than by use, and
// neither had anything holding it down — which is why they are here.
static void testConcealedSaveGuards()
{
    QTemporaryDir dir;
    CHECK(dir.isValid());
    QString err;

    const QString pass = QStringLiteral("first-comms-secret");

    Configuration cfg;
    cfg.bus[0].enabled = true;
    Channel c;
    c.name = QStringLiteral("Secret RPM");
    c.userDefined = true;
    cfg.catalog().addOrUpdateUserChannel(c);

    CommsSection secret;
    secret.name = QStringLiteral("Proprietary ECU Feed");
    secret.device = SectionDevice::ReceiveMessage;
    secret.baseAddress = 0x7AB;
    secret.messageLengthBytes = 8;
    secret.protection = CommsProtection::Protected;
    // The marking's own password: what actually guards it, and what makes the
    // refusal below the LAUNDERING case rather than the keyless one. A section
    // with no password in existence is concealed too, but writing it out hands
    // nobody anything they could not already read, so the writers allow it —
    // see test_protection's testSavingAfterAGet.
    secret.messageKey = deriveAccessKey(QStringLiteral("proprietary-own"));
    CommsChannelRow row;
    row.channelName = QStringLiteral("Secret RPM");
    row.startBit = 0;
    row.bitLength = 16;
    secret.rows.append(row);
    cfg.bus[0].sections.append(secret);
    CHECK(cfg.setCommsPassword(pass));
    cfg.grantSectionAccess(0, cfg.bus[0].sections[0]);

    const QString plain = dir.filePath(QStringLiteral("guard.ct3"));
    CHECK(cfg.saveToFile(plain, &err));

    // ---- a plain Save As of a concealed document, and what it does NOT leak --
    //
    // This case used to be the bypass and the test used to assert the refusal
    // that closed it: saveToFile emitted indented JSON, so File > Save As with
    // no password known wrote the protected message's CAN ID and bit layout
    // where Notepad could read them. Format 2 removed the leak rather than the
    // ability to save, so the refusal went with it — and this now checks the
    // thing that actually matters, which is that the save still gives the
    // writer nothing.
    {
        Configuration concealed;
        CHECK(concealed.loadFromFile(plain, &err));
        CHECK(!concealed.commsRevealed());
        CHECK(concealed.anyKeyedSectionConcealed());

        const QString shut = dir.filePath(QStringLiteral("still-shut.ct3"));
        err.clear();
        CHECK(concealed.saveToFile(shut, &err));
        CHECK(QFile::exists(shut));

        // Nothing legible came out of it, which is the whole basis for allowing
        // the save at all.
        QFile sf(shut);
        CHECK(sf.open(QIODevice::ReadOnly));
        const QByteArray shutRaw = sf.readAll();
        sf.close();
        CHECK(!shutRaw.contains("Secret RPM"));
        CHECK(!shutRaw.contains("\"7AB\""));

        // And the message is still shut on the far side: same tier, same key,
        // still concealed to a session that has proved nothing. Saving moved a
        // locked message; it did not open one.
        Configuration reopened;
        CHECK(reopened.loadFromFile(shut, &err));
        CHECK(reopened.anyKeyedSectionConcealed());
        CHECK(!reopened.commsRevealed());
        CHECK(reopened.bus[0].sections.size() == 1);
        CHECK(reopened.bus[0].sections.first().messageKey
              == concealed.bus[0].sections.first().messageKey);

        // The reveal path is unchanged and is still the only thing that opens
        // it: the document-wide password alone opens no message at any tier,
        // and the section grant is what does.
        CHECK(reopened.revealProtectedComms(pass));
        CHECK(reopened.anyKeyedSectionConcealed());
        reopened.grantSectionAccess(0, reopened.bus[0].sections[0]);
        CHECK(!reopened.anyKeyedSectionConcealed());
    }

    // ---- changing the password used to re-seal under the OLD one ----
    // The regression that used to be pinned here was specific to the password
    // mode: setCommsPassword rewrote the document's verifier and key but left
    // the cached secure-save options naming the OLD password, so the next Save
    // wrapped the file key under one password while the verifier expected
    // another, and the file opened with neither.
    //
    // v2 removed the wrapping, so there is no second password for the cached
    // options to disagree with. What is still worth pinning is that the EMBEDDED
    // KEY follows the password \u2014 that half was never about wrapping, and a file
    // still hands a device a key derived from whatever the document now holds.
    {
        const QString spath = dir.filePath(QStringLiteral("reseal.ct3s"));
        SecureSaveOptions opts;
        opts.embeddedCommsKey = cfg.commsKey();
        CHECK(cfg.saveSecureToFile(spath, opts, &err));

        const QString second = QStringLiteral("second-comms-secret");
        CHECK(cfg.commsRevealed());
        CHECK(cfg.setCommsPassword(second));
        CHECK(cfg.saveSecureToFile(spath, cfg.secureOptions(), &err));

        Configuration reopened;
        CHECK(reopened.loadFromFile(spath, &err));
        CHECK(reopened.isSecureFile());
        CHECK(reopened.bus[0].sections.size() == 1);
        CHECK(reopened.commsKey() == deriveAccessKey(second));
    }
}

// Protected messages: the protocol detail is withheld, the channel names are
// not. The report is the sharpest test of it — it is printable and exportable,
// so anything that leaks there leaks in the most portable possible form.
static void testProtectedMessage()
{
    const QString pass = QStringLiteral("vendor-secret");

    Configuration cfg;
    cfg.bus[0].enabled = true;
    Channel ch;
    ch.name = QStringLiteral("Engine RPM");
    ch.userDefined = true;
    cfg.catalog().addOrUpdateUserChannel(ch);

    CommsSection secret;
    secret.name = QStringLiteral("Proprietary ECU Feed"); // deliberately not the ID
    secret.device = SectionDevice::ReceiveMessage;
    secret.alignment = SectionAlignment::WordSwap;
    secret.baseAddress = 0x7AB;
    secret.messageLengthBytes = 8;
    secret.protection = CommsProtection::Protected;
    CommsChannelRow row;
    row.channelName = QStringLiteral("Engine RPM");
    row.startBit = 24;
    row.bitLength = 12;
    row.dbcFactor = 0.25;
    row.dbcOffset = -1000;
    secret.rows.append(row);
    cfg.bus[0].sections.append(secret);

    // ---- a marking with NOTHING BEHIND IT withholds from the report too ----
    // This block used to read "with no password there is nothing to withhold, so
    // the report says everything ... ticking the box on a document nobody has
    // locked is a tidiness feature". It is not a tidiness feature: a Get returns
    // every section keyless, so that rule printed the CAN ID and bit layout of
    // every message the author had marked, into the one artefact of this
    // application that is designed to be printed and emailed.
    CHECK(cfg.commsRevealed());
    CHECK(cfg.bus[0].sections[0].messageKey == kNoAccessKey);
    {
        const QString report = configSummaryText(cfg);
        CHECK(!report.contains(QStringLiteral("0x7AB")));
        // The channel NAME survives at every tier and in every state: the
        // customer has to be able to use it.
        CHECK(report.contains(QStringLiteral("Engine RPM")));
    }

    // The marking's own Message Password, and a grant for it — which is what the
    // section editor records once it has run every challenge the tier demands.
    // As of 2.3.2 that is the only thing that opens a marked section, so it has
    // to exist for the report to have anything to give back.
    const AccessKey secretKey = deriveAccessKey(QStringLiteral("proprietary-own"));
    cfg.bus[0].sections[0].messageKey = secretKey;
    cfg.grantSectionAccess(0, cfg.bus[0].sections[0]);
    {
        const QString report = configSummaryText(cfg);
        CHECK(report.contains(QStringLiteral("0x7AB")));
        CHECK(report.contains(QStringLiteral("bit: 24")));
    }

    // ---- once a password is set and the session forgets it, the detail goes --
    CHECK(cfg.setCommsPassword(pass));
    cfg.concealProtectedComms();
    CHECK(!cfg.commsRevealed());
    {
        const QString report = configSummaryText(cfg);
        // The channel name survives: the customer must still be able to use it.
        CHECK(report.contains(QStringLiteral("Engine RPM")));
        CHECK(report.contains(QStringLiteral("Proprietary ECU Feed")));
        // ...and the report says WHY the rest is missing, rather than printing
        // a blank where a CAN ID should be.
        CHECK(report.contains(QStringLiteral("protected"), Qt::CaseInsensitive));
        // Everything that describes the protocol is gone.
        CHECK(!report.contains(QStringLiteral("0x7AB")));
        CHECK(!report.contains(QStringLiteral("bit: 24")));
        CHECK(!report.contains(QStringLiteral("len: 12")));
        CHECK(!report.contains(QStringLiteral("0.25")));   // factor
        CHECK(!report.contains(QStringLiteral("-1000")));  // offset
        CHECK(!report.contains(QStringLiteral("Word Swap")));
    }

    // ---- the SECTION's password reveals it again ----
    // The document's does not, and the check is here rather than implied: one
    // verifier sitting in the same file as every Protected message in it was
    // never a proof about any of them individually.
    CHECK(cfg.revealProtectedComms(pass));
    CHECK(!configSummaryText(cfg).contains(QStringLiteral("0x7AB")));
    cfg.grantSectionAccess(0, cfg.bus[0].sections[0]);
    {
        const QString report = configSummaryText(cfg);
        CHECK(report.contains(QStringLiteral("0x7AB")));
        CHECK(report.contains(QStringLiteral("bit: 24")));
    }

    // ---- an ordinary message alongside it is unaffected ----
    cfg.concealProtectedComms();
    CommsSection open;
    open.name = QStringLiteral("Dash Out");
    open.device = SectionDevice::TransmitMessage;
    open.baseAddress = 0x123;
    open.messageLengthBytes = 8;
    open.transmitRateHz = 50;
    CommsChannelRow openRow;
    openRow.channelName = QStringLiteral("Engine RPM");
    openRow.startBit = 0;
    openRow.bitLength = 16;
    open.rows.append(openRow);
    cfg.bus[0].sections.append(open);
    {
        const QString report = configSummaryText(cfg);
        CHECK(report.contains(QStringLiteral("0x123")));   // visible message intact
        CHECK(!report.contains(QStringLiteral("0x7AB")));  // protected one still is
    }

    // ---- the tier survives a save/load round trip ----
    {
        QTemporaryDir dir;
        CHECK(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("protected.ct3"));
        QString err;
        CHECK(cfg.revealProtectedComms(pass));
        // The writer refuses while a KEYED section is concealed from this
        // session, so the section has to be open for the save to happen at all —
        // which is the guard doing its job rather than a step of the fixture.
        cfg.grantSectionAccess(0, cfg.bus[0].sections[0]);
        CHECK(cfg.saveToFile(path, &err));
        Configuration back;
        CHECK(back.loadFromFile(path, &err));
        CHECK(back.bus[0].sections.size() == 2);
        if (back.bus[0].sections.size() == 2) {
            CHECK(back.bus[0].sections[0].protection == CommsProtection::Protected);
            CHECK(back.bus[0].sections[1].protection == CommsProtection::None);
        }
        // Loaded without the password, so it opens concealed.
        CHECK(!back.commsRevealed());
        CHECK(!configSummaryText(back).contains(QStringLiteral("0x7AB")));
    }

    // ---- a BROKEN protected message must not describe its own fault ----
    // Check Channels is the sharpest leak of all: it quotes start bits, widths
    // and frame lengths verbatim in order to be useful. A protected message
    // that is misconfigured therefore has to report that it is misconfigured
    // WITHOUT saying how.
    {
        Configuration broken;
        broken.bus[0].enabled = true;
        CommsSection bad;
        bad.name = QStringLiteral("Proprietary ECU Feed");
        bad.device = SectionDevice::ReceiveMessage;
        bad.alignment = SectionAlignment::WordSwap;
        bad.baseAddress = 0x7AB;
        bad.messageLengthBytes = 8;
        bad.protection = CommsProtection::Protected;
        CommsChannelRow overflow;
        overflow.channelName = QStringLiteral("Engine RPM");
        overflow.startBit = 60; // 16 bits from bit 60 runs off an 8-byte frame
        overflow.bitLength = 16;
        bad.messageKey = deriveAccessKey(QStringLiteral("broken-own"));
        bad.rows.append(overflow);
        broken.bus[0].sections.append(bad);
        CHECK(broken.setCommsPassword(pass));

        // Unlocked with the section's own password — the only thing that opens a
        // marked section — so the vendor gets the full diagnosis.
        broken.grantSectionAccess(0, broken.bus[0].sections[0]);
        {
            bool sawDetail = false;
            for (const ValidationIssue &vi : validateConfiguration(broken))
                if (vi.message.contains(QStringLiteral("start bit 60")))
                    sawDetail = true;
            CHECK(sawDetail);
        }

        // Concealed: one entry, still an Error so Send stays blocked, and not a
        // word about the layout.
        broken.concealProtectedComms();
        int sectionIssues = 0;
        bool blocking = false;
        for (const ValidationIssue &vi : validateConfiguration(broken)) {
            const QString all = vi.location + QLatin1Char(' ') + vi.message;
            CHECK(!all.contains(QStringLiteral("start bit")));
            CHECK(!all.contains(QStringLiteral("0x7AB")));
            CHECK(!all.contains(QStringLiteral("60")));
            CHECK(!all.contains(QStringLiteral("8-byte")));
            if (vi.location.contains(QStringLiteral("Proprietary ECU Feed"))) {
                ++sectionIssues;
                if (vi.severity == ValidationIssue::Error)
                    blocking = true;
                // It has to say WHY the detail is missing rather than printing a
                // blank where a CAN ID should be. The word was "protected" until
                // 2.3.0 gave Hidden and Protected separate wording; the collapse
                // text now covers both tiers and says "withheld".
                CHECK(vi.message.contains(QStringLiteral("withheld"), Qt::CaseInsensitive));
            }
        }
        CHECK(sectionIssues == 1); // collapsed, not merely reworded
        CHECK(blocking);           // a concealed fault still refuses to be sent
    }

    // ---- displayDetail is the one place that decides what a protected section
    // may say, so check both sides of it directly ----
    CHECK(secret.isConcealed(false));
    CHECK(!secret.isConcealed(true));
    CHECK(!open.isConcealed(false)); // not protected, so never concealed
    CHECK(secret.displayDetail(true).contains(QStringLiteral("0x7AB")));
    CHECK(!secret.displayDetail(false).contains(QStringLiteral("7AB")));
    // It still says WHAT the message is: a customer needs to know one exists,
    // and which way it flows, to make sense of the channels it produces.
    CHECK(secret.displayDetail(false).contains(QStringLiteral("receive")));
    CHECK(secret.displayDetail(false).contains(QStringLiteral("protected"),
                                               Qt::CaseInsensitive));
    CHECK(!open.displayDetail(false).contains(QStringLiteral("protected"),
                                              Qt::CaseInsensitive));
    CHECK(open.displayDetail(false).contains(QStringLiteral("0x123")));
}

// The monitor stream has two valid wire shapes and the Manager must read both.
//
// Firmware now sends MONITOR_HEADER_BYTES + data_len instead of the whole
// struct: the struct reserves the CAN FD maximum, so a fixed-size frame spent 76
// bytes describing a 4-byte message, and trimming takes that frame from 85 bytes
// on the wire to 25. That is the difference between a link that can describe a
// busy bus and one that drops two thirds of it.
//
// The compatibility direction that matters is a NEW Manager against an OLD
// device: an installer ships, someone runs it before updating firmware, and if
// this only accepted the trimmed shape their CAN viewer would show nothing at
// all. The reverse pairing cannot be helped -- an old Manager checks for the
// fixed size and a trimmed frame will not match -- which is exactly why the
// trim was not done quietly.
static void testMonitorPayloadShapes()
{
    const auto build = [](int dataLen, int padTo) {
        QByteArray p(MONITOR_HEADER_BYTES + dataLen, '\0');
        quint32 ts = 0x11223344;
        std::memcpy(p.data(), &ts, 4);
        p[4] = char(2);            // bus_idx
        p[5] = char(1);            // direction: Tx
        quint32 id = 0x1AB;
        std::memcpy(p.data() + 6, &id, 4);
        p[10] = char(MONFLAG_GAP); // flags
        p[11] = char(dataLen);     // data_len
        for (int i = 0; i < dataLen; ++i)
            p[MONITOR_HEADER_BYTES + i] = char(0xA0 + i);
        if (padTo > p.size())
            p.append(QByteArray(padTo - p.size(), '\0')); // legacy fixed-size form
        return p;
    };

    MonitorStreamPayload f{};

    // Trimmed, the normal case now.
    CHECK(DeviceLink::parseMonitorPayload(build(4, 0), f));
    CHECK(f.bus_idx == 2 && f.direction == 1 && f.can_id == 0x1AB);
    CHECK(f.data_len == 4);
    CHECK((f.flags & MONFLAG_GAP) != 0);
    // quint8, not char: data[] is unsigned, and char(0xA7) is negative here,
    // so the comparison would promote the two operands to different ints.
    CHECK(f.data[0] == quint8(0xA0) && f.data[3] == quint8(0xA3));
    // Everything past data_len must read as absent rather than as whatever the
    // caller's struct held -- a trace showing invented payload bytes is worse
    // than one showing none.
    CHECK(f.data[4] == 0x00 && f.data[63] == 0x00);

    // A zero-length frame is the shortest legal payload.
    CHECK(DeviceLink::parseMonitorPayload(build(0, 0), f));
    CHECK(f.data_len == 0);

    // A full FD frame trims to exactly the legacy size, and both readings agree.
    CHECK(DeviceLink::parseMonitorPayload(build(64, 0), f));
    CHECK(f.data_len == 64 && f.data[63] == quint8(0xA0 + 63));

    // The legacy fixed-size form still parses -- this is the assertion that
    // keeps a new Manager working against a device nobody has updated.
    CHECK(DeviceLink::parseMonitorPayload(build(8, int(sizeof(MonitorStreamPayload))), f));
    CHECK(f.data_len == 8 && f.data[7] == quint8(0xA7));

    // Rejections. Short of the header, a length the struct cannot hold, and a
    // size that agrees with neither shape -- guessing at any of these would put
    // bytes the bus never carried into a trace.
    CHECK(!DeviceLink::parseMonitorPayload(build(4, 0).left(MONITOR_HEADER_BYTES - 1), f));
    QByteArray tooLong = build(4, 0);
    tooLong[11] = char(65);
    CHECK(!DeviceLink::parseMonitorPayload(tooLong, f));
    QByteArray mismatched = build(4, 0);
    mismatched[11] = char(8); // says 8 bytes, carries 4
    CHECK(!DeviceLink::parseMonitorPayload(mismatched, f));
}

// A CAN Triple 2.0 keeps the project a configuration was sent from
// (stored_project.h): the document goes into the unit with the Send, header
// last and read back, and a Get gives it back. The header carries the
// fingerprint of what the Send wrote, and the one a Get computes from what it
// reads must agree with it exactly when nothing has changed.
static void testStoredProject()
{
    std::printf("stored project: kept with its configuration, given back by a Get\n");
    DeviceCapacity cap = labelStoreTarget();
    cap.projectBytes = PROJECT_BYTES;
    RT_REQUIRE(cap.keepsProject());

    // A document with what the records leave out: comments, the script's own
    // source, and a 32-byte name.
    Configuration doc;
    doc.setCapacity(cap);
    doc.bus[0].enabled = true;
    CommsSection rx;
    rx.name = QStringLiteral("Engine Data");
    rx.device = SectionDevice::ReceiveMessage;
    rx.baseAddress = 0x120;
    rx.messageLengthBytes = 8;
    rx.alignment = SectionAlignment::WordSwap;
    CommsChannelRow rpm;
    rpm.channelName = QStringLiteral("Front Left Wheel Speed Sensor 01");
    rpm.startBit = 0;
    rpm.bitLength = 16;
    CommsChannelRow ect = rpm;
    ect.channelName = QStringLiteral("Coolant Temperature");
    ect.startBit = 16;
    rx.rows.append(rpm);
    rx.rows.append(ect);
    doc.bus[0].sections.append(rx);
    doc.comments = QString::fromUtf8("Bench rig notes: the sensor on CAN1 is a \xC3\xA9t\xC3\xA9 part.");
    doc.setScriptSource(QStringLiteral("-- the script's own source, kept only by the project\n"
                                       "local seen = 0\n"));
    doc.setConfigTitle(QStringLiteral("Bench Rig"));

    // ---- the body: the document, sealed and compressed, and back ----
    QString error;
    const QByteArray body = doc.projectBody(&error);
    RT_REQUIRE(!body.isEmpty());
    Configuration back;
    CHECK(back.loadProjectBody(body, &error));
    CHECK(back.scriptSource() == doc.scriptSource() && back.comments == doc.comments
          && back.configTitle() == doc.configTitle());
    CHECK(back.filePath().isEmpty() && back.isDirty()); // off a unit: untitled, not saved
    {
        // Byte for byte the document it was made from, as a .ct3 would hold it.
        QTemporaryDir dir;
        RT_REQUIRE(dir.isValid());
        const QString a = dir.filePath(QStringLiteral("a.ct3")), b = dir.filePath(QStringLiteral("b.ct3"));
        RT_REQUIRE(doc.saveToFile(a) && back.saveToFile(b));
        const QJsonObject ja = configBodyOf(a), jb = configBodyOf(b);
        CHECK(!ja.isEmpty() && ja == jb);
    }
    // A body cut short, or not one at all, does not load. (A byte flipped
    // inside one may not be noticed by the seal, which leaves its padding
    // unchecked; the stored project's CRC-32 over the body, below, is what
    // catches that.)
    Configuration notLoaded;
    CHECK(!notLoaded.loadProjectBody(body.left(body.size() / 2), &error)
          && error.contains(QStringLiteral("damaged")));
    CHECK(!notLoaded.loadProjectBody(QByteArray(200, 'x'), &error)
          && error.contains(QStringLiteral("damaged")));
    // Sealed, and smaller than the JSON it carries.
    CHECK(!body.contains("Bench rig notes") && !body.contains("script's own source"));

    // ---- the header ----
    StoredProjectHeader h;
    h.sentMs = 1759358520000;
    h.writer = QStringLiteral("1.2.8");
    h.fileName = QString::fromUtf8("bench rig \xE2\x80\x94 ") + QString(60, QChar(0xE9)); // past 60 bytes
    h.fingerprint = QByteArray(kStoredProjectFingerprintBytes, '\x5A');
    const QByteArray stored = buildStoredProject(body, h);
    RT_REQUIRE(stored.size() == kStoredProjectHeaderBytes + body.size());
    StoredProjectHeader g;
    QByteArray gotBody;
    CHECK(openStoredProject(stored, &g, &gotBody) == StoredProjectState::Valid && gotBody == body);
    CHECK(g.sentMs == h.sentMs && g.writer == h.writer && g.fingerprint == h.fingerprint
          && g.bodyBytes == quint32(body.size()));
    // The name cut on a character inside its 60 bytes: whole characters only.
    CHECK(h.fileName.startsWith(g.fileName) && g.fileName.toUtf8().size() <= 60
          && g.fileName.toUtf8().size() >= 58);
    CHECK(openStoredProject(QByteArray(kStoredProjectHeaderBytes, '\xFF'), nullptr, nullptr)
          == StoredProjectState::None);
    for (const int at : {0, 4, 8, 20, 70, 124}) {
        QByteArray bad = stored;
        bad[at] = char(bad[at] ^ 0x01);
        CHECK(openStoredProject(bad, nullptr, nullptr) == StoredProjectState::Damaged);
    }
    // Every byte of the body, one at a time: the CRC-32 catches each.
    bool everyFlipCaught = true;
    for (int at = kStoredProjectHeaderBytes; at < stored.size(); ++at) {
        QByteArray badBody = stored;
        badBody[at] = char(badBody[at] ^ 0x40);
        everyFlipCaught = everyFlipCaught
                          && openStoredProject(badBody, nullptr, nullptr) == StoredProjectState::Damaged;
    }
    CHECK(everyFlipCaught);
    CHECK(openStoredProject(stored.left(stored.size() - 1), nullptr, nullptr)
          == StoredProjectState::Damaged);
    CHECK(buildStoredProject(QByteArray(kStoredProjectMaxBody + 1, 'x'), h).isEmpty());
    CHECK(!buildStoredProject(QByteArray(kStoredProjectMaxBody, 'x'), h).isEmpty());
    CHECK(storedProjectCrc32(QByteArray("123456789")) == 0xCBF43926u); // IEEE, as zlib

    // ---- a Send that stores it, and a Get that gives it back ----
    const MappingResult mr = mapToDevice(doc);
    if (!mr.ok())
        std::printf("      mapping: %s\n", qPrintable(mr.errors.join(QStringLiteral("; "))));
    RT_REQUIRE(mr.ok());
    DeviceTables tables = tablesForUnit(mr.tables, cap);
    CHECK(tables.capacity.keepsProject()); // the unit's fact travels with its form
    StoredProjectHeader meta;
    meta.sentMs = 1759358520000;
    meta.writer = QStringLiteral("1.2.8");
    meta.fileName = QStringLiteral("bench.ct3");
    tables.storedProject = buildStoredProject(body, meta);

    ProjectUnit unit;
    FakeDeviceLink link([&unit](quint8 cmd, const QByteArray &p) { return unit.answer(cmd, p); });
    CHECK(runLabelTransfer(ConfigTransfer::send(&link, tables, /*verify=*/true, {},
                                                /*saveToFlash=*/true),
                           &error));
    if (!error.isEmpty())
        std::printf("      send: %s\n", qPrintable(error));
    CHECK(link.timeoutOf.value(CMD_CLEAR_CONFIG) > DeviceLink::kFlashTimeoutMs);
    // Header last of the project's writes, every write inside a request, and
    // the whole of it read back before the SAVE.
    int lastWrite = -1, firstVerify = -1, save = -1, writes = 0;
    bool fits = true;
    for (int i = 0; i < link.sent.size(); ++i) {
        const auto &s = link.sent[i];
        if (s.first == CMD_WRITE_PROJECT) {
            lastWrite = i;
            ++writes;
            fits = fits && s.second.size() <= int(MAX_TX_PAYLOAD);
        } else if (s.first == CMD_READ_PROJECT && firstVerify < 0) {
            firstVerify = i;
        } else if (s.first == CMD_SAVE_TO_FLASH) {
            save = i;
        }
    }
    RT_REQUIRE(lastWrite >= 0);
    CHECK(fits && writes == (body.size() + int(MAX_TX_PAYLOAD) - 4 - 1) / (int(MAX_TX_PAYLOAD) - 4) + 1);
    CHECK(qFromLittleEndian<quint32>(link.sent[lastWrite].second.constData()) == 0);
    CHECK(lastWrite < firstVerify && firstVerify < save);
    RT_REQUIRE(unit.live.size() == kStoredProjectHeaderBytes + body.size());
    StoredProjectHeader onUnit;
    QByteArray onUnitBody;
    CHECK(openStoredProject(unit.live, &onUnit, &onUnitBody) == StoredProjectState::Valid
          && onUnitBody == body && onUnit.fileName == meta.fileName);
    // Stamped with what the Send wrote, whatever the caller put there.
    CHECK(onUnit.fingerprint == ConfigTransfer::configurationFingerprint(tables)
          && onUnit.fingerprint.size() == kStoredProjectFingerprintBytes);

    DeviceTables got;
    CHECK(runLabelTransfer(ConfigTransfer::get(&link, nullptr, cap), &error, &got));
    if (!error.isEmpty())
        std::printf("      get: %s\n", qPrintable(error));
    CHECK(got.storedProject == unit.live);
    StoredProjectHeader readBack;
    QByteArray readBody;
    RT_REQUIRE(openStoredProject(got.storedProject, &readBack, &readBody) == StoredProjectState::Valid);
    // THE ONE THAT MATTERS: what a Get reads gives the fingerprint the Send
    // stamped, though a Get reads every slot of every table and a Send writes
    // only the ones it fills.
    CHECK(readBack.fingerprint == ConfigTransfer::configurationFingerprint(got));
    Configuration reopened;
    CHECK(reopened.loadProjectBody(readBody, &error) && reopened.scriptSource() == doc.scriptSource());

    // ---- what changes the fingerprint, and what does not ----
    {
        DeviceTables changed = got;
        changed.signalConfigs[0].factor += 1.0f;
        CHECK(ConfigTransfer::configurationFingerprint(changed) != readBack.fingerprint);
        changed = got;
        changed.signalLabels[1] = QByteArrayLiteral("Coolant Temp");
        CHECK(ConfigTransfer::configurationFingerprint(changed) != readBack.fingerprint);
        changed = got;
        changed.messages.append(CanMessageConfig{}); // one more all-zero slot: nothing
        changed.signalLabels.append(QByteArray());
        CHECK(ConfigTransfer::configurationFingerprint(changed) == readBack.fingerprint);
        changed = got;
        changed.messagePasswords.key[0] ^= 1u; // not read back by a Send's verify
        changed.deviceChannels.signal_idx[0] ^= 1u;
        CHECK(ConfigTransfer::configurationFingerprint(changed) == readBack.fingerprint);
    }
    // A record changed on the unit after the Send: the Get's fingerprint differs.
    {
        QByteArray &signalsOnUnit = unit.tables[CMD_WRITE_SIG_CFG];
        RT_REQUIRE(!signalsOnUnit.isEmpty());
        signalsOnUnit[0] = char(signalsOnUnit[0] ^ 0x10);
        DeviceTables after;
        CHECK(runLabelTransfer(ConfigTransfer::get(&link, nullptr, cap), &error, &after));
        StoredProjectHeader still;
        CHECK(openStoredProject(after.storedProject, &still, nullptr) == StoredProjectState::Valid
              && still.fingerprint != ConfigTransfer::configurationFingerprint(after));
        signalsOnUnit[0] = char(signalsOnUnit[0] ^ 0x10);
    }

    // ---- refusals ----
    // A project byte read back wrong: the verify fails and nothing is saved.
    {
        ProjectUnit liar;
        liar.lieAt = kStoredProjectHeaderBytes + 700;
        FakeDeviceLink l([&liar](quint8 cmd, const QByteArray &p) { return liar.answer(cmd, p); });
        CHECK(!runLabelTransfer(ConfigTransfer::send(&l, tables, true, {}, true), &error)
              && error.contains(QStringLiteral("Verifying the project")) && !l.sentAny(CMD_SAVE_TO_FLASH));
    }
    // A write the unit refuses fails the Send before its SAVE, and the unit
    // keeps the project it had.
    {
        ProjectUnit busy;
        busy.live = unit.live;
        busy.refuseProjectWriteAt = kStoredProjectHeaderBytes + int(MAX_TX_PAYLOAD - 4);
        FakeDeviceLink l([&busy](quint8 cmd, const QByteArray &p) { return busy.answer(cmd, p); });
        CHECK(!runLabelTransfer(ConfigTransfer::send(&l, tables, true, {}, true), &error)
              && error.contains(QStringLiteral("Storing the project"))
              && !l.sentAny(CMD_SAVE_TO_FLASH) && busy.live == unit.live);
    }
    // A project this Manager did not make is refused before anything is sent.
    {
        DeviceTables odd = tables;
        odd.storedProject = QByteArray(300, 'x');
        ProjectUnit u;
        FakeDeviceLink l([&u](quint8 cmd, const QByteArray &p) { return u.answer(cmd, p); });
        CHECK(!runLabelTransfer(ConfigTransfer::send(&l, odd, true, {}, true), &error)
              && l.sent.isEmpty());
    }

    // ---- a Send without one leaves the unit with none ----
    DeviceTables bare = tables;
    bare.storedProject.clear();
    CHECK(runLabelTransfer(ConfigTransfer::send(&link, bare, true, {}, true), &error));
    CHECK(unit.live.isEmpty());
    DeviceTables none;
    CHECK(runLabelTransfer(ConfigTransfer::get(&link, nullptr, cap), &error, &none));
    CHECK(none.storedProject == QByteArray(kStoredProjectHeaderBytes, '\xFF')
          && openStoredProject(none.storedProject, nullptr, nullptr) == StoredProjectState::None);
    // One read of the project per 128 bytes of header: nothing more asked.
    CHECK(link.countOf(CMD_READ_PROJECT) > 0);

    // ---- a Get whose project read is refused part way: the configuration
    //      stands, the project is not read, and the stage is named ----
    CHECK(runLabelTransfer(ConfigTransfer::send(&link, tables, true, {}, true), &error));
    unit.refuseProjectReadAt = kStoredProjectHeaderBytes;
    {
        auto *t = ConfigTransfer::get(&link, nullptr, cap);
        QStringList skipped;
        QObject::connect(t, &ConfigTransfer::finished, [t, &skipped](bool, const QString &) {
            skipped = t->skippedStages();
        });
        DeviceTables part;
        CHECK(runLabelTransfer(t, &error, &part));
        CHECK(part.storedProject.isEmpty() && !part.messages.isEmpty());
        CHECK(skipped.size() == 1 && skipped.value(0).contains(QStringLiteral("stored project")));
    }
    unit.refuseProjectReadAt = -1;

    // ---- a unit that keeps none is not asked, and a package never stores one ----
    bool askedForProject = false;
    for (const auto &r : ConfigTransfer::planGetRequestsForTest(labelStoreTarget()))
        askedForProject = askedForProject || r.first == CMD_READ_PROJECT;
    CHECK(!askedForProject);
    bool packageStores = false;
    const QList<PlannedFrame> frames =
        ConfigTransfer::planInstallFrames(tables, {}, 1, QStringLiteral("x"), int(MAX_TX_PAYLOAD));
    for (const PlannedFrame &f : frames)
        packageStores = packageStores || f.cmd == CMD_WRITE_PROJECT;
    CHECK(!packageStores && !frames.isEmpty() && frames[0].cmd == CMD_CLEAR_CONFIG
          && frames[0].flashTimeout);
    CHECK(ConfigTransfer::planClassificationFaultForTest(false, cap).isEmpty());
    CHECK(ConfigTransfer::planClassificationFaultForTest(true, cap).isEmpty());
}

static void testDeviceLinkReadCommands()
{
    // Every table's READ command must be classified as a data-bearing read by
    // DeviceLink, or its reply is dropped and every verify/Get of that table
    // fails with "device data does not match what was sent". This is the exact
    // class of bug that made relay (and constant) verification fail on-device;
    // the host firmware-link test can't catch it because it bypasses DeviceLink.
    const quint8 reads[] = {
        CMD_GET_STATUS,      CMD_READ_MSG_CFG,   CMD_READ_SIG_CFG,   CMD_READ_MATH_CFG,
        CMD_READ_COND_CFG,   CMD_READ_COUNTER_CFG, CMD_READ_TIMER_CFG, CMD_READ_CONST_CFG,
        CMD_READ_RELAY_CFG,
        CMD_READ_TABLE2X16_DEF, CMD_READ_TABLE2X16_OUT,
        // The 8x8 pair that replaced the 4x4. TWO new read commands, and both
        // have to be here: a Get that classified the Def but not the Row would
        // recover a table's axes and then hang waiting for a grid reply it had
        // already thrown away.
        CMD_READ_TABLE8X8_DEF, CMD_READ_TABLE8X8_ROW,
        CMD_READ_CONFIG_NAME,
        // v16 — integrators were added to the protocol without being classified
        // here, so every Get/Verify of that table waited for an ACK the device
        // never sends and failed after retries. Exactly the bug this list is
        // for; it was not in it.
        CMD_READ_INTEG_CFG,
        CMD_GET_DEVICE_ID, // v18 device binding
        // Access passwords: which keys are set, and the device's nonce.
        CMD_READ_ACCESS_KEYS, CMD_ACCESS_CHALLENGE,
        // The configuration version, which took over from the fleet identity
        // reply (0x2F/0x31, retired) as the one thing anybody still read.
        CMD_READ_CONFIG_VERSION,
        // v9's CRC8 table — added AFTER it repeated the family failure in the
        // field ("Reading CRC8 rules (no response)"), because this list is as
        // hand-maintained as the one it guards. Sixth occurrence.
        CMD_READ_CRC8_CFG,
        // The 2.0's UDS requests (store v23), listed in the edit that added the
        // command. The first test run still caught it absent from device_link.cpp.
        CMD_READ_UDS_CFG,
        // The 2.0's lookup tables of any shape (store v25), in the edit that
        // added them.
        CMD_READ_TABLE_DEF, CMD_READ_TABLE_DATA,
        // The OTP manufacturing record. Listed here in the same edit that added
        // the command — the entries above it were each added after a bench
        // session that started with "the device answers instantly and the GUI
        // sees nothing".
        CMD_GET_DEVICE_INFO,
        // The capacity report, listed in the edit that added it.
        CMD_GET_CAPACITY,
        // The hardware report — which board this is — likewise.
        CMD_GET_HARDWARE,
        // The extended device channels (firmware 1.0.15), in the edit that
        // added them.
        CMD_READ_DEVICE_CHANNELS_EXT,
        // The CAN Triple 2.0's names and its own settings.
        CMD_READ_LABELS,
        CMD_READ_DEVICE_SETTINGS,
        // The CAN Triple 2.0's stored project, in the edit that added it.
        CMD_READ_PROJECT,
        // The CAN Triple 2.0's usage report (phase 4), in the edit that added it.
        CMD_GET_USAGE,
        // The CAN Triple 2.0's USB mode (firmware 2.0.10), in the edit that added
        // the Manager's side of it.
        CMD_GET_USB_MODE,
        // Firmware 2.1.0: the message options — the EIGHTH, absent from
        // device_link.cpp until the event log's edit found it, because the
        // structural check below asked a CAN Triple's plan alone — and the
        // event log, listed with its command.
        CMD_READ_MSG_OPTIONS,
        CMD_READ_EVENT_LOG,
        // And the PID controllers (2.1.0), in the edit that added the command.
        CMD_READ_PID_CFG,
    };
    for (quint8 cmd : reads)
        CHECK(DeviceLink::isReadResponse(cmd));

    // Writes and control commands complete on an ACK, not a data echo.
    const quint8 nonReads[] = {
        CMD_WRITE_MSG_CFG,   CMD_WRITE_SIG_CFG,  CMD_WRITE_CONST_CFG, CMD_WRITE_RELAY_CFG,
        CMD_CLEAR_CONFIG,    CMD_SAVE_TO_FLASH,  CMD_CONTROL_CAN,     CMD_RESET_DEVICE,
        CMD_WRITE_INTEG_CFG, CMD_WRITE_CONFIG_BINDING,
        // ACCESS_RESPONSE is answered ACK/NACK — listing it as a read would
        // leave requestSync waiting for a payload that never comes.
        CMD_WRITE_ACCESS_KEYS, CMD_ACCESS_RESPONSE,
        CMD_WRITE_DEVICE_CHANNELS, CMD_WRITE_DEVICE_CHANNELS_EXT,
        CMD_WRITE_LABELS, CMD_WRITE_DEVICE_SETTINGS, CMD_WRITE_PROJECT,
        // A Send's plan is answered with an ACK (the ask, whose reply is data,
        // is never sent by the Manager).
        CMD_STAGE_PLAN,
        // A change of USB device is answered with an ACK, and then the port goes.
        CMD_SET_USB_MODE,
        // The 2.1.0 tables' and log's writes and clear: ACKs.
        CMD_WRITE_MSG_OPTIONS, CMD_CLEAR_EVENT_LOG, CMD_WRITE_PID_CFG,
    };
    for (quint8 cmd : nonReads)
        CHECK(!DeviceLink::isReadResponse(cmd));

    // 0x25-0x28 were the v18 single configuration password and are retired
    // rather than reused. Nothing may still classify them: a device that
    // answered one would be speaking a protocol this build no longer knows, and
    // routing its reply as data would make that look like success.
    //
    // 0x30 was retired alongside them for a while — it was the write half of the
    // update identity, before the identity moved into the firmware build. It has
    // since been REUSED for CMD_READ_CAN_SETUP, which is safe here in a way it
    // would not be in a shipped protocol: this is v1, nothing is deployed, and
    // no host in the world holds the older meaning.
    //
    // 0x1D/0x1E join them: they were the 4x4 lookup table, replaced by the 8x8
    // at fresh ids (0x34-0x37) rather than in place. The 4x4's record was 105
    // bytes and the 8x8's Def is 73, so a stale host and a new device would not
    // even fail on length reliably — retiring the ids is what makes the
    // mismatch impossible instead of unlikely.
    for (quint8 cmd : {quint8(0x25), quint8(0x26), quint8(0x27), quint8(0x28),
                       quint8(0x1D), quint8(0x1E)})
        CHECK(!DeviceLink::isReadResponse(cmd));

    // Reads whose reply carries no echo of the request. Getting this wrong is
    // not a compile error and not a wrong answer — the reply is silently
    // discarded and the command times out, which is how the whole family was
    // found broken after Send started using it. Each of these has an empty or
    // non-echoing request, so none may be classified as a range read.
    // CMD_READ_DEVICE_CHANNELS earned its place here the standard way: it
    // shipped absent from isReadResponse(), the device answered in under a
    // millisecond, the GUI dropped the reply, and every Get timed out on its
    // last step — found on hardware the next day. This list exists so that the
    // NEXT read command fails HERE instead of in the field.
    for (quint8 cmd : {CMD_GET_STATUS, CMD_READ_CONFIG_NAME, CMD_GET_DEVICE_ID,
                       CMD_READ_ACCESS_KEYS, CMD_ACCESS_CHALLENGE,
                       CMD_READ_CONFIG_VERSION, CMD_READ_CAN_SETUP, CMD_READ_DEVICE_CHANNELS,
                       CMD_GET_DEVICE_INFO, CMD_GET_CAPACITY, CMD_GET_HARDWARE,
                       CMD_READ_DEVICE_CHANNELS_EXT, CMD_READ_DEVICE_SETTINGS, CMD_GET_USAGE,
                       CMD_GET_USB_MODE, CMD_READ_EVENT_LOG}) {
        CHECK(DeviceLink::isReadResponse(cmd));
        CHECK(!DeviceLink::echoesRequestRange(cmd));
    }
    // ...and the range reads, which do echo and must keep the guard.
    for (quint8 cmd : {CMD_READ_MSG_CFG, CMD_READ_SIG_CFG, CMD_READ_MATH_CFG,
                       CMD_READ_COND_CFG, CMD_READ_COUNTER_CFG, CMD_READ_TIMER_CFG,
                       CMD_READ_CONST_CFG, CMD_READ_RELAY_CFG, CMD_READ_TABLE2X16_DEF,
                       CMD_READ_TABLE2X16_OUT, CMD_READ_TABLE8X8_DEF, CMD_READ_TABLE8X8_ROW,
                       CMD_READ_INTEG_CFG, CMD_READ_CRC8_CFG, CMD_READ_UDS_CFG, CMD_READ_LABELS,
                       CMD_READ_PROJECT, CMD_READ_TABLE_DEF, CMD_READ_TABLE_DATA,
                       CMD_READ_MSG_OPTIONS, CMD_READ_PID_CFG}) {
        CHECK(DeviceLink::isReadResponse(cmd));
        CHECK(DeviceLink::echoesRequestRange(cmd));
    }

    // THE STRUCTURAL HALF. Every list above is hand-maintained — including the
    // ones in this very test — and six read commands have now shipped
    // unclassified because the human adding a command to config_transfer.cpp
    // did not also visit device_link.cpp and this file. So ask the transfer
    // machinery itself: these build the REAL Send-with-verify and Get plans
    // (every table populated, so every read step materialises) and run each
    // step's declared intent against the classification lists. A new table
    // read added to either plan is checked HERE from the day it exists,
    // whether or not anyone remembered the lists — which is precisely what
    // "the seventh time" must mean: a red test, not a bench session.
    CHECK(ConfigTransfer::planClassificationFaultForTest(false).isEmpty());
    CHECK(ConfigTransfer::planClassificationFaultForTest(true).isEmpty());
    // And a CAN Triple 2.0's plans with every table it has, to the message
    // options (store v26): a check run for a CAN Triple alone never asked for
    // the 2.0's own tables, which is how their reads could ship unclassified.
    {
        DeviceCapacity v2 = planTarget();
        v2.canFeatures |= CAPACITY_CAN_TX_MODES | CAPACITY_CAN_RX_ID_MASK;
        v2.tables.resize(DEVICE_TABLE_COUNT);
        v2.tables[int(DeviceTable::TableDefs)] = TableCapacity{16, int(sizeof(TableDef))};
        v2.tables[int(DeviceTable::TableData)] = TableCapacity{64, int(sizeof(TableChunk))};
        v2.tables[int(DeviceTable::MsgOptions)] = TableCapacity{64, int(sizeof(MessageOptionConfig))};
        v2.tables[int(DeviceTable::Pid)] = TableCapacity{16, int(sizeof(PidConfig))};
        // The plan's ceilings past the sixteen, as a 2.1.0 report has them.
        v2.plan.ceiling.resize(DEVICE_TABLE_COUNT);
        v2.plan.ceiling[int(DeviceTable::TableDefs)] = 4095;
        v2.plan.ceiling[int(DeviceTable::TableData)] = 65535;
        v2.plan.ceiling[int(DeviceTable::MsgOptions)] = 4095;
        v2.plan.ceiling[int(DeviceTable::Pid)] = 4095;
        const QString send = ConfigTransfer::planClassificationFaultForTest(false, v2);
        const QString get = ConfigTransfer::planClassificationFaultForTest(true, v2);
        if (!send.isEmpty() || !get.isEmpty())
            std::printf("  2.0 plan: %s | %s\n", qPrintable(send), qPrintable(get));
        CHECK(send.isEmpty() && get.isEmpty());
        // A unit that takes a plan has its tables' reads planned from its usage
        // reply at run time (and checked again then); one that does not reads
        // every table by its capacity, so its Get plan shows them here.
        DeviceCapacity unplanned = v2;
        unplanned.plan.flags = 0;
        CHECK(!unplanned.plansTables()
              && ConfigTransfer::planClassificationFaultForTest(true, unplanned).isEmpty());
        bool readsOptions = false, readsPid = false;
        for (const auto &step : ConfigTransfer::planGetRequestsForTest(unplanned)) {
            readsOptions = readsOptions || step.first == CMD_READ_MSG_OPTIONS;
            readsPid = readsPid || step.first == CMD_READ_PID_CFG;
        }
        CHECK(readsOptions && readsPid);
    }
}

// Configuration::buildLiveView — what the channel pickers judge "is this
// channel generated, and by what?" against. Every grid dialog edits a working
// copy and writes back on OK, so the document alone is stale in BOTH
// directions mid-session; the patch has to fix both, or the input filter hides
// channels that exist and the duplicate-source warning fires on channels that
// no longer do.
// Device channels ride EVERY Send, referenced or not.
//
// This is the property that makes them usable. Monitor Channels lists what the
// mapping publishes, so a device channel that is only mapped when something
// reads it is a channel you cannot look at until you have already gone back,
// referenced it, and re-sent — at the exact moment a bus is misbehaving and you
// want an error counter in front of you. The old on-demand behaviour was right
// for a user channel and wrong for a diagnostic.
static void testDeviceChannelsAlwaysMapped()
{
    // A document that mentions no device channel anywhere.
    Configuration doc;
    CommsSection rx;
    rx.name = QStringLiteral("Receive 0x200");
    rx.device = SectionDevice::ReceiveMessage;
    rx.baseAddress = 0x200;
    rx.messageLengthBytes = 8;
    rx.alignment = SectionAlignment::WordSwap;
    CommsChannelRow row;
    row.channelName = QStringLiteral("Coolant Temp");
    row.startBit = 0;
    row.bitLength = 16;
    row.dbcType = int(DbcType::Unsigned);
    row.dbcFactor = 1.0;
    rx.rows.append(row);
    doc.bus[0].sections.append(rx);

    const MappingResult mapped = mapToDevice(doc);
    CHECK(mapped.ok());

    // Every catalogue entry has a destination, and they are all distinct — a
    // duplicate would mean two channels fighting over one slot, with the device
    // overwriting it twice per tick.
    // Not named `slots`: Qt #defines that as a keyword, and the variable would
    // vanish into a declaration that declares nothing.
    QSet<int> seenSlots;
    for (const Channel &dev : ChannelCatalog::deviceChannels()) {
        // Two lists, one id space: the header's, then the extended one.
        const int id = dev.deviceChannelId;
        CHECK(id >= 0 && id < DEVCH_TOTAL);
        if (id < 0 || id >= DEVCH_TOTAL)
            continue;
        const quint16 slot = id < DEVCH_COUNT
                                 ? mapped.tables.deviceChannels.signal_idx[id]
                                 : mapped.tables.deviceChannelsExt.signal_idx[id - DEVCH_EXT_BASE];
        // This is a CAN Triple configuration: the CAN Triple 2.0's own ones,
        // which nothing here reads, are not sent (test_x1_device_channels).
        if (dev.canTriple2Only) {
            CHECK(slot == SIG_MSG_NONE);
            continue;
        }
        CHECK(slot < MAX_SIGNALS);
        CHECK(!seenSlots.contains(int(slot)));
        seenSlots.insert(int(slot));
        // And the slot is named, so Monitor Channels has a row to label. This
        // is the half that actually reaches the window: the dialog builds its
        // rows from signalToChannel, not from the device-channels record.
        CHECK(mapped.signalToChannel.value(int(slot)).compare(
                  dev.name, Qt::CaseInsensitive) == 0);
    }
    CHECK(seenSlots.size() == DEVCH_SUPPLY);
    // Mapped is not READ: the document names none of them, and that is the
    // fact a sealed package goes by (package_builder.cpp).
    CHECK(!mapped.readsExtendedDeviceChannels);

    // The document's own channel is still there and still first — device
    // channels are appended, so nothing the document owns shifts.
    CHECK(mapped.tables.signalConfigs.size() == 1 + DEVCH_SUPPLY);
    CHECK(mapped.channelToSignal.value(QStringLiteral("coolant temp"), -1) == 0);

    // Referencing one must not allocate a SECOND slot for it: signalFor()
    // returns the existing index, and the count is what proves it.
    // Rebuilt rather than copied — Configuration is a QObject and non-copyable.
    Configuration doc2;
    doc2.bus[0].sections.append(rx);
    MathRow readsDevice;
    readsDevice.op = MATH_OP_ADD;
    readsDevice.aIsChannel = true;
    readsDevice.aChannel = ChannelCatalog::deviceOnTimeName();
    readsDevice.bIsChannel = false;
    readsDevice.bConst = 0.0;
    readsDevice.destChannel = QStringLiteral("Uptime Copy");
    doc2.mathRows.append(readsDevice);

    const MappingResult m2 = mapToDevice(doc2);
    CHECK(m2.ok());
    // Exactly ONE more slot, for the math destination. Device OnTime is now
    // read by the document AND mapped as a device channel, and it must still
    // occupy a single slot: the comms pass allocates it first and the device
    // block then finds it rather than making another. Double-allocation would
    // show up here as +2, and on the device as two labels for one reading.
    CHECK(m2.tables.signalConfigs.size() == mapped.tables.signalConfigs.size() + 1);
    CHECK(m2.tables.deviceChannels.signal_idx[DEVCH_ONTIME]
          == quint16(m2.channelToSignal.value(
                 ChannelCatalog::deviceOnTimeName().toLower(), -1)));
    // Device OnTime is in the header's list, not the extended one.
    CHECK(!m2.readsExtendedDeviceChannels);
}

// The Tx Dropped channels (firmware 1.0.15): the first EXTENDED device
// channels, published through a list of their own (DEVCH_EXT_BASE onward)
// because the header's DeviceChannelsConfig is full and Manager 1.2.6 discards
// a device-channels reply longer than the 82 bytes it knows.
//
// Pinned: the catalogue rows and their ids; that reading one lands its slot in
// the EXTENDED list and nowhere in the header's; that the mapper says it was
// read (the sealed-package rule hangs on that); and that a transmit row
// carrying one survives a Get, which is the device-channel regression
// testDeviceChannelTransmitRowSurvivesGet guards, repeated for the new list.
static void testTxDroppedChannels()
{
    CHECK(DEVCH_EXT_BASE == DEVCH_COUNT);
    CHECK(DEVCH_TX_DROPPED_BASE == DEVCH_EXT_BASE);
    // The Tx Dropped block, then the supply block (CAN Triple 2.0), then the
    // vehicle sleep block and Device Script Running (2.1.0).
    CHECK(DEVCH_SUPPLY == DEVCH_TX_DROPPED_BASE + DEVCH_BUS_COUNT);
    CHECK(DEVCH_ASLEEP == DEVCH_SUPPLY + 4);
    CHECK(DEVCH_BUS_IDLE_BASE == DEVCH_ASLEEP + 1);
    CHECK(DEVCH_SCRIPT_RUNNING == DEVCH_BUS_IDLE_BASE + DEVCH_BUS_COUNT);
    CHECK(DEVCH_EXT_COUNT == DEVCH_BUS_COUNT + 4 + 1 + DEVCH_BUS_COUNT + 1);
    CHECK(DEVCH_TOTAL == DEVCH_COUNT + DEVCH_EXT_COUNT);
    {
        const Channel asleep = ChannelCatalog::deviceChannelById(DEVCH_ASLEEP);
        CHECK(asleep.isValid() && asleep.name == QStringLiteral("Device Asleep"));
        CHECK(asleep.dataType == QStringLiteral("boolean"));
        const Channel running = ChannelCatalog::deviceChannelById(DEVCH_SCRIPT_RUNNING);
        CHECK(running.isValid() && running.name == QStringLiteral("Device Script Running"));
        CHECK(running.dataType == QStringLiteral("boolean"));
        for (int bus0 = 0; bus0 < DEVCH_BUS_COUNT; ++bus0) {
            const Channel idle = ChannelCatalog::deviceChannelById(DEVCH_BUS_IDLE_BASE + bus0);
            CHECK(idle.isValid()
                  && idle.name == QStringLiteral("Device CAN%1 Idle Time").arg(bus0 + 1));
            CHECK(idle.dataType == QStringLiteral("u32") && idle.decimalPlaces == 2);
        }
    }
    {
        const struct {
            int id;
            const char *name;
        } supply[] = {
            {DEVCH_SUPPLY, "Device Supply Voltage"},
            {DEVCH_SUPPLY_MIN, "Device Supply Voltage Minimum"},
            {DEVCH_SUPPLY_MAX, "Device Supply Voltage Maximum"},
            {DEVCH_USB_SUPPLY, "Device USB Supply Voltage"},
        };
        for (const auto &s : supply) {
            const Channel c = ChannelCatalog::deviceChannelById(s.id);
            CHECK(c.isValid() && c.name == QLatin1String(s.name));
            CHECK(c.dataType == QStringLiteral("u16") && c.decimalPlaces == 2);
        }
    }
    CHECK(int(sizeof(DeviceChannelsExtConfig)) == DEVCH_EXT_COUNT * 2);
    for (int bus0 = 0; bus0 < DEVCH_BUS_COUNT; ++bus0) {
        const QString name = QStringLiteral("Device CAN%1 Tx Dropped").arg(bus0 + 1);
        CHECK(ChannelCatalog::isDeviceChannel(name));
        const Channel c = ChannelCatalog::deviceChannelById(DEVCH_TX_DROPPED_BASE + bus0);
        CHECK(c.isValid() && c.name == name);
        CHECK(c.dataType == QStringLiteral("u32"));
    }
    // Read by nothing, the list of extended channels read is empty.
    {
        Configuration bare;
        const MappingResult none = mapToDevice(bare);
        CHECK(!none.readsExtendedDeviceChannels && none.extendedDeviceChannelsRead.isEmpty());
    }
    // Every id in the extended range has a catalogue row, and nothing past it.
    for (int id = DEVCH_EXT_BASE; id < DEVCH_EXT_END; ++id)
        CHECK(ChannelCatalog::deviceChannelById(id).isValid());
    CHECK(!ChannelCatalog::deviceChannelById(DEVCH_TOTAL).isValid());
    {
        const DeviceChannelsExtConfig unused = unusedDeviceChannelsExt();
        for (int i = 0; i < DEVCH_EXT_COUNT; ++i)
            CHECK(unused.signal_idx[i] == SIG_MSG_NONE);
    }

    // Read by a calculation.
    Configuration doc;
    MathRow copy;
    copy.op = MATH_OP_ADD;
    copy.aIsChannel = true;
    copy.aChannel = QStringLiteral("Device CAN2 Tx Dropped");
    copy.bIsChannel = false;
    copy.bConst = 0.0;
    copy.destChannel = QStringLiteral("Tx Drop Copy");
    doc.mathRows.append(copy);
    const MappingResult mapped = mapToDevice(doc);
    CHECK(mapped.ok());
    CHECK(mapped.readsExtendedDeviceChannels);
    // By id, the one it reads and nothing else: the Send summary's notes hang on it.
    CHECK(mapped.extendedDeviceChannelsRead == QList<int>{DEVCH_TX_DROPPED_BASE + 1});
    const int slot = mapped.channelToSignal.value(QStringLiteral("device can2 tx dropped"), -1);
    CHECK(slot >= 0);
    CHECK(mapped.tables.deviceChannelsExt.signal_idx[DEVCH_TX_DROPPED_BASE + 1 - DEVCH_EXT_BASE]
          == quint16(slot));
    // Its neighbours are mapped too (every device channel of the CAN Triple
    // is), to their own slots, and none of the three appears in the header's
    // list. The CAN Triple 2.0's own ones after them are not sent in a CAN
    // Triple configuration that does not read them.
    for (int i = 0; i < DEVCH_EXT_COUNT; ++i) {
        const quint16 s = mapped.tables.deviceChannelsExt.signal_idx[i];
        if (DEVCH_EXT_BASE + i >= DEVCH_SUPPLY) {
            CHECK(s == SIG_MSG_NONE);
            continue;
        }
        CHECK(s < MAX_SIGNALS);
        for (int h = 0; h < DEVCH_COUNT; ++h)
            CHECK(mapped.tables.deviceChannels.signal_idx[h] != s);
    }
    CHECK(mapped.signalToChannel.value(slot).compare(QStringLiteral("Device CAN2 Tx Dropped"),
                                                     Qt::CaseInsensitive)
          == 0);

    // Carried in a transmitted message: read too, and back from a Get.
    Configuration cfg;
    cfg.bus[0].enabled = true;
    CommsSection tx;
    tx.name = QStringLiteral("Drop Report");
    tx.device = SectionDevice::TransmitMessage;
    tx.alignment = SectionAlignment::WordSwap;
    tx.baseAddress = 0x7E1;
    tx.messageLengthBytes = 8;
    tx.transmitRateHz = 10;
    CommsChannelRow row;
    row.channelName = QStringLiteral("Device CAN3 Tx Dropped");
    row.startBit = 0;
    row.bitLength = 16;
    row.dbcType = int(DbcType::Unsigned);
    row.dbcFactor = 1.0;
    tx.rows.append(row);
    cfg.bus[0].sections.append(tx);
    const MappingResult mr = mapToDevice(cfg);
    CHECK(mr.ok());
    CHECK(mr.readsExtendedDeviceChannels);

    Configuration back;
    mapFromDevice(mr.tables, back);
    CHECK(back.bus[0].sections.size() == 1);
    if (back.bus[0].sections.size() == 1) {
        const CommsSection &s = back.bus[0].sections[0];
        CHECK(s.rows.size() == 1);
        if (s.rows.size() == 1)
            CHECK(s.rows[0].channelName == QStringLiteral("Device CAN3 Tx Dropped"));
    }
    CHECK(!back.catalog().findByName(QStringLiteral("Device CAN3 Tx Dropped")).userDefined);
    // And the Get's document sends the same list again.
    const MappingResult again = mapToDevice(back);
    CHECK(again.ok());
    CHECK(again.readsExtendedDeviceChannels);
    CHECK(std::memcmp(&again.tables.deviceChannelsExt, &mr.tables.deviceChannelsExt,
                      sizeof(DeviceChannelsExtConfig))
          == 0);
}

// A transmit row whose channel IS a device channel — "Device CAN1 Bus Off"
// broadcast onto the bus so other nodes can watch this unit's health — is
// fully supported on Send and validation-clean, so it must come back from a
// Get. It used to vanish: the signal walk dropped every signal whose label
// names a device channel BEFORE the section-row rebuild, the section came
// back with no rows, and the next Send transmitted zeros where the
// diagnostic had been. Only the catalogue half of that skip was ever right,
// and the last CHECK pins that half staying right.
static void testDeviceChannelTransmitRowSurvivesGet()
{
    Configuration cfg;
    cfg.bus[0].enabled = true;
    CommsSection tx;
    tx.name = QStringLiteral("Bus Health Tx");
    tx.device = SectionDevice::TransmitMessage;
    tx.alignment = SectionAlignment::WordSwap;
    tx.baseAddress = 0x7E0;
    tx.messageLengthBytes = 8;
    tx.transmitRateHz = 50;
    CommsChannelRow row;
    row.channelName = QStringLiteral("Device CAN1 Bus Off");
    row.startBit = 0;
    row.bitLength = 8;
    row.dbcType = int(DbcType::Unsigned);
    row.dbcFactor = 1.0;
    tx.rows.append(row);
    cfg.bus[0].sections.append(tx);

    const MappingResult mr = mapToDevice(cfg);
    CHECK(mr.ok());
    CHECK(mr.tables.messages.size() == 1);

    Configuration back;
    mapFromDevice(mr.tables, back);
    CHECK(back.bus[0].sections.size() == 1);
    if (!back.bus[0].sections.isEmpty()) {
        const CommsSection &s = back.bus[0].sections[0];
        CHECK(s.isTransmit());
        CHECK(s.rows.size() == 1);
        if (s.rows.size() == 1) {
            CHECK(s.rows[0].channelName == QStringLiteral("Device CAN1 Bus Off"));
            CHECK(s.rows[0].startBit == 0);
            CHECK(s.rows[0].bitLength == 8);
        }
    }
    // The rule the skip existed for still holds: the device channel must NOT
    // have come back as an editable user-channel duplicate of itself.
    CHECK(!back.catalog().findByName(QStringLiteral("Device CAN1 Bus Off")).userDefined);
}

// Sections whose bus is Off upload deactivated — no ACTIVE flag — on purpose
// (mapToDevice warns so). A Get used to read that flag as "empty slot" and
// destroy them: message and relay both, gone from the document that had just
// been sent. A real record is told from the zero-fill by src_bus (1..3 in
// every record either side writes, 0 only past the used prefix), so the
// sections must come back — onto a bus that STAYS Off, because a deactivated
// record is testimony that its bus was down, not evidence it is running.
static void testDisabledBusSectionsSurviveGet()
{
    Configuration cfg; // every bus at the Off default
    CommsSection rx;
    rx.name = QStringLiteral("Bench RX");
    rx.device = SectionDevice::ReceiveMessage;
    rx.alignment = SectionAlignment::WordSwap;
    rx.baseAddress = 0x500;
    rx.messageLengthBytes = 8;
    CommsChannelRow row;
    row.channelName = QStringLiteral("Oil Temp");
    row.startBit = 0;
    row.bitLength = 16;
    row.dbcType = int(DbcType::Unsigned);
    row.dbcFactor = 1.0;
    rx.rows.append(row);
    cfg.bus[1].sections.append(rx);
    CommsSection relay;
    relay.name = QStringLiteral("Bench Relay");
    relay.device = SectionDevice::MessageRelay;
    relay.baseAddress = 0x300;
    relay.relayBitmask = 0x7FF;
    relay.routeBusMask = (1 << 2);
    cfg.bus[1].sections.append(relay);

    const MappingResult mr = mapToDevice(cfg);
    CHECK(mr.ok());
    bool warnedDeactivated = false;
    for (const QString &w : mr.warnings)
        if (w.contains(QStringLiteral("upload deactivated")))
            warnedDeactivated = true;
    CHECK(warnedDeactivated);
    CHECK(mr.tables.messages.size() == 1);
    if (!mr.tables.messages.isEmpty()) {
        CHECK(!(mr.tables.messages[0].flags & MSGFLAG_ACTIVE));
        CHECK(mr.tables.messages[0].src_bus == 2);
    }
    CHECK(mr.tables.relays.size() == 1);
    if (!mr.tables.relays.isEmpty())
        CHECK(!(mr.tables.relays[0].flags & RELAYFLAG_ACTIVE));

    Configuration back;
    mapFromDevice(mr.tables, back);
    CHECK(back.bus[1].sections.size() == 2);
    if (back.bus[1].sections.size() == 2) {
        const CommsSection &s = back.bus[1].sections[0];
        CHECK(!s.isTransmit() && !s.isRelay());
        CHECK(s.baseAddress == 0x500);
        CHECK(s.rows.size() == 1);
        if (s.rows.size() == 1)
            CHECK(s.rows[0].channelName == QStringLiteral("Oil Temp"));
        const CommsSection &r = back.bus[1].sections[1];
        CHECK(r.isRelay());
        CHECK(r.baseAddress == 0x300);
        CHECK(r.relayBitmask == 0x7FF);
        CHECK(r.routeBusMask == (1 << 2));
    }
    // Neither the source bus nor the relay's forward target may have been
    // switched on — that is the state the missing ACTIVE flags record.
    CHECK(!back.bus[0].enabled);
    CHECK(!back.bus[1].enabled);
    CHECK(!back.bus[2].enabled);

    // And a genuinely empty slot — the all-zero record the ACTIVE skip was
    // guarding against — still reconstructs nothing.
    DeviceTables padded = mr.tables;
    padded.messages.append(CanMessageConfig{});
    padded.relays.append(RelayConfig{});
    Configuration again;
    mapFromDevice(padded, again);
    CHECK(again.bus[0].sections.size() == 0);
    CHECK(again.bus[1].sections.size() == 2);
    CHECK(again.bus[2].sections.size() == 0);
}

// SECTION NAMES SURVIVE A GET, and the test is a Get into a BLANK document.
//
// That is the whole case. mapFromDevice has always been able to recover a name
// by matching the device's messages against the sections already open in the
// host - so a Get into the document you sent from looked fine, and the gap only
// showed on a unit this host had never seen, where there was nothing to match
// and every section came back named "Receive 0x640" after its id.
//
// Store v18 gives CanMessageConfig and RelayConfig an 18-byte label, paid for
// by MAX_SCRIPT_CHUNKS going 512 -> 384. These cases go through a blank
// Configuration so the prior-matching path cannot answer for the label.
static void testSectionNamesSurviveAGetIntoABlankDocument()
{
    Configuration config;
    config.clear();

    const auto named = [](const char *name, SectionDevice device, quint32 id) {
        CommsSection s;
        s.name = QString::fromUtf8(name);
        s.device = device;
        s.baseAddress = id;
        s.messageLengthBytes = 8;
        return s;
    };

    config.bus[0].enabled = true;
    config.bus[0].sections << named("ECU Broadcast", SectionDevice::ReceiveMessage, 0x640);
    config.bus[1].enabled = true;
    config.bus[1].sections << named("Dash Out", SectionDevice::TransmitMessage, 0x700);
    config.bus[2].enabled = true;
    CommsSection relay = named("Gateway Rule", SectionDevice::MessageRelay, 0x200);
    relay.relayBitmask = 0x7F0;
    relay.routeBusMask = 0x1; // forward to CAN 1
    config.bus[2].sections << relay;

    const MappingResult mapped = mapToDevice(config);
    Configuration blank; // NOT the document that was sent - nothing to match on
    blank.clear();
    mapFromDevice(mapped.tables, blank, nullptr);

    const auto nameOn = [&blank](int bus) {
        return blank.bus[bus].sections.isEmpty() ? QString()
                                                 : blank.bus[bus].sections.first().name;
    };
    std::printf("  names back from a blank Get : %s | %s | %s\n",
                qPrintable(nameOn(0)), qPrintable(nameOn(1)), qPrintable(nameOn(2)));
    CHECK(nameOn(0) == QStringLiteral("ECU Broadcast"));
    CHECK(nameOn(1) == QStringLiteral("Dash Out"));
    // The relay too: it is a section in the list like any other, and a Get that
    // named every message but invented "Relay 0x200" would be a hole with no
    // reason behind it.
    CHECK(nameOn(2) == QStringLiteral("Gateway Rule"));
}

static void testAnUnnamedSectionStillGetsAGeneratedName()
{
    // A section the author never named stores EMPTY rather than the generated
    // text, so the reader can tell "no name" from "a name that looks generated"
    // and fall through to its own rules. Those rules are unchanged.
    Configuration config;
    config.clear();
    config.bus[0].enabled = true;
    CommsSection s;
    s.device = SectionDevice::ReceiveMessage;
    s.baseAddress = 0x640;
    s.messageLengthBytes = 8;
    config.bus[0].sections << s; // no name

    const MappingResult mapped = mapToDevice(config);
    Configuration blank;
    blank.clear();
    mapFromDevice(mapped.tables, blank, nullptr);
    RT_REQUIRE(!blank.bus[0].sections.isEmpty());
    std::printf("  unnamed section comes back as : %s\n",
                qPrintable(blank.bus[0].sections.first().name));
    CHECK(blank.bus[0].sections.first().name == QStringLiteral("Receive 0x640"));
}

static void testALongNameClipsToTheLabelAndDoesNotSplitACodepoint()
{
    // 17 bytes + NUL. The name dialogs do not enforce this yet, so the mapper is
    // the backstop - and it must not cut a multi-byte codepoint in half, which
    // would come back as U+FFFD rather than as a shorter name.
    Configuration config;
    config.clear();
    config.bus[0].enabled = true;

    CommsSection ascii;
    ascii.name = QStringLiteral("Engine Broadcast Frame A"); // 24 bytes
    ascii.device = SectionDevice::ReceiveMessage;
    ascii.baseAddress = 0x640;
    ascii.messageLengthBytes = 8;
    config.bus[0].sections << ascii;

    CommsSection wide;
    // Six 3-byte codepoints = 18 bytes: one past the budget, and the cut lands
    // inside the sixth.
    wide.name = QString::fromUtf8("\xe6\xb8\xa9\xe5\xba\xa6\xe6\xb8\xa9\xe5\xba\xa6\xe6\xb8\xa9\xe5\xba\xa6");
    wide.device = SectionDevice::ReceiveMessage;
    wide.baseAddress = 0x641;
    wide.messageLengthBytes = 8;
    config.bus[0].sections << wide;

    const MappingResult mapped = mapToDevice(config);
    Configuration blank;
    blank.clear();
    mapFromDevice(mapped.tables, blank, nullptr);
    RT_REQUIRE(blank.bus[0].sections.size() == 2);

    const QString back = blank.bus[0].sections.at(0).name;
    std::printf("  24-byte name clipped to      : %s (%d bytes)\n",
                qPrintable(back), int(back.toUtf8().size()));
    CHECK(back == QStringLiteral("Engine Broadcast ").trimmed());
    CHECK(back.toUtf8().size() <= 17);

    const QString wideBack = blank.bus[0].sections.at(1).name;
    std::printf("  6 wide chars clipped to      : %d codepoints, %d bytes\n",
                int(wideBack.size()), int(wideBack.toUtf8().size()));
    CHECK(wideBack.toUtf8().size() <= 17);
    // Five whole characters, not five and a half: no U+FFFD anywhere.
    CHECK(!wideBack.contains(QChar(0xFFFD)));
    CHECK(wideBack.size() == 5);
}

static void testLiveView()
{
    Configuration doc;
    CommsSection rx;
    rx.name = QStringLiteral("Receive 0x100");
    rx.device = SectionDevice::ReceiveMessage;
    rx.baseAddress = 0x100;
    CommsChannelRow row;
    row.channelName = QStringLiteral("Wheel Speed");
    row.bitLength = 16;
    row.dbcFactor = 1.0;
    rx.rows.append(row);
    doc.bus[0].sections.append(rx);

    MathRow math;
    math.active = true;
    math.destChannel = QStringLiteral("Speed Avg");
    doc.mathRows.append(math);

    // No patch: the live view is just the document.
    Configuration live;
    doc.buildLiveView(live, {});
    CHECK(live.generatedChannelNames().contains(QStringLiteral("Wheel Speed")));
    CHECK(live.generatedChannelNames().contains(QStringLiteral("Speed Avg")));
    CHECK(analyzeChannelUsage(live).generators.contains(QStringLiteral("wheel speed")));

    // ADDED: a math row the grid is holding but has not written back counts as
    // a generator, so an input picker offers it.
    MathRow pending;
    pending.active = true;
    pending.destChannel = QStringLiteral("Slip Ratio");
    QList<MathRow> working = doc.mathRows;
    working.append(pending);
    doc.buildLiveView(live, [working](Configuration &c) { c.mathRows = working; });
    CHECK(live.generatedChannelNames().contains(QStringLiteral("Slip Ratio")));
    CHECK(analyzeChannelUsage(live).generators.value(QStringLiteral("slip ratio")).size() == 1);
    CHECK(doc.generatedChannelNames().contains(QStringLiteral("Slip Ratio")) == false);

    // DELETED: a math row removed in the grid stops counting straight away —
    // the case that used to leave a stale "already generated by Math 1".
    doc.buildLiveView(live, [](Configuration &c) { c.mathRows.clear(); });
    CHECK(!live.generatedChannelNames().contains(QStringLiteral("Speed Avg")));
    CHECK(!analyzeChannelUsage(live).generators.contains(QStringLiteral("speed avg")));

    // RE-POINTED: a receive row edited to a different channel frees the old
    // name, so re-using it on another row is not flagged as a second source.
    doc.buildLiveView(live, [](Configuration &c) {
        c.bus[0].sections[0].rows[0].channelName = QStringLiteral("Wheel Speed FL");
    });
    CHECK(!analyzeChannelUsage(live).generators.contains(QStringLiteral("wheel speed")));
    CHECK(analyzeChannelUsage(live).generators.contains(QStringLiteral("wheel speed fl")));

    // A live view is scratch state, never a document: it must not pick up the
    // file path or dirty flag, or a caller could mistake it for one.
    doc.setDirty(true);
    doc.buildLiveView(live, {});
    CHECK(live.filePath().isEmpty());
    CHECK(!live.isDirty());

    // Rebuilding is idempotent — the picker re-runs it after New…/Edit….
    const QStringList once = live.generatedChannelNames();
    doc.buildLiveView(live, {});
    CHECK(live.generatedChannelNames() == once);
}

// The bus rate vocabulary: the kbps<->Hz pair, the display label, the FD test,
// and the warning that keeps a hand-edited degenerate FD honest.
static void testBusRates()
{
    // 83 is the label that lies — GMLAN's 83.333 kbit/s (1 Mbit / 12). Both
    // directions pin to their literals so neither can drift to 83,000 alone.
    CHECK(ct::busRateHz(83) == 83333u);
    CHECK(ct::busRateKbpsFromHz(83333u) == 83);
    CHECK(ct::busRateHz(800) == 800000u);
    CHECK(ct::busRateHz(0) == 0u); // classic: no FD data rate
    // Every base rate the dialog offers survives the there-and-back.
    for (int kbps : {1000, 800, 500, 250, 200, 125, 100, 83, 50})
        CHECK(ct::busRateKbpsFromHz(ct::busRateHz(kbps)) == kbps);
    CHECK(busRateLabel(83) == QStringLiteral("83.3"));
    CHECK(busRateLabel(500) == QStringLiteral("500"));

    // isFd is the DEVICE's test — data EXCEEDS nominal — not "a rate is set".
    BusConfig b;
    b.rateKbps = 500;
    b.dataRateKbps = 1000;
    CHECK(b.isFd());
    b.rateKbps = 1000;
    CHECK(!b.isFd()); // equal rates bring the bus up classic
    b.dataRateKbps = 0;
    CHECK(!b.isFd());

    // The file carries 83 as a plain int — no schema movement.
    BusConfig save;
    save.enabled = true;
    save.rateKbps = 83;
    save.dataRateKbps = 1000;
    const BusConfig loadedBus = BusConfig::fromJson(save.toJson(), kCurrentSchemaVersion);
    CHECK(loadedBus.rateKbps == 83);
    CHECK(loadedBus.dataRateKbps == 1000);
    CHECK(loadedBus.isFd());

    // A hand-edited FD data rate at the base rate cannot come from the dialog
    // (those choices are disabled there); validation must say what the device
    // will actually do with it.
    Configuration deg;
    deg.bus[0].enabled = true;
    deg.bus[0].rateKbps = 1000;
    deg.bus[0].dataRateKbps = 1000;
    CommsSection fdSec;
    fdSec.name = QStringLiteral("FD Frame");
    fdSec.device = SectionDevice::TransmitMessage;
    fdSec.baseAddress = 0x100;
    fdSec.fd = true;
    fdSec.messageLengthBytes = 12;
    deg.bus[0].sections.append(fdSec);
    bool sawClassicWarn = false;
    for (const ValidationIssue &vi : validateConfiguration(deg))
        sawClassicWarn = sawClassicWarn
                         || (vi.severity == ValidationIssue::Warning
                             && vi.message.contains(QStringLiteral("runs this bus classic")));
    CHECK(sawClassicWarn);
}

// The capacity plumbing: what a document is sized against reaches the mapper,
// the dialogs' limits (through Configuration::capacity()), the validation
// summary, the Get plan and the fit check — and comes back from a Get. Every
// number below is deliberately NOT this build's constant, so a site that still
// reads a MAX_* fails here rather than the day a variant ships.
static void testCapacityPlumbing()
{
    // A firmware that holds two constants, forty CRC8 rules and no integrators.
    DeviceCapacity small = DeviceCapacity::builtIn();
    small.tables[int(DeviceTable::Constants)].capacity = 2;
    small.tables[int(DeviceTable::Crc8)].capacity = 40;
    small.tables[int(DeviceTable::Integrators)].capacity = 0;
    small.reported = true;
    CHECK(!small.sameLayout(DeviceCapacity::builtIn()));

    // ---- how two layouts differ, as the update dialog says it ----
    {
        const QStringList diff = layoutDifferences(DeviceCapacity::builtIn(), small);
        CHECK(diff.size() == 3);
        CHECK(diff.contains(QStringLiteral("constants: 100 → 2")));
        CHECK(diff.contains(QStringLiteral("CRC8 rules: 20 → 40")));
        CHECK(diff.contains(QStringLiteral("integrators: 8 → 0")));
        CHECK(layoutDifferences(small, small).isEmpty());
        CHECK(layoutDifferences(DeviceCapacity::builtIn(), DeviceCapacity::builtIn()).isEmpty());
        // A store-version change is a difference on its own, named first.
        DeviceCapacity older = DeviceCapacity::builtIn();
        older.storeVersion = 18;
        const QStringList versioned = layoutDifferences(older, DeviceCapacity::builtIn());
        CHECK(versioned.size() == 1);
        // Against the constant, not a literal: this line is about how the
        // difference is WORDED, and pinning the number here only made it fail
        // on every store bump for a reason that had nothing to do with it.
        CHECK(versioned.first()
              == QStringLiteral("configuration store: v18 → v%1").arg(EXPECTED_STORE_VERSION));
        // A record that grew is a layout change even at the same capacity.
        DeviceCapacity fatter = DeviceCapacity::builtIn();
        fatter.tables[int(DeviceTable::Timers)].itemSize += 8;
        const QStringList grown = layoutDifferences(DeviceCapacity::builtIn(), fatter);
        CHECK(grown.size() == 1 && grown.first().startsWith(QStringLiteral("timers: 32-byte")));
        // A table one side lacks entirely reads as 0 on that side.
        DeviceCapacity longer = DeviceCapacity::builtIn();
        longer.tables.append(TableCapacity{10, 12});
        CHECK(layoutDifferences(DeviceCapacity::builtIn(), longer).size() == 1);
    }

    // ---- the mapper judges "table is full" by the document's capacity ----
    Configuration config;
    for (int i = 0; i < 3; ++i) {
        ConstantRow k;
        k.name = QStringLiteral("K%1").arg(i);
        k.dataType = QStringLiteral("u16");
        k.value = i;
        config.constantRows.append(k);
    }
    CHECK(mapToDevice(config).ok()); // built-in: a hundred constants
    CHECK(mapToDevice(config).tables.capacity.sameLayout(DeviceCapacity::builtIn()));
    config.setCapacity(small);
    {
        const MappingResult mr = mapToDevice(config);
        CHECK(!mr.ok());
        CHECK(mr.errors.join(QLatin1Char('\n'))
                  .contains(QStringLiteral("constant table is full (2)")));
        CHECK(mr.tables.capacity.sameLayout(small)); // stamped even on a refusal
    }
    config.constantRows.removeLast();
    const MappingResult mr = mapToDevice(config);
    CHECK(mr.ok());
    CHECK(mr.tables.constants.size() == 2);
    CHECK(mr.tables.capacity.sameLayout(small));

    // ---- the fit check: fine on the firmware the tables were mapped for,
    // refused on one that holds less, and named by table ----
    CHECK(tablesExceeding(mr.tables, small).isEmpty());
    {
        DeviceCapacity smaller = small;
        smaller.tables[int(DeviceTable::Constants)].capacity = 1;
        const QStringList over = tablesExceeding(mr.tables, smaller);
        CHECK(over.size() == 1);
        CHECK(over.first() == QStringLiteral("2 constants, but this device holds 1"));
        // A table the firmware lacks counts only when the configuration uses
        // it: `small` has no integrator table and nothing here needs one.
        DeviceCapacity none = small;
        none.tables[int(DeviceTable::Constants)].capacity = 0;
        CHECK(tablesExceeding(mr.tables, none).first()
              == QStringLiteral("2 constants, but this device holds 0"));
    }

    // ---- a Get hands the unit's capacity to the document it rebuilds ----
    {
        Configuration back;
        CHECK(back.capacity().sameLayout(DeviceCapacity::builtIn()));
        mapFromDevice(mr.tables, back);
        CHECK(back.capacity().sameLayout(small));
        CHECK(back.constantRows.size() == 2);
        // ...a live view sizes like its source, and a New document like this
        // build again.
        Configuration view;
        back.copyContentTo(view);
        CHECK(view.capacity().sameLayout(small));
        back.clear();
        CHECK(back.capacity().sameLayout(DeviceCapacity::builtIn()));
    }

    // ---- validation reports "n of m" against the document's numbers ----
    {
        Configuration v;
        v.setCapacity(small);
        bool found = false;
        for (const ValidationIssue &issue : validateConfiguration(v))
            if (issue.location == QStringLiteral("Device usage")
                && issue.message.contains(QStringLiteral("/40 CRC8 rules")))
                found = true;
        CHECK(found);
    }

    // ---- the Get plan reads what the unit holds, not what this build assumes ----
    const auto count = [](const QByteArray &p) {
        return int(quint8(p[2])) | (int(quint8(p[3])) << 8);
    };
    const auto start = [](const QByteArray &p) {
        return int(quint8(p[0])) | (int(quint8(p[1])) << 8);
    };
    {
        int crc8Reads = 0, integReads = 0, constReads = 0;
        for (const auto &r : ConfigTransfer::planGetRequestsForTest(small)) {
            if (r.first == CMD_READ_CRC8_CFG) {
                ++crc8Reads; // forty in one chunk, from zero
                CHECK(start(r.second) == 0 && count(r.second) == 40);
            }
            if (r.first == CMD_READ_INTEG_CFG)
                ++integReads;
            if (r.first == CMD_READ_CONST_CFG) {
                ++constReads;
                CHECK(count(r.second) == 2);
            }
        }
        CHECK(crc8Reads == 1);
        CHECK(integReads == 0); // a table the firmware lacks is not asked for
        CHECK(constReads == 1);
    }
    {
        // 510 messages — the 9-bit ceiling — is eleven reads of fifty, the last
        // of ten; and built-in reads exactly the ranges it always did.
        DeviceCapacity wide = DeviceCapacity::builtIn();
        wide.tables[int(DeviceTable::Messages)].capacity = 510;
        int msgReads = 0, lastCount = 0;
        for (const auto &r : ConfigTransfer::planGetRequestsForTest(wide))
            if (r.first == CMD_READ_MSG_CFG) {
                ++msgReads;
                lastCount = count(r.second);
            }
        CHECK(msgReads == 11 && lastCount == 10);
        int crc8Builtin = 0;
        for (const auto &r : ConfigTransfer::planGetRequestsForTest(DeviceCapacity::builtIn()))
            if (r.first == CMD_READ_CRC8_CFG) {
                ++crc8Builtin;
                CHECK(count(r.second) == MAX_CRC8_MESSAGES);
            }
        CHECK(crc8Builtin == 1);
    }

    // ---- the file records the target, but only once one was chosen ----
    {
        QTemporaryFile file;
        CHECK(file.open());
        const QString path = file.fileName();
        file.close();
        QString error;
        // Never targeted: the file carries nothing and loads as built-in — the
        // shape every .ct3 written before the report has.
        Configuration plain;
        CHECK(plain.saveToFile(path, &error));
        Configuration plainBack;
        CHECK(plainBack.loadFromFile(path, &error));
        CHECK(!plainBack.capacity().reported);
        CHECK(plainBack.capacity().sameLayout(DeviceCapacity::builtIn()));

        Configuration targeted;
        DeviceCapacity chosen = small;
        chosen.label = QStringLiteral("can-triple-9.9.9.ctf (firmware 9.9.9)");
        targeted.setCapacity(chosen);
        CHECK(targeted.isDirty()); // choosing a target is an edit
        targeted.setDirty(false);
        targeted.setCapacity(chosen); // ...and choosing the same one again is not
        CHECK(!targeted.isDirty());
        CHECK(targeted.saveToFile(path, &error));
        Configuration targetedBack;
        CHECK(targetedBack.loadFromFile(path, &error));
        CHECK(targetedBack.capacity().reported);
        CHECK(targetedBack.capacity().sameLayout(small));
        CHECK(targetedBack.capacity().label == chosen.label);
        CHECK(targetedBack.capacity().storeVersion == small.storeVersion);
        CHECK(!targetedBack.isDirty()); // a load is not an edit
        // The JSON both ways, the shape the body holds; no tables is no target.
        DeviceCapacity viaJson;
        CHECK(DeviceCapacity::fromJson(chosen.toJson(), &viaJson));
        CHECK(viaJson.sameLayout(chosen) && viaJson.label == chosen.label && viaJson.reported);
        CHECK(!DeviceCapacity::fromJson(QJsonObject(), &viaJson));
    }

    // ---- a package records the sizes its stream writes, and the install
    // verdict holds them against the unit ----
    {
        SecurePackagePolicy policy;
        policy.key = deriveLicenseKey(QStringLiteral("fleet master phrase"));
        policy.tableCounts = tableCountsOf(mr.tables); // two constants, nothing else
        CHECK(policy.tableCounts.size() == DEVICE_TABLE_COUNT);
        CHECK(policy.tableCounts[int(DeviceTable::Constants)] == 2);
        CHECK(policy.tableCounts[int(DeviceTable::Crc8)] == 0);
        CHECK(SecurePackagePolicy::fromJson(policy.toJson()).tableCounts == policy.tableCounts);
        // A format-3 policy keeps them past the withheld-keys return.
        SecurePackagePolicy sealed = policy;
        sealed.keysWithheld = true;
        CHECK(SecurePackagePolicy::fromJson(sealed.toJson()).tableCounts == policy.tableCounts);
        SecurePackagePolicy older;
        older.key = policy.key;
        CHECK(SecurePackagePolicy::fromJson(older.toJson()).tableCounts.isEmpty());

        DeviceMatchFacts unit;
        unit.licensed = true;
        unit.capacityKnown = true;
        unit.capacity = small;
        CHECK(packageInstallVerdict(policy, unit).ok());
        unit.capacity.tables[int(DeviceTable::Constants)].capacity = 1;
        const InstallVerdict v = packageInstallVerdict(policy, unit);
        CHECK(!v.ok() && v.mismatches.isEmpty());
        CHECK(v.shortfalls.size() == 1);
        CHECK(v.shortfalls.first() == QStringLiteral("2 constants, but this device holds 1"));
        // A unit whose capacity could not be read is not judged on it, and an
        // older package that recorded nothing is not judged either.
        unit.capacityKnown = false;
        CHECK(packageInstallVerdict(policy, unit).ok());
        unit.capacityKnown = true;
        CHECK(packageInstallVerdict(older, unit).ok());

        // A package that declares a plan (a CAN Triple 2.0 from phase 4) says
        // so, with its references, and installs only on a unit that takes one,
        // judged against that unit's rooms.
        SecurePackagePolicy planned = policy;
        planned.needsLabelStore = true;
        planned.needsPlan = true;
        planned.references = 3;
        planned.signalRecordsHigh = true; // built for 2.0.6, as planTarget() is
        const SecurePackagePolicy planBack = SecurePackagePolicy::fromJson(planned.toJson());
        CHECK(planBack.needsPlan && planBack.references == 3);
        const SecurePackagePolicy plainBack = SecurePackagePolicy::fromJson(policy.toJson());
        CHECK(!plainBack.needsPlan && plainBack.references == -1);
        unit.capacity = labelStoreTarget(); // a 2.0 whose firmware predates the plan
        const InstallVerdict noPlan = packageInstallVerdict(planned, unit);
        CHECK(!noPlan.ok() && noPlan.planMissing && !noPlan.labelStoreMissing);
        unit.capacity = planTarget();
        CHECK(packageInstallVerdict(planned, unit).ok());
        unit.capacity.plan.arenaBytes = 8;
        const InstallVerdict tight = packageInstallVerdict(planned, unit);
        CHECK(!tight.ok() && !tight.planMissing && tight.shortfalls.size() == 1
              && tight.shortfalls[0].contains(QStringLiteral("working memory")));
        // A package that declares none installs on a unit that takes a plan.
        SecurePackagePolicy unplanned = planned;
        unplanned.needsPlan = false;
        unplanned.references = -1;
        unit.capacity = planTarget();
        CHECK(packageInstallVerdict(unplanned, unit).ok());
        // The channel records' size (store v24): 36 bytes a record on a CAN
        // Triple 2.0 from 2.0.6, 32 before, held to each other both ways; a
        // package that writes no channel records is not judged on them.
        CHECK(SecurePackagePolicy::fromJson(planned.toJson()).signalRecordsHigh
              && !SecurePackagePolicy::fromJson(policy.toJson()).signalRecordsHigh);
        SecurePackagePolicy before206 = planned;
        before206.signalRecordsHigh = false;
        const InstallVerdict newerUnit = packageInstallVerdict(before206, unit);
        CHECK(!newerUnit.ok() && newerUnit.signalFormMismatch && newerUnit.shortfalls.isEmpty());
        DeviceCapacity unit205 = planTarget();
        unit205.canFeatures &= ~CAPACITY_CAN_SELECTOR_32;
        unit.capacity = unit205;
        CHECK(packageInstallVerdict(before206, unit).ok());
        const InstallVerdict olderUnit = packageInstallVerdict(planned, unit);
        CHECK(!olderUnit.ok() && olderUnit.signalFormMismatch);
        SecurePackagePolicy noChannels = before206;
        noChannels.tableCounts[int(DeviceTable::Signals)] = 0;
        unit.capacity = planTarget();
        CHECK(!packageInstallVerdict(noChannels, unit).signalFormMismatch);
        // Received identifiers of 4 bytes in a CAN Triple's records: only on a
        // unit that says it compares them (1.0.16), never on one that could not
        // say.
        SecurePackagePolicy rx32 = policy;
        rx32.receivedSelectors32 = true;
        CHECK(SecurePackagePolicy::fromJson(rx32.toJson()).receivedSelectors32
              && !SecurePackagePolicy::fromJson(policy.toJson()).receivedSelectors32);
        unit.capacity = DeviceCapacity::builtIn();
        unit.capacity.reported = true;
        const InstallVerdict on1015 = packageInstallVerdict(rx32, unit);
        CHECK(!on1015.ok() && on1015.receivedSelectors32Missing);
        unit.capacity.canFeatures |= CAPACITY_CAN_SELECTOR_32_RX;
        CHECK(packageInstallVerdict(rx32, unit).ok() && packageInstallVerdict(policy, unit).ok());
        unit.capacityKnown = false;
        CHECK(packageInstallVerdict(rx32, unit).receivedSelectors32Missing);
        unit.capacityKnown = true;
        unit.capacity = planTarget();
        // A unit whose capacity could not be read is not refused for it.
        unit.capacityKnown = false;
        CHECK(!packageInstallVerdict(planned, unit).planMissing);

        // Phase 4, step 3b: a package that writes units and value names says
        // so, with how many value names its plan declares, and installs only
        // on a unit that keeps them; the value names take that unit's room for
        // names, judged with the rest.
        unit.capacityKnown = true;
        SecurePackagePolicy kinds = planned;
        kinds.labelFlags = LABEL_FLAG_UNITS | LABEL_FLAG_VALUE_NAMES;
        kinds.valueNames = 6;
        const SecurePackagePolicy kindsBack = SecurePackagePolicy::fromJson(kinds.toJson());
        CHECK(kindsBack.labelFlags == kinds.labelFlags && kindsBack.valueNames == 6);
        CHECK(SecurePackagePolicy::fromJson(planned.toJson()).labelFlags == 0
              && SecurePackagePolicy::fromJson(planned.toJson()).valueNames == 0);
        unit.capacity = planTarget(); // a 2.0 that keeps the names alone
        const InstallVerdict noKinds = packageInstallVerdict(kinds, unit);
        CHECK(!noKinds.ok() && noKinds.labelKindsMissing && !noKinds.planMissing);
        CHECK(packageInstallVerdict(planned, unit).ok()); // a package of the names alone
        unit.capacity.labelFlags = LABEL_FLAG_UNITS | LABEL_FLAG_VALUE_NAMES;
        CHECK(packageInstallVerdict(kinds, unit).ok());
        kinds.valueNames = 2000;
        unit.capacity.plan.labelRegionBytes = 32 * 1024;
        const InstallVerdict cramped = packageInstallVerdict(kinds, unit);
        CHECK(!cramped.ok() && !cramped.labelKindsMissing && cramped.shortfalls.size() == 1
              && cramped.shortfalls[0].contains(QStringLiteral("names need")));
        unit.capacityKnown = false;
        CHECK(!packageInstallVerdict(kinds, unit).labelKindsMissing);
    }
}

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);

    // Report mode: "test_roundtrip <file.ct3>" prints the Channel Summary
    // Report for a saved configuration (handy for eyeballing real configs).
    if (argc > 1) {
        Configuration cfg;
        QString error;
        if (!cfg.loadFromFile(QString::fromLocal8Bit(argv[1]), &error)) {
            std::printf("Could not load %s: %s\n", argv[1], qPrintable(error));
            return 1;
        }
        std::printf("%s", qPrintable(configSummaryText(cfg)));
        return 0;
    }

    testCrc();
    testCobs();
    testFramer();
    testExtraction();
    testMapper();
    testAdvancedMath();
    testConfigJson();
    testDeviceLockRemoved();
    testConstants();
    testIntegrators();
    testDbcImport();
    testChannellessIdentifierStillTransmits();
    testClampToRangeSurvivesEveryTrip();
    testConfigReport();
    testTransmitOrder();
    testMessageRelay();
    testTransmitCrc8();
    testTransmitCrc8Fd();
    testFastDataRates();
    testLabelStore();
    testStoredProject();
    testPlannedTables();
    testCrc8LongRules();
    testConfigNotes();
    testBrsPerMessage();
    testUdsRequest();
    testGatewayTablesSendAndGet();
    testCompound32();
    testRetainedChannels();
    testUnitsAndValueNames();
    testUnitTarget();
    testMigratedResetIsTheExactInverse();
    testTriggeredTransmit();
    testConditionOutputsAreBoolean();
    testUnusedConditionSlots();
    testAdoptsUnitTarget();
    testBusRates();
    testLookupTables();
    testChannelReferenceVsWrite();
    testBitLayout();
    testCryptoPrimitives();
    testAccessKeys();
    testSecureFile();
    testLegacyFormat1Files();
    testBinaryConfigFormat();
    testTimerTriggerMigration();
    testRenamingAMessageRepointsWhatNamedIt();
    testCounterUnusedInputsStayDormant();
    testCounterMessageInputsAreValidated();
    testMessageEventsWarnOnOlderTargets();
    testQualifyMaskDropsMessageComparisonsAtTheMapper();
    testConditionQualifierPersists();
    testRetainedScriptDocument();
    testProtectedDocument();
    testConcealedSaveGuards();
    testProtectedMessage();
    testMonitorPayloadShapes();
    testDeviceLinkReadCommands();
    testCapacityPlumbing();
    testAscLog();
    testCanLogExportFormats();
    testDeviceChannelsAlwaysMapped();
    testDeviceChannelTransmitRowSurvivesGet();
    testTxDroppedChannels();
    testDisabledBusSectionsSurviveGet();
    testSectionNamesSurviveAGetIntoABlankDocument();
    testAnUnnamedSectionStillGetsAGeneratedName();
    testALongNameClipsToTheLabelAndDoesNotSplitACodepoint();
    testLiveView();
    if (failures == 0)
        std::printf("ALL TESTS PASSED\n");
    else
        std::printf("%d FAILURES\n", failures);
    return failures == 0 ? 0 : 1;
}
