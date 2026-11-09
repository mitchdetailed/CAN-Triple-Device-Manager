#include "target_features.h"

#include <QRegularExpression>

namespace ct {

namespace {

// Where a document's target is changed, as the tooltips name it.
const QString kWhere = QStringLiteral("File > Target Firmware…");

// The CAN Triple 2.0 firmware a feature came with, where that is worth naming;
// empty for the ones every released 2.0 firmware has.
QString sinceOnCanTriple2(TargetFeature feature)
{
    switch (feature) {
    case TargetFeature::UdsRequests:
        return QStringLiteral("2.0.4");
    case TargetFeature::BrsPerMessage:
        return QStringLiteral("2.0.3");
    case TargetFeature::Selector32:
    case TargetFeature::Selector32Receive:
        return QStringLiteral("2.0.6");
    case TargetFeature::FlexibleTables:
    case TargetFeature::MovingAverages:
    case TargetFeature::ScriptFrames:
        return QStringLiteral("2.0.12");
    case TargetFeature::TxModes:
    case TargetFeature::AliveCounters:
    case TargetFeature::RxIdMask:
    case TargetFeature::BusSleep:
    case TargetFeature::ChecksumAlgorithms:
    case TargetFeature::MemoryMaths:
    case TargetFeature::DiagResponder:
    case TargetFeature::UdsRequestChannels:
    case TargetFeature::PidControllers:
    case TargetFeature::ScriptTables:
        return QStringLiteral("2.1.0");
    default:
        return QString();
    }
}

} // namespace

bool targetHas(const DeviceCapacity &target, TargetFeature feature)
{
    switch (feature) {
    case TargetFeature::UdsRequests:
        return target.udsRequests();
    case TargetFeature::Crc8WholeId:
        return target.crc8WholeId();
    case TargetFeature::Crc8DataRuns:
        return target.crc8DataRuns();
    case TargetFeature::Crc8FdBytes:
        return target.crc8MaxByte() > 7;
    case TargetFeature::Crc8LongRules:
        return target.crc8LongRules();
    case TargetFeature::FastData:
        return target.fastData();
    case TargetFeature::BrsPerMessage:
        return target.brsPerMessage();
    case TargetFeature::RetainedChannels:
        return target.retainsChannels();
    case TargetFeature::Selector32:
        return target.selector32();
    case TargetFeature::Selector32Receive:
        return target.selector32Receive();
    case TargetFeature::FlexibleTables:
        return target.flexibleTables();
    case TargetFeature::MovingAverages:
        return target.movingAverages();
    case TargetFeature::ScriptFrames:
        return target.scriptFrames();
    case TargetFeature::TxModes:
        return target.txModes();
    case TargetFeature::AliveCounters:
        return target.aliveCounters();
    case TargetFeature::RxIdMask:
        return target.rxIdMask();
    case TargetFeature::BusSleep:
        return target.busSleep();
    case TargetFeature::ChecksumAlgorithms:
        return target.crc8Algorithms();
    case TargetFeature::MemoryMaths:
        return target.memoryMaths();
    case TargetFeature::DiagResponder:
        return target.diagResponder();
    case TargetFeature::UdsRequestChannels:
        return target.udsRequestChannels();
    case TargetFeature::PidControllers:
        return target.pidControllers();
    case TargetFeature::ScriptTables:
        return target.scriptTables();
    }
    return false;
}

QString targetLacksText(const DeviceCapacity &target, TargetFeature feature)
{
    if (targetHas(target, feature))
        return QString();
    if (target.isCanTriple2()) {
        // A CAN Triple 2.0 whose firmware came before the feature.
        const QString since = sinceOnCanTriple2(feature);
        const QString needs =
            since.isEmpty()
                ? QStringLiteral("Needs newer CAN Triple 2.0 firmware than this configuration's "
                                 "target, %1.")
                      .arg(targetSummary(target))
                : QStringLiteral("Needs CAN Triple 2.0 firmware %1 or later; this configuration's "
                                 "target is %2.")
                      .arg(since, targetSummary(target));
        return needs + QStringLiteral(" Choose newer firmware in %1").arg(kWhere);
    }
    // The original CAN Triple. One feature reached it too, at 1.0.16.
    if (feature == TargetFeature::Selector32Receive)
        return QStringLiteral("Needs CAN Triple firmware 1.0.16 or later, or a CAN Triple 2.0: "
                              "choose either in %1")
            .arg(kWhere);
    return QStringLiteral("Needs a CAN Triple 2.0. To make this a CAN Triple 2.0 configuration, "
                          "choose CAN Triple 2.0 in %1")
        .arg(kWhere);
}

QString targetProductName(const DeviceCapacity &target)
{
    return target.isCanTriple2() ? QStringLiteral("CAN Triple 2.0") : QStringLiteral("CAN Triple");
}

QString targetFirmwareVersion(const DeviceCapacity &target)
{
    if (!target.firmware.isEmpty())
        return target.firmware;
    // A label this program wrote for a firmware image: "name.ctf (firmware 2.0.11)".
    static const QRegularExpression version(QStringLiteral("firmware (\\d+\\.\\d+\\.\\d+)"));
    const QRegularExpressionMatch match = version.match(target.label);
    return match.hasMatch() ? match.captured(1) : QString();
}

QString targetSummary(const DeviceCapacity &target)
{
    const QString product = targetProductName(target);
    const QString dot = QStringLiteral(" · ");
    if (!target.reported)
        return product + dot + QStringLiteral("built-in numbers");
    const QString version = targetFirmwareVersion(target);
    if (!version.isEmpty())
        return product + dot + QStringLiteral("firmware %1").arg(version);
    if (!target.label.isEmpty())
        return product + dot + target.label;
    return product;
}

} // namespace ct
