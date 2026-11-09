// Which product and firmware a document is made for, and what that lets it use.
//
// Three things are pinned here, all of them below the widgets:
//
//   THE GATE (target_features.h) — what an original CAN Triple, a CAN Triple
//   2.0 on firmware from before a feature and a current CAN Triple 2.0 each
//   offer, and what a greyed control says about it: the original is told it
//   needs a CAN Triple 2.0 and where to make the configuration one; an older
//   2.0 is told which firmware brought the feature, where that is known.
//
//   THE INSTALLED FIRMWARE (bundled_firmware.h) — of a folder of images, the
//   newest valid one of the right board is the product's target, labelled as
//   Choose Firmware Image labels it, its version kept in the file.
//
//   A CHANGE OF TARGET (checkTargetChange, unit_target.h) — moving a document
//   that uses a UDS request to the original CAN Triple lists that request as
//   something the new target cannot run; moving it the other way lists
//   nothing.

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonObject>
#include <QTemporaryDir>

#include <cstdio>
#include <cstring>

#include "../src/model/bundled_firmware.h"
#include "../src/model/configuration.h"
#include "../src/model/device_mapper.h"
#include "../src/model/target_features.h"
#include "../src/model/unit_target.h"
#include "../src/protocol/firmware_image.h"
#include "../src/protocol/wire_structs.h"

static int fails = 0;

#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);              \
            ++fails;                                                                 \
        }                                                                            \
    } while (0)

namespace {

using namespace ct;

const TargetFeature kAll[] = {
    TargetFeature::UdsRequests,      TargetFeature::Crc8WholeId,   TargetFeature::Crc8DataRuns,
    TargetFeature::Crc8FdBytes,      TargetFeature::Crc8LongRules, TargetFeature::FastData,
    TargetFeature::BrsPerMessage,    TargetFeature::RetainedChannels, TargetFeature::Selector32,
    TargetFeature::Selector32Receive,
};

// A CAN Triple 2.0 as far as the Manager can tell one: its names apart from
// its records. `current` adds every feature this build knows of.
DeviceCapacity canTriple2(bool current, const QString &firmware)
{
    DeviceCapacity cap = DeviceCapacity::builtIn();
    cap.labelBytes = LABEL_STORE_BYTES;
    cap.reported = true;
    cap.firmware = firmware;
    cap.label = QStringLiteral("can-triple-2-%1.ctf (firmware %1)").arg(firmware);
    if (current) {
        cap.crc8Features = CAPACITY_CRC8_WHOLE_ID | CAPACITY_CRC8_DATA_RUNS
                           | CAPACITY_CRC8_LONG_RULES;
        cap.canFeatures = CAPACITY_CAN_FAST_DATA | CAPACITY_CAN_BRS_PER_MESSAGE
                          | CAPACITY_CAN_UDS_REQUESTS | CAPACITY_CAN_SELECTOR_32;
        cap.retainedValues = 64;
        cap.retainedChannels = true;
        cap.tables.resize(int(DeviceTable::Uds) + 1); // the 1.x layout stops at the CRC8 rules
        cap.tables[int(DeviceTable::Uds)] = TableCapacity{32, int(sizeof(UdsConfig))};
    }
    return cap;
}

// A .ctf the device's own validator accepts, for `product` at `version`: the
// header and the CRC over recognisable filler (as test_firmware_update_dialog
// builds them), with no capacity block.
QString writeImage(const QString &dir, const QString &name, quint16 product, int major, int minor,
                   int patch)
{
    QByteArray img(8192, char(0));
    for (int i = 0; i < img.size(); ++i)
        img[i] = char((i * 7 + 11) & 0xFF);
    FwImageHeader hdr{};
    hdr.magic = FW_IMAGE_MAGIC;
    hdr.header_version = FW_IMAGE_HDR_VERSION;
    hdr.product_id = product;
    hdr.image_size = quint32(img.size());
    hdr.fw_version_major = quint16(major);
    hdr.fw_version_minor = quint16(minor);
    hdr.fw_version_patch = quint16(patch);
    hdr.flash_store_version = 20;
    hdr.min_bootloader_version = (product == FW_PRODUCT_CAN_TRIPLE_2) ? 3 : 1;
    std::memcpy(img.data() + FW_IMAGE_HEADER_OFFSET, &hdr, sizeof(hdr));
    quint32 crc = fw_crc32_update(FW_CRC32_INIT, img.constData(), FW_IMAGE_CRC_OFFSET);
    crc = fw_crc32_update(crc, img.constData() + FW_IMAGE_CRC_OFFSET + 4,
                          quint32(img.size()) - FW_IMAGE_CRC_OFFSET - 4);
    crc = fw_crc32_final(crc);
    std::memcpy(img.data() + FW_IMAGE_CRC_OFFSET, &crc, sizeof(crc));
    const QString path = QDir(dir).filePath(name);
    QFile f(path);
    if (f.open(QIODevice::WriteOnly))
        f.write(img);
    return path;
}

// ------------------------------------------------------------------ the gate

void testTheOriginalCanTriple()
{
    std::puts("the original CAN Triple has none of the 2.0's features, and says how to get them");
    const DeviceCapacity cap = DeviceCapacity::builtIn();
    for (TargetFeature f : kAll) {
        CHECK(!targetHas(cap, f));
        CHECK(!targetLacksText(cap, f).isEmpty());
    }
    const QString uds = targetLacksText(cap, TargetFeature::UdsRequests);
    CHECK(uds.startsWith(QStringLiteral("Needs a CAN Triple 2.0.")));
    CHECK(uds.contains(QStringLiteral("File > Target Firmware")));
    // Received 4-byte compound identifiers reached the original too.
    CHECK(targetLacksText(cap, TargetFeature::Selector32Receive)
              .contains(QStringLiteral("CAN Triple firmware 1.0.16 or later")));
    // ...and a CAN Triple on 1.0.16 has them.
    DeviceCapacity v116 = cap;
    v116.canFeatures = CAPACITY_CAN_SELECTOR_32_RX;
    CHECK(targetHas(v116, TargetFeature::Selector32Receive));
    CHECK(!targetHas(v116, TargetFeature::Selector32));
    CHECK(targetProductName(v116) == QStringLiteral("CAN Triple"));
}

void testAnOlderCanTriple2()
{
    std::puts("an older CAN Triple 2.0 is told which firmware brought a feature");
    const DeviceCapacity cap = canTriple2(false, QStringLiteral("2.0.2"));
    CHECK(targetProductName(cap) == QStringLiteral("CAN Triple 2.0"));
    const QString uds = targetLacksText(cap, TargetFeature::UdsRequests);
    CHECK(uds.contains(QStringLiteral("CAN Triple 2.0 firmware 2.0.4 or later")));
    CHECK(uds.contains(QStringLiteral("CAN Triple 2.0 · firmware 2.0.2")));
    CHECK(uds.contains(QStringLiteral("Choose newer firmware in File > Target Firmware")));
    CHECK(targetLacksText(cap, TargetFeature::BrsPerMessage)
              .contains(QStringLiteral("2.0.3 or later")));
    // Where no single version is worth naming, newer firmware is the answer.
    CHECK(targetLacksText(cap, TargetFeature::Crc8LongRules)
              .startsWith(QStringLiteral("Needs newer CAN Triple 2.0 firmware")));
}

void testACurrentCanTriple2()
{
    std::puts("a current CAN Triple 2.0 has every feature, and nothing is greyed");
    const DeviceCapacity cap = canTriple2(true, QStringLiteral("2.0.11"));
    for (TargetFeature f : kAll) {
        CHECK(targetHas(cap, f));
        CHECK(targetLacksText(cap, f).isEmpty());
    }
}

void testTheTargetAtAGlance()
{
    std::puts("the status bar's summary names the product and the firmware");
    CHECK(targetSummary(DeviceCapacity::builtIn())
          == QStringLiteral("CAN Triple · built-in numbers"));
    CHECK(targetSummary(canTriple2(true, QStringLiteral("2.0.11")))
          == QStringLiteral("CAN Triple 2.0 · firmware 2.0.11"));
    // A file saved before the version was kept: read from its label.
    DeviceCapacity old = canTriple2(true, QStringLiteral("2.0.9"));
    old.firmware.clear();
    CHECK(targetFirmwareVersion(old) == QStringLiteral("2.0.9"));
    CHECK(targetSummary(old) == QStringLiteral("CAN Triple 2.0 · firmware 2.0.9"));
    // A unit that did not say which firmware it runs keeps its label.
    DeviceCapacity unit = canTriple2(true, QString());
    unit.label = QStringLiteral("device on COM43");
    CHECK(targetSummary(unit) == QStringLiteral("CAN Triple 2.0 · device on COM43"));
}

void testTheFirmwareTravelsInTheFile()
{
    std::puts("the target's firmware is saved with it, and is no part of what the target is");
    const DeviceCapacity cap = canTriple2(true, QStringLiteral("2.0.11"));
    DeviceCapacity back;
    CHECK(DeviceCapacity::fromJson(cap.toJson(), &back));
    CHECK(back.firmware == QStringLiteral("2.0.11"));
    CHECK(back.sameTarget(cap));
    DeviceCapacity other = cap;
    other.firmware = QStringLiteral("2.0.12");
    CHECK(other.sameTarget(cap));
    // A target with nothing to say about its firmware writes nothing for it.
    CHECK(!DeviceCapacity::builtIn().toJson().contains(QStringLiteral("firmware")));
}

// --------------------------------------------------------- installed firmware

void testTheNewestImageOfTheBoard()
{
    std::puts("of a folder of images, the newest valid one of the board is the target");
    QTemporaryDir dir;
    CHECK(dir.isValid());
    writeImage(dir.path(), QStringLiteral("can-triple-1.0.15.ctf"), FW_PRODUCT_CAN_TRIPLE, 1, 0, 15);
    writeImage(dir.path(), QStringLiteral("can-triple-1.0.16.ctf"), FW_PRODUCT_CAN_TRIPLE, 1, 0, 16);
    writeImage(dir.path(), QStringLiteral("can-triple-2-2.0.11.ctf"), FW_PRODUCT_CAN_TRIPLE_2, 2,
               0, 11);
    // A damaged image of a later version is passed over, not planned for.
    {
        QFile f(QDir(dir.path()).filePath(QStringLiteral("can-triple-1.0.99.ctf")));
        if (f.open(QIODevice::WriteOnly))
            f.write(QByteArray(8192, char(0x5A)));
    }
    // So is a variant one folder down, newer though it is.
    QDir(dir.path()).mkdir(QStringLiteral("Variants"));
    writeImage(QDir(dir.path()).filePath(QStringLiteral("Variants")),
               QStringLiteral("can-triple-1.0.17-crc40.ctf"), FW_PRODUCT_CAN_TRIPLE, 1, 0, 17);

    QString why;
    const std::optional<BundledTarget> v1 = newestTargetIn(dir.path(), BoardFamily::CanTriple, &why);
    CHECK(v1.has_value());
    if (v1) {
        CHECK(v1->version == QStringLiteral("1.0.16"));
        CHECK(QFileInfo(v1->path).fileName() == QStringLiteral("can-triple-1.0.16.ctf"));
        CHECK(v1->capacity.reported);
        CHECK(v1->capacity.firmware == QStringLiteral("1.0.16"));
        CHECK(v1->capacity.label == QStringLiteral("can-triple-1.0.16.ctf (firmware 1.0.16)"));
        // An image without a capacity block holds the built-in numbers.
        CHECK(v1->capacity.sameLayout(DeviceCapacity::builtIn()));
        CHECK(targetSummary(v1->capacity) == QStringLiteral("CAN Triple · firmware 1.0.16"));
    }
    const std::optional<BundledTarget> v2 =
        newestTargetIn(dir.path(), BoardFamily::CanTriple2, &why);
    CHECK(v2.has_value() && v2->version == QStringLiteral("2.0.11"));

    // None of the board: nothing, and why.
    QTemporaryDir empty;
    why.clear();
    CHECK(!newestTargetIn(empty.path(), BoardFamily::CanTriple2, &why).has_value());
    CHECK(why.startsWith(QStringLiteral("No CAN Triple 2.0 firmware was installed")));
    why.clear();
    CHECK(!newestTargetIn(QDir(empty.path()).filePath(QStringLiteral("missing")),
                          BoardFamily::CanTriple, &why)
               .has_value());
    CHECK(!why.isEmpty());
}

// ---------------------------------------------------------- a change of target

void testAChangeOfTarget()
{
    std::puts("a change of target lists what the new one cannot run, a move up nothing");
    DeviceCapacity withUds = DeviceCapacity::builtIn();
    withUds.canFeatures |= CAPACITY_CAN_UDS_REQUESTS;
    withUds.tables.resize(int(DeviceTable::Uds) + 1);
    withUds.tables[int(DeviceTable::Uds)] = TableCapacity{32, int(sizeof(UdsConfig))};
    withUds.reported = true;
    withUds.label = QStringLiteral("a CAN Triple 2.0 with UDS requests");

    Configuration config;
    config.bus[0].enabled = true;
    config.bus[0].rateKbps = 500;
    Channel speed;
    speed.name = QStringLiteral("Vehicle Speed");
    speed.dataType = QStringLiteral("u16");
    speed.userDefined = true;
    config.catalog().addOrUpdateUserChannel(speed);
    CommsSection uds;
    uds.name = QStringLiteral("Read VIN");
    uds.device = SectionDevice::UdsRequest;
    uds.baseAddress = 0x7E0;
    uds.udsResponseAddress = 0x7E8;
    uds.udsRequest = QByteArray::fromHex("22F190");
    uds.messageLengthBytes = 20;
    uds.transmitRateHz = 1;
    CommsChannelRow row;
    row.channelName = QStringLiteral("Vehicle Speed");
    row.startBit = 24;
    row.bitLength = 16;
    uds.rows.append(row);
    config.bus[0].sections.append(uds);
    config.setCapacity(withUds);

    const auto map = [](const Configuration &c) { return mapToDevice(c); };
    const UnitTargetCheck down = checkTargetChange(config, DeviceCapacity::builtIn(), map);
    CHECK(down.differs);
    bool named = false;
    for (const QString &line : down.problems)
        if (line.contains(QStringLiteral("UDS")))
            named = true;
    CHECK(named);
    if (!named)
        for (const QString &line : down.problems)
            std::printf("    problem: %s\n", qPrintable(line));
    // The document is judged on copies and left exactly as it was.
    CHECK(config.capacity().sameTarget(withUds));

    config.setCapacity(DeviceCapacity::builtIn());
    const UnitTargetCheck up = checkTargetChange(config, withUds, map);
    CHECK(up.differs && up.problems.isEmpty());
    // To the same target: nothing to judge.
    CHECK(!checkTargetChange(config, DeviceCapacity::builtIn(), map).differs);
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    testTheOriginalCanTriple();
    testAnOlderCanTriple2();
    testACurrentCanTriple2();
    testTheTargetAtAGlance();
    testTheFirmwareTravelsInTheFile();
    testTheNewestImageOfTheBoard();
    testAChangeOfTarget();
    std::printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails ? 1 : 0;
}
