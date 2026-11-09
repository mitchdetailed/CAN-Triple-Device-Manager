#include "validation.h"

#include <algorithm>
#include <bitset>
#include <utility>

#include <QHash>
#include <QLocale>
#include <QSet>
#include <QtAlgorithms> // qPopulationCount

#include "config_report.h"
#include "configuration.h"
#include "device_mapper.h"
#include "frame_layout.h"
#include "lookup_table.h"
#include "obd_answers.h"
#include "plan_budget.h"

namespace ct {

namespace {

// A DIAGNOSTIC ANSWER's own checks (TxMode::OnRequest, a CAN Triple 2.0 from
// 2.1.0): the request and the answer's bytes, what an answer cannot have, and
// the request's addresses against the bus's received messages and its other
// answers.
template <typename Add>
void checkDiagAnswer(const Configuration &config, int busIdx, const CommsSection &s,
                     const QString &loc, Add &&add)
{
    const auto hex = [](quint32 id) { return QString::number(id, 16).toUpper(); };
    const auto bytesText = [](const QByteArray &b) {
        return QString::fromLatin1(b.toHex(' ')).toUpper();
    };
    const int reqLen = int(s.diagRequest.size());
    if (reqLen == 0)
        add(ValidationIssue::Error, loc,
            QStringLiteral("answers a diagnostic request, but the request's bytes are not given"));
    else if (reqLen > DIAG_REQUEST_MAX)
        add(ValidationIssue::Error, loc,
            QStringLiteral("answers a request of %1 bytes — a request is 1 to 7 bytes, a single "
                           "frame")
                .arg(reqLen));
    const int fixedMost = UDS_REQUEST_MAX - qBound(1, reqLen, DIAG_REQUEST_MAX);
    if (s.diagFixed.size() > fixedMost)
        add(ValidationIssue::Error, loc,
            QStringLiteral("its answer has %1 fixed bytes, more than the %2 a request of %3 "
                           "bytes leaves room for")
                .arg(s.diagFixed.size())
                .arg(fixedMost)
                .arg(qBound(1, reqLen, DIAG_REQUEST_MAX)));
    if (s.diagFixed.isEmpty() && s.messageLengthBytes == 0)
        add(ValidationIssue::Error, loc,
            QStringLiteral("answers with nothing: give it fixed bytes, a length for its "
                           "channels, or both"));
    if (s.compound)
        add(ValidationIssue::Error, loc,
            QStringLiteral("a diagnostic answer cannot be compound"));
    if (s.counterEnabled)
        add(ValidationIssue::Error, loc,
            QStringLiteral("a diagnostic answer has no alive counter: it goes only when asked"));
    if (s.isCrc8())
        add(ValidationIssue::Error, loc,
            QStringLiteral("a diagnostic answer carries no checksum: make it a Transmit Message"));
    if (s.diagPadByte < -1 || s.diagPadByte > 255)
        add(ValidationIssue::Error, loc,
            QStringLiteral("the padding byte must be 0x00 to 0xFF"));
    const quint32 width = s.extended ? 0x1FFFFFFFu : 0x7FFu;
    if (s.diagRequestAddress > width
        || (s.diagFunctional && s.diagFunctionalAddress > width))
        add(ValidationIssue::Error, loc,
            QStringLiteral("a request address is not a %1-bit identifier")
                .arg(s.extended ? 29 : 11));
    if (s.diagFunctional && s.diagFunctionalAddress == s.diagRequestAddress)
        add(ValidationIssue::Warning, loc,
            QStringLiteral("its functional address is its physical one, 0x%1")
                .arg(hex(s.diagRequestAddress)));
    if (s.baseAddress == s.diagRequestAddress
        || (s.diagFunctional && s.baseAddress == s.diagFunctionalAddress))
        add(ValidationIssue::Error, loc,
            QStringLiteral("answers on 0x%1, the identifier its request arrives on")
                .arg(hex(s.baseAddress)));
    // The request's addresses are the responder's on this bus: a received
    // message with the identifier would take their frames, or lose its own.
    for (const CommsSection &c : config.bus[busIdx].sections) {
        if (&c == &s || c.extended != s.extended)
            continue;
        const bool rx = c.isReceive() || c.isUds();
        const quint32 rid = c.isUds() ? c.udsResponseAddress : c.baseAddress;
        if (rx && (rid == s.diagRequestAddress || (s.diagFunctional && rid == s.diagFunctionalAddress)))
            add(ValidationIssue::Error, loc,
                QStringLiteral("its request address 0x%1 is also what CAN %2 '%3' receives: only "
                               "one of them would get the frames")
                    .arg(hex(rid))
                    .arg(busIdx + 1)
                    .arg(c.name));
        if (c.isDiagAnswer() && !s.diagRequest.isEmpty() && c.diagRequest == s.diagRequest
            && c.diagRequestAddress == s.diagRequestAddress)
            add(ValidationIssue::Warning, loc,
                QStringLiteral("answers %1 on 0x%2, as '%3' does: both answer it")
                    .arg(bytesText(s.diagRequest), hex(s.diagRequestAddress), c.name));
    }
    const int total = int(s.diagFixed.size()) + s.messageLengthBytes;
    if (total > 7)
        add(ValidationIssue::Info, loc,
            QStringLiteral("answers in %1 bytes, more than a frame holds: a first frame, then "
                           "the rest when the tester asks for it — one such answer at a time on "
                           "CAN %2")
                .arg(total)
                .arg(busIdx + 1));
}

} // namespace

QList<ValidationIssue> validateConfiguration(const Configuration &config)
{
    QList<ValidationIssue> issues;
    auto add = [&](ValidationIssue::Severity sev, const QString &loc, const QString &msg) {
        issues.append({sev, loc, msg});
    };

    // A message marked Hidden or Protect Communication gives up its detail only
    // to a viewer holding the password for THAT SECTION, given this session.
    // Configuration::isSectionRevealed() is the one answer every suppression
    // site here asks for, and it is asked PER SECTION rather than hoisted,
    // because it differs section by section. A marked section with no password
    // of its own gives up nothing to anybody: that predicate fails closed, since
    // no password for such a section exists to be held.
    //
    // READ ONLY IS NOT SUPPRESSED ANYWHERE BELOW, and that is deliberate rather
    // than an omission. isConcealed() is false for it, so its findings are
    // reported in full, its CAN ID is printed, and it may be NAMED as the owner
    // in a duplicate-ID clash. A Read Only message is visible by definition;
    // collapsing its findings would hide a fault the reader is entitled to see
    // and able to fix, and would tell them nothing they could not read off the
    // sections list anyway.

    // Per-section checks
    //
    // Whether the message that claimed an ID is concealed is remembered here
    // rather than looked up again when a clash is found: by then the only
    // handle on the earlier message is its name, and its name is precisely what
    // must not be printed when it turns out to be a protected one.
    struct IdOwner { QString name; bool concealed = false; bool uds = false; };
    QHash<QString, IdOwner> idUsers; // "bus|ext|id" -> the section that claimed it
    // Transmit CRC8 sections, counted ACROSS the buses: the device's CRC8 table
    // is one table of MAX_CRC8_MESSAGES rules, not one per bus, so a per-bus
    // count would pass three buses of 15 stamps each. Reported after the loop.
    int crc8Sections = 0;
    int crc8Records = 0; // the CRC8 table's records those take (long rules: one per 8 elements)
    for (int busIdx = 0; busIdx < 3; ++busIdx) {
        const BusConfig &bus = config.bus[busIdx];
        if (!bus.enabled) {
            for (const CommsSection &s : bus.sections)
                if (s.device != SectionDevice::Off) {
                    add(ValidationIssue::Warning, QStringLiteral("CAN %1").arg(busIdx + 1),
                        QStringLiteral("bus mode is Off — its messages stay inactive until "
                                       "Mode is set to CAN in Connections > Communications"));
                    break;
                }
        }
        // FD data phases above 2 Mbit/s are the CAN Triple 2.0's (its capacity
        // report states them): another unit cannot transmit them, because it
        // has no transmitter delay compensation, and cannot time 4 or 8 Mbit/s
        // exactly. An error rather than the old quiet fall-back to 2M, which
        // would run the bus at a rate the configuration does not say.
        if (bus.enabled && bus.isFd() && bus.dataRateKbps > 2000 && !config.capacity().fastData())
            add(ValidationIssue::Error, QStringLiteral("CAN %1").arg(busIdx + 1),
                QStringLiteral("a CAN FD data rate of %1 kbit/s needs a CAN Triple 2.0 (choose "
                               "one as the target, or connect one); other units run FD data "
                               "phases to 2 Mbit/s")
                    .arg(busRateLabel(bus.dataRateKbps)));
        // Vehicle sleep (a CAN Triple 2.0 from 2.1.0): the bus watched.
        if (bus.sleepIdleMs > 0) {
            if (!config.capacity().busSleep())
                add(ValidationIssue::Error, QStringLiteral("CAN %1").arg(busIdx + 1),
                    QStringLiteral("watched for vehicle sleep, which this configuration's target "
                                   "does not do (it needs a CAN Triple 2.0 on firmware 2.1.0 or "
                                   "later: File > Target Firmware…)"));
            else if (!bus.enabled)
                add(ValidationIssue::Warning, QStringLiteral("CAN %1").arg(busIdx + 1),
                    QStringLiteral("watched for vehicle sleep, but its mode is Off — a bus that "
                                   "is off watches nothing"));
        }
        // Almost every message-level finding names something a protected
        // message exists to withhold — its CAN ID, its frame length, a row's
        // start bit and width. Rather than sanitising each one (where the next
        // check added would simply forget), the whole section's findings are
        // produced normally and then collapsed into a single entry that says a
        // problem exists without saying what it is.
        const auto checkSection = [&](const CommsSection &s) {
            const QString loc = QStringLiteral("CAN %1 · %2").arg(busIdx + 1).arg(s.name);
            if (s.device == SectionDevice::Off)
                return;

            const quint32 maxId = s.extended ? 0x1FFFFFFFu : 0x7FFu;
            if (s.baseAddress > maxId)
                add(ValidationIssue::Error, loc,
                    QStringLiteral("CAN ID 0x%1 exceeds the %2 range")
                        .arg(QString::number(s.baseAddress, 16).toUpper(),
                             s.extended ? QStringLiteral("extended (29-bit)")
                                        : QStringLiteral("standard (11-bit)")));

            if (s.isRelay()) {
                // A relay is a whole-frame gateway rule, not a message: it has no
                // channels, length or timing. Check only its forwarding.
                if ((s.routeBusMask & 0x7 & ~(1 << busIdx)) == 0)
                    add(ValidationIssue::Error, loc,
                        QStringLiteral("message relay forwards to no bus — select at least one "
                                       "target bus"));
                if (s.routeBusMask & (1 << busIdx))
                    add(ValidationIssue::Warning, loc,
                        QStringLiteral("relay forward mask includes its own bus (ignored by "
                                       "the device)"));
                for (int t = 0; t < 3; ++t)
                    if ((s.routeBusMask & (1 << t)) && t != busIdx && !config.bus[t].enabled)
                        add(ValidationIssue::Warning, loc,
                            QStringLiteral("relays to CAN %1 whose mode is Off — forwarded "
                                           "frames would be dropped").arg(t + 1));
                if (s.relayBitmask == 0 && s.relayInvert)
                    add(ValidationIssue::Warning, loc,
                        QStringLiteral("bitmask 0 with Invert Result matches no frame — nothing "
                                       "is forwarded"));
                // From a CAN FD bus to a classic one, a long frame cannot go whole.
                if (bus.isFd())
                    for (int t = 0; t < 3; ++t)
                        if ((s.routeBusMask & (1 << t)) && t != busIdx && config.bus[t].enabled
                            && !config.bus[t].isFd())
                            add(ValidationIssue::Info, loc,
                                QStringLiteral("relays from a CAN FD bus to CAN %1, which runs "
                                               "classic: a frame of more than 8 bytes %2")
                                    .arg(t + 1)
                                    .arg(config.capacity().fdClassicDrop()
                                             ? QStringLiteral("is dropped there, and counted in "
                                                              "Device CAN%1 Tx Dropped")
                                                   .arg(t + 1)
                                             : QStringLiteral("goes as its first 8 bytes")));
                return; // skip all message/channel checks below
            }

            if (s.isUds()) {
                // What a UDS request needs of its target and its fields; the
                // response's identifier takes a receive slot on the bus like any
                // receive message's. The rows are checked below with the
                // response's length as the message's.
                if (!config.capacity().udsRequests())
                    add(ValidationIssue::Error, loc,
                        QStringLiteral("UDS requests need a CAN Triple 2.0 target with firmware "
                                       "2.0.4 or later (File > Target Firmware)"));
                if (s.udsRequest.isEmpty() || s.udsRequest.size() > UDS_REQUEST_MAX)
                    add(ValidationIssue::Error, loc,
                        QStringLiteral("the request must be 1 to 64 bytes, the service first "
                                       "(e.g. 22 F1 90)"));
                if (s.udsResponseAddress == s.baseAddress)
                    add(ValidationIssue::Error, loc,
                        QStringLiteral("the response ID must differ from the request ID"));
                if (s.extended ? s.udsResponseAddress > 0x1FFFFFFFu : s.udsResponseAddress > 0x7FFu)
                    add(ValidationIssue::Error, loc,
                        QStringLiteral("response ID 0x%1 exceeds the %2 range")
                            .arg(QString::number(s.udsResponseAddress, 16).toUpper(),
                                 s.extended ? QStringLiteral("29-bit") : QStringLiteral("11-bit")));
                if (s.messageLengthBytes < 1 || s.messageLengthBytes > UDS_RESPONSE_MAX)
                    add(ValidationIssue::Error, loc,
                        QStringLiteral("response length must be 1 to 4,095 bytes"));
                if (!s.udsAwaitResponse && !s.allRows().isEmpty())
                    add(ValidationIssue::Warning, loc,
                        QStringLiteral("no response is awaited, so its channels never decode"));
                if (s.udsStMin < 0 || s.udsStMin > 127)
                    add(ValidationIssue::Error, loc, QStringLiteral("STmin must be 0 to 127 ms"));
                if (!s.cyclic && s.transmitCondition.isEmpty())
                    add(ValidationIssue::Error, loc,
                        QStringLiteral("Triggered request with no User Condition selected"));
                // Its channels over the request's bytes (2.1.0): a target that
                // packs them, and each inside the request.
                if (!s.udsRequestRows.isEmpty() && !config.capacity().udsRequestChannels())
                    add(ValidationIssue::Error, loc,
                        QStringLiteral("carries channels in its request, which this "
                                       "configuration's target does not do (it needs a CAN "
                                       "Triple 2.0 on firmware 2.1.0 or later: File > Target "
                                       "Firmware…)"));
                for (const CommsChannelRow &row : s.udsRequestRows) {
                    ExtractionFields fields;
                    QString reason;
                    if (!computeExtraction(row, s.alignment, int(s.udsRequest.size()), &fields,
                                           &reason))
                        add(ValidationIssue::Error, loc + QStringLiteral(" · ") + row.channelName,
                            QStringLiteral("in the request: %1").arg(reason));
                }
                for (int i = 0; i < s.udsRequestRows.size(); ++i)
                    for (int j = i + 1; j < s.udsRequestRows.size(); ++j) {
                        const CommsChannelRow &a = s.udsRequestRows[i];
                        const CommsChannelRow &b = s.udsRequestRows[j];
                        bool overlap = false;
                        for (const int bit : rowBitPositions(a, s.alignment))
                            overlap = overlap || rowBitPositions(b, s.alignment).contains(bit);
                        if (overlap)
                            add(ValidationIssue::Error, loc,
                                QStringLiteral("the request's channels %1 and %2 overlap")
                                    .arg(a.channelName, b.channelName));
                    }
                // One ECU answers every request on one identifier, so UDS requests
                // may share a response ID among themselves (the unit's transport
                // tells the responses apart by the request in flight); a receive
                // message may not share it, since only the first message with an
                // identifier matches a frame.
                {
                    const QString key = QStringLiteral("%1|%2|%3")
                                            .arg(busIdx).arg(s.extended ? 1 : 0).arg(s.udsResponseAddress);
                    const auto owner = idUsers.constFind(key);
                    if (owner == idUsers.constEnd())
                        idUsers.insert(key, IdOwner{s.name, false, true});
                    else if (!owner->uds)
                        add(ValidationIssue::Error, loc,
                            QStringLiteral("response ID 0x%1 is already received on this bus (by %2) — "
                                           "only the first message would match")
                                .arg(QString::number(s.udsResponseAddress, 16).toUpper(), owner->name));
                }
            }

            if (s.isReceive()) {
                const QString key = QStringLiteral("%1|%2|%3")
                                        .arg(busIdx).arg(s.extended ? 1 : 0).arg(s.baseAddress);
                const auto owner = idUsers.constFind(key);
                if (owner == idUsers.constEnd()) {
                    idUsers.insert(
                        key, IdOwner{s.name, s.isConcealed(config.isSectionRevealed(s, busIdx))});
                } else if (owner->concealed) {
                    // The clash is still reported — a duplicate ID makes the
                    // configuration wrong and the user has to know that even
                    // when they may not be told why — but the message that got
                    // there first is not named and its CAN ID is not printed.
                    // Without that suppression this check is an oracle: add a
                    // message, watch for this error, and a protected
                    // configuration gives up its addressing one guess at a
                    // time, which is most of what protecting a protocol was
                    // supposed to stop.
                    add(ValidationIssue::Error, loc,
                        QStringLiteral("this CAN ID is already used by a withheld message on "
                                       "this bus, and only the first message would match — "
                                       "open that message in Connections > Communications "
                                       "with its password to see which, or ask whoever "
                                       "supplied this configuration"));
                } else {
                    add(ValidationIssue::Error, loc,
                        QStringLiteral("duplicate CAN ID 0x%1 on this bus (also used by %2) — "
                                       "only the first message would match")
                            .arg(QString::number(s.baseAddress, 16).toUpper(), owner->name));
                }
                // A received identifier's mask (2.1.0).
                if (s.rxMasked) {
                    const quint32 width = s.extended ? 0x1FFFFFFFu : 0x7FFu;
                    const quint32 freeBits = ~s.rxIdMask & width;
                    if (!config.capacity().rxIdMask())
                        add(ValidationIssue::Error, loc,
                            QStringLiteral("receives a range of identifiers under a mask, which this "
                                           "configuration's target does not do (it needs a CAN "
                                           "Triple 2.0 on firmware 2.1.0 or later: File > Target "
                                           "Firmware…)"));
                    if ((s.rxIdMask & width) == 0)
                        add(ValidationIssue::Warning, loc,
                            QStringLiteral("identifier mask 0 takes every %1 frame on this bus that "
                                           "no other receive message has")
                                .arg(s.extended ? QStringLiteral("extended") : QStringLiteral("standard")));
                    if (!s.rxIdChannel.isEmpty() && qPopulationCount(freeBits) > 24)
                        add(ValidationIssue::Warning, loc,
                            QStringLiteral("%1 identifier bits are free under the mask — past 24 the "
                                           "channel '%2' cannot hold them exactly")
                                .arg(qPopulationCount(freeBits))
                                .arg(s.rxIdChannel));
                    if ((s.baseAddress & freeBits) != 0)
                        add(ValidationIssue::Info, loc,
                            QStringLiteral("the identifier's bits outside the mask are not compared: "
                                           "0x%1 matches as 0x%2")
                                .arg(QString::number(s.baseAddress, 16).toUpper(),
                                     QString::number(s.baseAddress & s.rxIdMask & width, 16).toUpper()));
                }
            }

            static const QList<int> kFdLengths = {0, 1, 2, 3, 4, 5, 6, 7, 8,
                                                  12, 16, 20, 24, 32, 48, 64};
            if (s.fd) {
                if (!s.isUds() && !s.isDiagAnswer() && !kFdLengths.contains(s.messageLengthBytes))
                    add(ValidationIssue::Error, loc,
                        QStringLiteral("message length must be 0–8, 12, 16, 20, 24, 32, 48 or "
                                       "64 bytes (CAN FD)"));
                // isFd() is the device's own test: the firmware brings a bus up
                // in FD only when the data rate EXCEEDS the base rate, so a
                // hand-edited equal-or-below data rate runs classic no matter
                // what the field says. The dialog cannot build one — its FD
                // choices at or below the base rate are disabled.
                if (!bus.isFd())
                    add(ValidationIssue::Warning, loc,
                        bus.dataRateKbps > 0
                            ? QStringLiteral("CAN FD frame, but the bus's FD data rate (%1k) "
                                             "does not exceed its base rate (%2k) — the device "
                                             "runs this bus classic")
                                  .arg(busRateLabel(bus.dataRateKbps),
                                       busRateLabel(bus.rateKbps))
                            : QStringLiteral("CAN FD frame on a bus without an FD data rate "
                                             "(set one in CAN Bus Setup)"));
                // The bit rate switch, a transmit message's own: off only where
                // the target honours it. Anywhere else the device switches the
                // bit rate regardless, and a node that needs the whole frame at
                // the base rate would not get it.
                if (s.isTransmit() && !s.brs && !config.capacity().brsPerMessage())
                    add(ValidationIssue::Error, loc,
                        QStringLiteral("BRS is off, but the target firmware switches the bit "
                                       "rate on every CAN FD frame (a CAN Triple 2.0 with "
                                       "firmware 2.0.3 or later can send one without it)"));
            } else if (!s.isUds() && !s.isDiagAnswer()
                       && (s.messageLengthBytes < 0 || s.messageLengthBytes > 8)) {
                add(ValidationIssue::Error, loc,
                    QStringLiteral("message length must be 0–8 bytes (classic CAN — "
                                   "enable CAN FD for longer frames)"));
            }

            if (s.routeEnable) {
                if ((s.routeBusMask & 0x7) == 0)
                    add(ValidationIssue::Warning, loc,
                        QStringLiteral("routing enabled but no target bus selected"));
                if (s.routeBusMask & (1 << busIdx))
                    add(ValidationIssue::Warning, loc,
                        QStringLiteral("route mask includes the source bus (ignored by the device)"));
                for (int t = 0; t < 3; ++t)
                    if ((s.routeBusMask & (1 << t)) && t != busIdx && !config.bus[t].enabled)
                        add(ValidationIssue::Warning, loc,
                            QStringLiteral("routes to CAN %1 whose mode is Off — routed "
                                           "frames would be dropped").arg(t + 1));
                // A CAN FD frame routed to a classic bus cannot go whole.
                if (s.fd && bus.isFd())
                    for (int t = 0; t < 3; ++t)
                        if ((s.routeBusMask & (1 << t)) && t != busIdx && config.bus[t].enabled
                            && !config.bus[t].isFd())
                            add(ValidationIssue::Warning, loc,
                                QStringLiteral("routes CAN FD frames to CAN %1, which runs classic: "
                                               "a frame of more than 8 bytes %2")
                                    .arg(t + 1)
                                    .arg(config.capacity().fdClassicDrop()
                                             ? QStringLiteral("is dropped there, and counted in "
                                                              "Device CAN%1 Tx Dropped")
                                                   .arg(t + 1)
                                             : QStringLiteral("goes as its first 8 bytes, under "
                                                              "a length no classic node reads")));
            }

            // Row checks + overlap detection. Occupancy is a physical-bit
            // set: a contiguous big-endian mask is NOT contiguous in linear
            // numbering, so spans would over/under-report. rowBitPositions()
            // does the walk — shared with the section editor's frame layout
            // map, so what the user is shown and what is flagged here can
            // never drift apart. Sized for the largest CAN FD frame
            // (64 bytes = 512 bits).
            struct Occupancy { std::bitset<MAX_FRAME_BITS> bits; QString channel; };
            const auto occupancyOf = [&](const CommsChannelRow &row) {
                std::bitset<MAX_FRAME_BITS> bits;
                for (int pos : rowBitPositions(row, s.alignment))
                    bits.set(size_t(pos));
                return bits;
            };
            const auto checkRows = [&](const QList<CommsChannelRow> &rows, const QString &subLoc,
                                       QList<Occupancy> *collect) {
                for (const CommsChannelRow &row : rows) {
                    const QString rloc = subLoc.isEmpty()
                                             ? QStringLiteral("%1 · %2").arg(loc, row.channelName)
                                             : QStringLiteral("%1 · %2 · %3").arg(loc, subLoc, row.channelName);
                    if (row.channelName.isEmpty()) {
                        add(ValidationIssue::Error, rloc, QStringLiteral("no channel selected"));
                        continue;
                    }
                    ExtractionFields fields;
                    QString reason;
                    bool extractable =
                        computeExtraction(row, s.alignment, s.messageLengthBytes, &fields, &reason);
                    if (!extractable)
                        add(ValidationIssue::Error, rloc, reason);
                    if (row.dbcFactor == 0.0)
                        add(ValidationIssue::Warning, rloc,
                            QStringLiteral("bit resolution is zero — the channel is fixed at "
                                           "the offset"));
                    if (!row.clampToRange) {
                        // Two ways the roll-over box can be ticked on a row that
                        // will not honour it. Neither is reachable through the
                        // editor — it offers the box only on a transmit row, and
                        // the preview goes quiet on IEEE754 — but a .ct3 is
                        // hand-editable text and a Get can hand back a foreign
                        // configuration, so both are worth naming rather than
                        // letting the device quietly disagree with the file.
                        if (s.isReceive() || s.isUds())
                            add(ValidationIssue::Warning, rloc,
                                QStringLiteral("set to roll over, but this is a receive row — "
                                               "the device always clamps on receive and will "
                                               "ignore it"));
                        else if (row.dbcType == int(DbcType::IEEE754))
                            add(ValidationIssue::Warning, rloc,
                                QStringLiteral("set to roll over, but an IEEE754 field has no "
                                               "range to roll over; only the channel's own "
                                               "clamp is skipped"));
                    }
                    if (!config.catalog().findByName(row.channelName).isValid())
                        add(ValidationIssue::Warning, rloc,
                            QStringLiteral("channel is not in the catalogue (base resolution "
                                           "assumed 1)"));
                    if (extractable && collect)
                        collect->append({occupancyOf(row), row.channelName});
                }
            };
            // EVERY bit collision in this section — channel vs channel, channel
            // vs a compound identifier's selector, channel vs the CRC8 stamp —
            // comes from frame_layout.h, and so does the verdict on each. This
            // file used to compute all three itself and got the identifier one
            // wrong: it treated a row as a contiguous run of absolute bit
            // positions, which is true only under WordSwap alignment and not
            // under the default. See the header for what that cost.
            //
            // Reported once for the whole section rather than per frame variant,
            // because findLayoutClashes already walks the identifiers and knows
            // which rows really share a frame.
            const auto reportLayoutClashes = [&]() {
                for (const LayoutClash &clash : findLayoutClashes(s)) {
                    const QString cloc =
                        clash.identifierIndex >= 0
                            ? QStringLiteral("%1 — ID %2").arg(loc).arg(clash.identifierIndex + 1)
                            : loc;
                    add(clash.blocking ? ValidationIssue::Error : ValidationIssue::Warning, cloc,
                        clash.message());
                }
            };

            if (s.compound) {
                // Compound sections carry channels only inside identifiers — each
                // is a mutually-exclusive frame variant, so different identifiers
                // may legitimately reuse the same bits (overlap checked per one).
                if (!s.rows.isEmpty())
                    add(ValidationIssue::Warning, loc,
                        QStringLiteral("compound section has %1 channel(s) outside any "
                                       "identifier — they are ignored on Send; add them to "
                                       "an identifier").arg(s.rows.size()));
                for (int i = 0; i < s.identifiers.size(); ++i) {
                    const CompoundIdentifier &ident = s.identifiers[i];
                    if (!ident.configured && ident.rows.isEmpty())
                        continue; // unused slot
                    const QString iloc = QStringLiteral("%1 · ID %2").arg(loc).arg(i + 1);
                    if (ident.idMask == 0)
                        add(ValidationIssue::Warning, iloc,
                            QStringLiteral("identifier mask is 0 — this sub-message is "
                                           "skipped on Send (its channels are not sent to "
                                           "the device); set a non-zero mask"));
                    if (ident.byteOffset < 0 || ident.byteOffset >= s.messageLengthBytes)
                        add(ValidationIssue::Warning, iloc,
                            QStringLiteral("identifier offset %1 is outside the %2-byte message "
                                           "— the selector reads zero there")
                                .arg(ident.byteOffset).arg(s.messageLengthBytes));
                    else if (ident.idMask != 0
                             && ident.byteOffset + compoundSelectorBytes(0, ident.idMask)
                                    > s.messageLengthBytes)
                        add(ValidationIssue::Warning, iloc,
                            QStringLiteral("identifier mask %1 reaches byte %2, past the %3-byte "
                                           "message — the selector reads zero there")
                                .arg(compoundBytesText(ident.idMask,
                                                       compoundSelectorBytes(0, ident.idMask)))
                                .arg(ident.byteOffset + compoundSelectorBytes(0, ident.idMask) - 1)
                                .arg(s.messageLengthBytes));
                    // Wider than 2 bytes: whether the target compares it, as the
                    // mapper asks (checkSelectorWidth).
                    const SelectorWidthCheck width =
                        checkSelectorWidth(ident, config.capacity(), s.isTransmit());
                    if (!width.text.isEmpty())
                        add(width.error ? ValidationIssue::Error : ValidationIssue::Warning, iloc,
                            width.text);
                    QList<Occupancy> active;
                    checkRows(ident.rows, QStringLiteral("ID %1").arg(i + 1), &active);
                }
            } else {
                QList<Occupancy> occ;
                checkRows(s.rows, QString(), &occ);
            }
            reportLayoutClashes();

            if (s.isTransmit()) {
                if (s.transmitRateHz < 1 || s.transmitRateHz > 200)
                    add(ValidationIssue::Error, loc,
                        QStringLiteral("transmit rate must be 1–200 Hz"));
                // Sent by the device script alone (MSGTX_SCRIPT_ONLY): a target
                // that does not know the bit would send the message on its
                // period instead, so it is refused there, and its trigger is
                // not read.
                if (s.scriptSent && !config.capacity().scriptFrames())
                    add(ValidationIssue::Error, loc,
                        QStringLiteral("sent by the device script, which this configuration's "
                                       "target does not do (it needs a CAN Triple 2.0 on "
                                       "firmware 2.0.12 or later: File > Target Firmware…)"));
                // Triggered transmit. Errors, not warnings, in both directions:
                // a message set to speak only on a condition and given no usable
                // condition would otherwise map to one that transmits
                // continuously, which is the opposite of what was configured and
                // puts frames on a bus nobody asked for.
                using Mode = CommsSection::TxMode;
                // On Event reads the condition Triggered does: the same checks.
                const bool readsCondition =
                    s.txMode == Mode::OnEvent
                    || (s.txMode == Mode::Standard && !s.scriptSent && !s.cyclic);
                if (readsCondition) {
                    const QString what = s.txMode == Mode::OnEvent ? QStringLiteral("On Event")
                                                                    : QStringLiteral("Triggered");
                    if (s.transmitCondition.isEmpty()) {
                        add(ValidationIssue::Error, loc,
                            QStringLiteral("%1 transmission with no User Condition "
                                           "selected").arg(what));
                    } else {
                        bool found = false;
                        for (const ConditionRow &c : config.conditionRows) {
                            if (c.active
                                && c.outputChannel.compare(s.transmitCondition,
                                                           Qt::CaseInsensitive) == 0) {
                                found = true;
                                break;
                            }
                        }
                        if (!found)
                            add(ValidationIssue::Error, loc,
                                QStringLiteral("transmit condition '%1' is not the output of "
                                               "any active User Condition")
                                    .arg(s.transmitCondition));
                    }
                } else if (!s.transmitCondition.isEmpty() && s.txMode == Mode::Standard) {
                    // Harmless — the mapper ignores the field on a Cyclic
                    // message — but worth saying, because it is still on
                    // screen and reads as if it were doing something.
                    add(ValidationIssue::Info, loc,
                        QStringLiteral("transmission is Cyclic, so the transmit condition is "
                                       "not used"));
                }
                // THE GATEWAY'S FUNCTIONS (a CAN Triple 2.0 from 2.1.0): how the
                // message is sent beyond Cyclic and Triggered, and its counter.
                const QString needs21 = QStringLiteral(
                    "this configuration's target does not do (it needs a CAN Triple 2.0 on "
                    "firmware 2.1.0 or later: File > Target Firmware…)");
                const QString how = s.txMode == Mode::OnChange    ? QStringLiteral("on a change")
                                    : s.txMode == Mode::OnEvent   ? QStringLiteral("on an event")
                                    : s.txMode == Mode::OnRequest ? QStringLiteral("on request")
                                                                  : QStringLiteral("on receipt");
                if (s.txMode == Mode::OnRequest ? !config.capacity().diagResponder()
                                                : (s.txMode != Mode::Standard
                                                   && !config.capacity().txModes()))
                    add(ValidationIssue::Error, loc,
                        s.txMode == Mode::OnRequest
                            ? QStringLiteral("answers a diagnostic request, which %1").arg(needs21)
                            : QStringLiteral("sent %1, which %2").arg(how, needs21));
                if (s.txMode != Mode::Standard && s.scriptSent)
                    add(ValidationIssue::Info, loc,
                        QStringLiteral("sent %1, so Device Script does not apply").arg(how));
                if (s.txMode == Mode::OnRequest)
                    checkDiagAnswer(config, busIdx, s, loc, add);
                if (s.txMode == Mode::OnReceipt) {
                    // The received message it forwards: a receive message of
                    // this configuration, by bus and name.
                    const CommsSection *source = nullptr;
                    if (s.txSourceBus >= 1 && s.txSourceBus <= 3)
                        for (const CommsSection &c : config.bus[s.txSourceBus - 1].sections)
                            if (c.name.trimmed().compare(s.txSourceMessage.trimmed(),
                                                         Qt::CaseInsensitive) == 0) {
                                source = &c;
                                break;
                            }
                    if (s.txSourceMessage.trimmed().isEmpty())
                        add(ValidationIssue::Error, loc,
                            QStringLiteral("sent on receipt with no received message selected"));
                    else if (!source)
                        add(ValidationIssue::Error, loc,
                            QStringLiteral("sent on receipt of CAN %1 '%2', which is no message of "
                                           "this configuration")
                                .arg(s.txSourceBus)
                                .arg(s.txSourceMessage));
                    else if (!source->isReceive())
                        add(ValidationIssue::Error, loc,
                            QStringLiteral("sent on receipt of CAN %1 '%2', which is not a receive "
                                           "message — only a received frame is forwarded")
                                .arg(s.txSourceBus)
                                .arg(s.txSourceMessage));
                    else {
                        if (!config.bus[s.txSourceBus - 1].enabled)
                            add(ValidationIssue::Warning, loc,
                                QStringLiteral("forwards CAN %1 '%2', whose bus mode is Off — "
                                               "nothing arrives to forward")
                                    .arg(s.txSourceBus)
                                    .arg(s.txSourceMessage));
                        // A received frame longer than 8 bytes, its length kept,
                        // onto a classic bus.
                        const bool longSource = source->fd && config.bus[s.txSourceBus - 1].isFd();
                        if (s.txKeepLength && longSource && !bus.isFd())
                            add(ValidationIssue::Warning, loc,
                                QStringLiteral("keeps the received length, but CAN %1 runs "
                                               "classic: a frame of more than 8 bytes %2")
                                    .arg(busIdx + 1)
                                    .arg(config.capacity().fdClassicDrop()
                                             ? QStringLiteral("is dropped and counted in Device "
                                                              "CAN%1 Tx Dropped")
                                                   .arg(busIdx + 1)
                                             : QStringLiteral("goes as its first 8 bytes")));
                        if (!s.txKeepLength && s.messageLengthBytes > source->messageLengthBytes)
                            add(ValidationIssue::Info, loc,
                                QStringLiteral("%1 bytes, longer than the %2 '%3' receives — the "
                                               "bytes past the received frame are 0 unless a "
                                               "channel fills them")
                                    .arg(s.messageLengthBytes)
                                    .arg(source->messageLengthBytes)
                                    .arg(s.txSourceMessage));
                    }
                }
                if (s.counterEnabled) {
                    if (!config.capacity().aliveCounters())
                        add(ValidationIssue::Error, loc,
                            QStringLiteral("has an alive counter, which %1").arg(needs21));
                    const int bits = s.counterBits;
                    if (bits < 1 || bits > MSGOPT_COUNTER_BITS_MAX) {
                        add(ValidationIssue::Error, loc,
                            QStringLiteral("an alive counter is 1 to 16 bits, not %1").arg(bits));
                    } else {
                        const QList<int> where = counterBitPositions(s);
                        const bool inside =
                            where.size() == bits
                            && std::all_of(where.cbegin(), where.cend(), [&](int pos) {
                                   return pos < s.messageLengthBytes * 8;
                               });
                        if (!inside)
                            add(ValidationIssue::Error, loc,
                                QStringLiteral("the alive counter at start bit %1 runs off the end "
                                               "of the %2-byte message")
                                    .arg(s.counterStartBit)
                                    .arg(s.messageLengthBytes));
                        const int top = (1 << bits) - 1;
                        if (s.counterMax >= s.counterMin && s.counterMax > top)
                            add(ValidationIssue::Warning, loc,
                                QStringLiteral("the alive counter's maximum %1 is past what %2 bits "
                                               "hold: it counts to %3")
                                    .arg(s.counterMax)
                                    .arg(bits)
                                    .arg(top));
                        if (s.counterMin > top)
                            add(ValidationIssue::Warning, loc,
                                QStringLiteral("the alive counter's minimum %1 is past what %2 bits "
                                               "hold")
                                    .arg(s.counterMin)
                                    .arg(bits));
                        if (s.counterMin == s.counterMax)
                            add(ValidationIssue::Info, loc,
                                QStringLiteral("the alive counter runs %1..%1 — one value, so it "
                                               "never changes")
                                    .arg(s.counterMin));
                    }
                }
                if (s.compound) {
                    bool anyIdentRows = false;
                    for (const CompoundIdentifier &ident : s.identifiers)
                        if (!ident.rows.isEmpty()) {
                            anyIdentRows = true;
                            break;
                        }
                    if (!anyIdentRows) {
                        // Still worth saying, but it no longer means one blank
                        // frame: every CONFIGURED identifier now emits its own
                        // variant, carrying its selector over a zeroed payload.
                        // That is a legitimate configuration — a request or ping
                        // frame is exactly this — so the warning says what will
                        // go out rather than implying a mistake.
                        int declared = 0;
                        for (const CompoundIdentifier &ident : s.identifiers)
                            if (ident.configured && ident.idMask != 0)
                                ++declared;
                        if (declared > 0)
                            add(ValidationIssue::Info, loc,
                                QStringLiteral("no identifier has channels — each period the "
                                               "device sends %1 frame(s) carrying only their "
                                               "selectors, over an all-zero payload")
                                    .arg(declared));
                        else
                            add(ValidationIssue::Warning, loc,
                                QStringLiteral("compound transmit message has no identifier "
                                               "channels and no usable identifier — the device "
                                               "transmits an empty (all-zero) frame each "
                                               "period"));
                    }

                    // Two identifiers that select the same value ARE one
                    // variant, and the device says so by sending one frame
                    // where the author expected several. Nothing downstream can
                    // separate them either: the engine collects DISTINCT
                    // (byte, masked id, mask) triples, and a receiver reading
                    // the selector out of the frame has exactly the same
                    // problem. Compared on the MASKED value, because that is
                    // what both the gate and the wire actually carry.
                    for (int i = 0; i < s.identifiers.size(); ++i) {
                        const CompoundIdentifier &a = s.identifiers[i];
                        if (!a.configured || a.rows.isEmpty())
                            continue;
                        for (int j = i + 1; j < s.identifiers.size(); ++j) {
                            const CompoundIdentifier &b = s.identifiers[j];
                            if (!b.configured || b.rows.isEmpty())
                                continue;
                            if (a.byteOffset != b.byteOffset || a.idMask != b.idMask)
                                continue;
                            if ((a.id & a.idMask) != (b.id & b.idMask))
                                continue;
                            add(ValidationIssue::Error, loc,
                                QStringLiteral("compound identifiers %1 and %2 both select "
                                               "%3 — the device treats them as ONE variant "
                                               "and sends a single frame, not one per "
                                               "identifier")
                                    .arg(i + 1)
                                    .arg(j + 1)
                                    .arg(compoundBytesText(
                                        a.id & a.idMask, compoundSelectorBytes(a.id, a.idMask))));
                        }
                    }

                    // The channel-vs-selector check used to live here, computed
                    // by hand and computed WRONGLY (a contiguous span, ignoring
                    // alignment and the IEEE754 32-bit override). It is now part
                    // of reportLayoutClashes() above, on the device's own bit
                    // walk, and it applies to RECEIVE sections too — the selector
                    // is stamped over the channel on the way out and read back
                    // over it on the way in, and a receive row under it decodes
                    // the identifier value rather than its own either way.
                }
            }
            if (s.isCrc8()) {
                ++crc8Sections;
                const bool dataIdList =
                    config.capacity().crc8Algorithms()
                    && std::any_of(s.crcElements.cbegin(), s.crcElements.cend(),
                                   [](const CommsSection::CrcElement &el) {
                                       return el.type == CommsSection::CrcElement::DataId;
                                   });
                crc8Records += (config.capacity().crc8LongRules()
                                    ? qMax(1, (int(s.crcElements.size()) + CRC8_V2_RECORD_ELEMENTS - 1)
                                                  / CRC8_V2_RECORD_ELEMENTS)
                                    : 1)
                               + (dataIdList ? 1 : 0); // a Data ID list is a record of its own
                // THE CHECKSUM RULE (a CAN Triple 2.0 from 2.1.0): beside a CRC-8 at
                // a byte, a CRC-16, a SUM or an XOR, of any width and place.
                {
                    const bool beyondCrc8 = s.crcAlgorithm != CHKALGO_CRC || s.crcWidth != 8
                                            || s.crcBitOffset != 0 || s.crcNegate || s.crcNibbles;
                    if (beyondCrc8 && !config.capacity().crc8Algorithms())
                        add(ValidationIssue::Error, loc,
                            QStringLiteral("a checksum other than a CRC-8 at a byte (a CRC-16, a "
                                           "SUM or an XOR, another width or place) needs a CAN "
                                           "Triple 2.0 on firmware 2.1.0 or later (File > Target "
                                           "Firmware…)"));
                    const bool crc = s.crcAlgorithm == CHKALGO_CRC;
                    if (crc && s.crcWidth != 8 && s.crcWidth != 16)
                        add(ValidationIssue::Error, loc,
                            QStringLiteral("a CRC is 8 or 16 bits, not %1").arg(s.crcWidth));
                    if (!crc && (s.crcWidth < 4 || s.crcWidth > 16))
                        add(ValidationIssue::Error, loc,
                            QStringLiteral("a %1 is 4 to 16 bits, not %2")
                                .arg(s.crcAlgorithm == CHKALGO_SUM ? QStringLiteral("SUM")
                                                                   : QStringLiteral("XOR"))
                                .arg(s.crcWidth));
                    const int width = crc ? (s.crcWidth > 8 ? 16 : 8) : qBound(4, s.crcWidth, 16);
                    const int top = width >= 16 ? 0xFFFF : (1 << width) - 1;
                    const auto tooWide = [&](int v, const QString &what) {
                        if (v > top)
                            add(ValidationIssue::Error, loc,
                                QStringLiteral("the %1 0x%2 is wider than the %3-bit checksum")
                                    .arg(what, QString::number(v, 16).toUpper())
                                    .arg(width));
                    };
                    if (crc)
                        tooWide(s.crcPolynomial, QStringLiteral("polynomial"));
                    tooWide(s.crcInitValue, crc ? QStringLiteral("seed") : QStringLiteral("start value"));
                    tooWide(s.crcFinalXor, QStringLiteral("final XOR"));
                    if (crc && (s.crcNibbles || s.crcNegate))
                        add(ValidationIssue::Warning, loc,
                            QStringLiteral("nibbles and negation are a SUM's or an XOR's: a CRC "
                                           "ignores them"));
                    if (!crc && (s.crcRefIn || s.crcRefOut))
                        add(ValidationIssue::Warning, loc,
                            QStringLiteral("reflection is a CRC's: a SUM or an XOR ignores it"));
                    const QList<int> where = checksumBitPositions(s);
                    if (where.size() != width
                        || std::any_of(where.cbegin(), where.cend(),
                                       [&](int pos) { return pos >= s.messageLengthBytes * 8; }))
                        add(ValidationIssue::Error, loc,
                            QStringLiteral("the %1-bit checksum at byte %2 bit %3 runs off the end "
                                           "of the %4-byte message")
                                .arg(width)
                                .arg(s.crcByteLocation)
                                .arg(s.crcBitOffset)
                                .arg(s.messageLengthBytes));
                    for (int e = 0; e < s.crcElements.size(); ++e) {
                        const CommsSection::CrcElement &el = s.crcElements[e];
                        if (el.type != CommsSection::CrcElement::Length
                            && el.type != CommsSection::CrcElement::DataId)
                            continue;
                        if (!config.capacity().crc8Algorithms())
                            add(ValidationIssue::Error, loc,
                                QStringLiteral("CRC element %1 feeds the frame's %2, which needs a "
                                               "CAN Triple 2.0 on firmware 2.1.0 or later")
                                    .arg(e + 1)
                                    .arg(el.type == CommsSection::CrcElement::Length
                                             ? QStringLiteral("length")
                                             : QStringLiteral("Data ID")));
                        else if (el.type == CommsSection::CrcElement::DataId
                                 && el.value >= s.messageLengthBytes)
                            add(ValidationIssue::Warning, loc,
                                QStringLiteral("CRC element %1 reads its counter from frame byte "
                                               "%2, past the %3-byte message — it always picks "
                                               "the first Data ID")
                                    .arg(e + 1)
                                    .arg(el.value)
                                    .arg(s.messageLengthBytes));
                    }
                    if (dataIdList && s.crcDataIds.size() != CRC8_DATAID_COUNT)
                        add(ValidationIssue::Warning, loc,
                            QStringLiteral("the Data ID list has %1 of its 16 IDs — the rest are 0")
                                .arg(s.crcDataIds.size()));
                }
                // The recipe's own coherence. These sit inside checkSection on
                // purpose: a concealed section's CRC findings collapse with the
                // rest of its detail, since a byte location or an element index
                // is exactly the kind of protocol fact concealment withholds.
                if (s.crcChannel.isEmpty())
                    add(ValidationIssue::Error, loc,
                        QStringLiteral("no CRC channel selected — the checksum has no channel "
                                       "to publish to"));
                if (s.crcByteLocation < 0 || s.crcByteLocation >= s.messageLengthBytes)
                    add(ValidationIssue::Error, loc,
                        QStringLiteral("CRC byte location %1 is outside the %2-byte message — "
                                       "the stamp has no byte to land in")
                            .arg(s.crcByteLocation).arg(s.messageLengthBytes));
                // The CAN Triple 2.0's CRC8 (its capacity report states it): byte
                // positions past 7, the whole identifier and runs of frame bytes.
                // A firmware without them stamps a different checksum — an
                // element it does not know feeds nothing — so each is an error on
                // any other target, and the mapper refuses the same recipe.
                const DeviceCapacity &crcTarget = config.capacity();
                const QString needs20 = QStringLiteral(
                    "needs a CAN Triple 2.0 (choose one as the target, or connect one)");
                if (s.crcByteLocation > crcTarget.crc8MaxByte())
                    add(ValidationIssue::Error, loc,
                        QStringLiteral("CRC byte location %1 is past Byte %2 — %3")
                            .arg(s.crcByteLocation)
                            .arg(crcTarget.crc8MaxByte())
                            .arg(needs20));
                // Channel-vs-CRC-byte moved to reportLayoutClashes() above, and
                // it is an ERROR there rather than the Warning it was here. The
                // old rationale — "not an error the way two rows overlapping is,
                // the section still maps" — judged it by whether the mapper
                // survived, which is the wrong question: the section maps and
                // then transmits a channel the stamp has already overwritten, so
                // what ships is a frame that does not carry what it claims.
                // An element-less recipe maps and runs — the engine stamps the
                // constant init/final-XOR value — but a checksum that checks
                // nothing is far more often a recipe someone stopped halfway
                // through, so it is worth a warning that names what the device
                // will actually do.
                if (s.crcElements.isEmpty())
                    add(ValidationIssue::Warning, loc,
                        QStringLiteral("element count is 0 — nothing feeds the checksum, so "
                                       "the stamp is the constant init/final-XOR value in "
                                       "every frame"));
                // How many elements a rule takes: 15 in the one record a rule is
                // on a CAN Triple, up to 70 on a CAN Triple 2.0 whose rules run
                // on into more records (store v22, long rules). The mapper
                // refuses the same recipe; a build before long rules cut it.
                if (s.crcElements.size() > crcTarget.crc8MaxElements())
                    add(ValidationIssue::Error, loc,
                        crcTarget.crc8LongRules()
                            ? QStringLiteral("%1 CRC elements — a rule takes at most %2")
                                  .arg(s.crcElements.size())
                                  .arg(crcTarget.crc8MaxElements())
                            : QStringLiteral("%1 CRC elements — more than %2 %3")
                                  .arg(s.crcElements.size())
                                  .arg(crcTarget.crc8MaxElements())
                                  .arg(needs20));
                // Element sanity. Both are warnings, not errors: the firmware
                // computes exactly what the recipe says, and some protocols
                // genuinely feed the pre-stamp byte — but each is far more
                // often a mis-typed index than a choice, so it is said out loud.
                for (int e = 0; e < s.crcElements.size(); ++e) {
                    const CommsSection::CrcElement &el = s.crcElements[e];
                    if (el.type == CommsSection::CrcElement::IdAll) {
                        if (!crcTarget.crc8WholeId())
                            add(ValidationIssue::Error, loc,
                                QStringLiteral("CRC element %1 feeds the whole identifier — %2")
                                    .arg(e + 1)
                                    .arg(needs20));
                        continue;
                    }
                    if (el.type == CommsSection::CrcElement::DataRun) {
                        if (!crcTarget.crc8DataRuns()) {
                            add(ValidationIssue::Error, loc,
                                QStringLiteral("CRC element %1 is a run of frame bytes — %2")
                                    .arg(e + 1)
                                    .arg(needs20));
                            continue;
                        }
                        const int top = qMax(el.value, el.last);
                        if (top >= s.messageLengthBytes)
                            add(ValidationIssue::Warning, loc,
                                QStringLiteral("CRC element %1 runs to frame byte %2, past the "
                                               "%3-byte message — the bytes past its end feed 0 "
                                               "into the checksum")
                                    .arg(e + 1)
                                    .arg(top)
                                    .arg(s.messageLengthBytes));
                        if (el.value == el.last && el.value == s.crcByteLocation)
                            add(ValidationIssue::Warning, loc,
                                QStringLiteral("CRC element %1 is a run of only the CRC's own "
                                               "byte, which a run leaves out — it feeds nothing")
                                    .arg(e + 1));
                        continue;
                    }
                    if (el.type != CommsSection::CrcElement::Data)
                        continue;
                    if (el.value > crcTarget.crc8MaxByte())
                        add(ValidationIssue::Error, loc,
                            QStringLiteral("CRC element %1 reads frame byte %2, past Byte %3 — %4")
                                .arg(e + 1)
                                .arg(el.value)
                                .arg(crcTarget.crc8MaxByte())
                                .arg(needs20));
                    else if (el.value >= s.messageLengthBytes)
                        add(ValidationIssue::Warning, loc,
                            QStringLiteral("CRC element %1 reads frame byte %2, past the "
                                           "%3-byte message — it feeds 0 into the checksum")
                                .arg(e + 1).arg(el.value).arg(s.messageLengthBytes));
                    else if (el.value == s.crcByteLocation)
                        add(ValidationIssue::Warning, loc,
                            QStringLiteral("CRC element %1 reads frame byte %2, the CRC's own "
                                           "byte — the stamp runs last, so this feeds the "
                                           "pre-stamp value, not the checksum")
                                .arg(e + 1).arg(el.value));
                }
            }
            if (s.allRows().isEmpty())
                add(ValidationIssue::Warning, loc, QStringLiteral("message has no channels"));

            // v16: A MARKING MUST NAME ONE OF THE FOUR MESSAGE PASSWORDS.
            //
            // The wire carries a slot NUMBER, so a key that is not one of the
            // four has nothing to travel as: mapToDevice writes slot 0, which is
            // the honest value and also means the message arrives on the unit
            // with no password at all. Caught here so it is a Check Channels
            // finding about the row rather than something discovered after a
            // Send and a Get, when the marking has already come home unguarded.
            //
            // The section editor cannot create this state — it only accepts a
            // password that matches a slot — but a document can arrive in it from
            // a hand-edited file or a template.
            if (s.protection != CommsProtection::None && s.device != SectionDevice::Off) {
                if (s.messageKey == kNoAccessKey) {
                    add(ValidationIssue::Error, loc,
                        QStringLiteral("marked %1 but has no Message Password")
                            .arg(commsProtectionToken(s.protection)));
                } else if (config.commsPasswordSlotFor(s.messageKey) == 0) {
                    add(ValidationIssue::Error, loc,
                        QStringLiteral("marked %1 with a Message Password that is not one of "
                                       "the four set in Communications Setup — it cannot be "
                                       "sent to a device")
                            .arg(commsProtectionToken(s.protection)));
                }
            }
        };

        for (const CommsSection &s : bus.sections) {
            const int firstIssue = issues.size();
            checkSection(s);
            // Per section: one unlocked with its own password this session
            // reports in full while its neighbours stay collapsed. Read Only
            // never reaches the collapse at all.
            if (!s.isConcealed(config.isSectionRevealed(s, busIdx)) || issues.size() == firstIssue)
                continue;

            // Collapse to one entry. The SEVERITY is kept — a withheld message
            // with an Error still blocks Send, because a customer must know the
            // configuration cannot be used even when they cannot be told why.
            // Only the detail goes.
            ValidationIssue::Severity worst = ValidationIssue::Info;
            for (int i = firstIssue; i < issues.size(); ++i)
                if (issues[i].severity < worst) // Error < Warning < Info
                    worst = issues[i].severity;
            const int count = issues.size() - firstIssue;
            issues.erase(issues.begin() + firstIssue, issues.end());
            add(worst, QStringLiteral("CAN %1 · %2").arg(busIdx + 1).arg(s.name),
                QStringLiteral("this message reports %1 problem(s), and it is withheld — open "
                               "it in Connections > Communications with its password to see "
                               "them, or ask whoever supplied this configuration").arg(count));
        }
    }

    // One device table for every bus's stamps — see the counter's declaration.
    // Named the way the preserved-values overflow is: the total, the limit, and
    // how many to take back, because "over capacity" without a number sends the
    // user counting sections by hand.
    const int maxCrc8 = config.capacity().limitOf(DeviceTable::Crc8);
    // Records where a rule may take more than one (long rules): the table
    // counts them, and long recipes fill it faster than messages do.
    if (config.capacity().crc8LongRules()) {
        if (crc8Records > maxCrc8)
            add(ValidationIssue::Error, QStringLiteral("Transmit CRC8"),
                QStringLiteral("the CRC8 rules take %1 records (one per 8 elements), but the "
                               "device holds at most %2 — shorten or remove some of them")
                    .arg(crc8Records)
                    .arg(maxCrc8));
    } else if (crc8Sections > maxCrc8)
        add(ValidationIssue::Error, QStringLiteral("Transmit CRC8"),
            QStringLiteral("%1 messages stamp a CRC8, but the device runs at most %2 CRC8 "
                           "rules across all buses — remove the checksum from %3 of them")
                .arg(crc8Sections).arg(maxCrc8)
                .arg(crc8Sections - maxCrc8));

    // ---------------------------------------------------------------------
    // The one channel-level conflict that matters: two things WRITING the same
    // channel. The device has a single slot per channel, so two writers
    // overwrite each other and the value everything else reads depends on
    // evaluation order.
    //
    // Nothing below counts a REFERENCE. Transmitting a channel, feeding it to
    // math / a condition / a counter / a timer / an integrator / a table axis
    // all READ the slot and leave it exactly as they found it, so any number of
    // sites may reference the same channel and no combination of readers is a
    // conflict. Only the write side is collected here.
    QHash<QString, QStringList> writers;
    QHash<QString, QString> writerDisplay; // lower-cased key -> name as the user typed it
    const auto addWriter = [&](const QString &name, const QString &where) {
        if (name.isEmpty())
            return;
        const QString k = name.toLower();
        writers[k].append(where);
        if (!writerDisplay.contains(k))
            writerDisplay.insert(k, name);
    };
    for (int busIdx = 0; busIdx < 3; ++busIdx)
        for (const CommsSection &s : config.bus[busIdx].sections)
            if ((s.isReceive() || s.isUds()) && s.device != SectionDevice::Off) {
                // Count each channel at most once per section — a compound
                // section may legitimately define the same channel in several
                // identifiers (one per multiplexor value).
                QSet<QString> seen;
                for (const QString &n : s.channelNames()) {
                    const QString k = n.toLower();
                    if (seen.contains(k))
                        continue;
                    seen.insert(k);
                    addWriter(n, QStringLiteral("CAN %1 · %2").arg(busIdx + 1).arg(s.name));
                }
            }
    // The firmware writes its own channels. Registering them as writers is what
    // turns "a math row also writes Device OnTime" into the two-writers warning
    // it deserves — the device wins that race every tick, so the row would
    // appear to do nothing.
    for (const Channel &c : ChannelCatalog::deviceChannels())
        addWriter(c.name, QStringLiteral("the device"));
    // A UDS request's result channel is device-written: the transport tells it
    // how each request ended, so a calculation also writing it earns the
    // shared-slot warning like a receive row's channel.
    for (int busIdx = 0; busIdx < 3; ++busIdx)
        for (const CommsSection &s : config.bus[busIdx].sections)
            if (s.isUds() && !s.udsResultChannel.isEmpty())
                addWriter(s.udsResultChannel,
                          QStringLiteral("CAN %1 · %2 result").arg(busIdx + 1).arg(s.name));
    // The CRC channel is device-written too: the transmit composer publishes
    // every stamped frame's checksum into its slot. Collected exactly like a
    // receive row's channel so a calculation also writing the name earns the
    // shared-slot warning — the composer re-stamps on every transmit, so the
    // calculation's value would never be seen.
    for (int busIdx = 0; busIdx < 3; ++busIdx)
        for (const CommsSection &s : config.bus[busIdx].sections)
            if (s.isCrc8())
                addWriter(s.crcChannel,
                          QStringLiteral("CAN %1 · %2 (CRC)").arg(busIdx + 1).arg(s.name));
    // So are an alive counter's channel and a masked receive's identifier
    // channel (2.1.0): the unit tells each its value.
    for (int busIdx = 0; busIdx < 3; ++busIdx)
        for (const CommsSection &s : config.bus[busIdx].sections) {
            if (s.isTransmit() && s.counterEnabled)
                addWriter(s.counterChannel,
                          QStringLiteral("CAN %1 · %2 (alive counter)").arg(busIdx + 1).arg(s.name));
            if (s.isReceive() && s.rxMasked)
                addWriter(s.rxIdChannel,
                          QStringLiteral("CAN %1 · %2 (identifier)").arg(busIdx + 1).arg(s.name));
            if (s.isDiagAnswer() && !s.diagCountChannel.isEmpty())
                addWriter(s.diagCountChannel,
                          QStringLiteral("CAN %1 · %2 (answers)").arg(busIdx + 1).arg(s.name));
        }
    for (int i = 0; i < config.mathRows.size(); ++i)
        if (config.mathRows[i].active)
            addWriter(config.mathRows[i].destChannel, QStringLiteral("Math %1").arg(i + 1));
    for (int i = 0; i < config.conditionRows.size(); ++i)
        if (config.conditionRows[i].active)
            addWriter(config.conditionRows[i].outputChannel,
                      QStringLiteral("User Condition %1").arg(i + 1));
    for (int i = 0; i < config.counterRows.size(); ++i)
        if (config.counterRows[i].active)
            addWriter(config.counterRows[i].outputChannel,
                      QStringLiteral("Counter %1").arg(i + 1));
    for (int i = 0; i < config.timerRows.size(); ++i)
        if (config.timerRows[i].active)
            addWriter(config.timerRows[i].outputChannel, QStringLiteral("Timer %1").arg(i + 1));
    for (int i = 0; i < config.integratorRows.size(); ++i)
        if (config.integratorRows[i].active)
            addWriter(config.integratorRows[i].outputChannel,
                      QStringLiteral("Integrator %1").arg(i + 1));
    for (int i = 0; i < config.pidRows.size(); ++i)
        if (config.pidRows[i].active)
            addWriter(config.pidRows[i].outputChannel,
                      QStringLiteral("PID Controller %1").arg(i + 1));
    for (int i = 0; i < config.constantRows.size(); ++i)
        if (config.constantRows[i].active)
            addWriter(config.constantRows[i].name, QStringLiteral("Constant %1").arg(i + 1));
    // Tables write their output channel too. Skipped when they generate nothing
    // on the device, matching generatedChannelNames() and the mapper: an
    // inactive table, or one with no sites.
    for (int i = 0; i < config.tables.size(); ++i) {
        const LookupTable &t = config.tables[i];
        if (t.active && t.xCount() > 0 && t.yCount() > 0)
            addWriter(t.outputChannel, QStringLiteral("Table %1").arg(i + 1));
    }
    // Sorted, so two runs of the same document report in the same order rather
    // than in QHash bucket order.
    QStringList writtenKeys = writers.keys();
    writtenKeys.sort();
    for (const QString &k : std::as_const(writtenKeys)) {
        const QStringList &where = writers.value(k);
        if (where.size() > 1)
            add(ValidationIssue::Warning, where.first(),
                QStringLiteral("channel '%1' is written by %2 things at once (%3) — they share "
                               "one slot on the device and overwrite each other, so whichever "
                               "runs last wins")
                    .arg(writerDisplay.value(k, k))
                    .arg(where.size())
                    .arg(where.join(QStringLiteral(", "))));
    }

    // ---------------------------------------------------------------------
    // Reference checks. Referencing a channel reads its value; it never writes
    // it, so ANY channel may be referenced anywhere and doing so is never an
    // error. The one thing worth saying is that a channel nothing writes reads
    // its default value forever — Info, so it neither blocks Send nor competes
    // with the write conflict above, which is the warning that matters.
    const QSet<QString> generated = [&] {
        QSet<QString> set;
        // generatedChannelNames() includes the CRC publish channels: the
        // checksum's producer is the DEVICE, but the model lists it the way it
        // lists device channels, so every consumer — this set, the pickers,
        // the Lua listing — agrees that a row reading one is not reading a
        // default. No local re-walk here; there used to be one, and two lists
        // that must agree is how they stop agreeing.
        for (const QString &n : config.generatedChannelNames())
            set.insert(n.toLower());
        return set;
    }();
    const auto noteReference = [&](const QString &name, const QString &loc,
                                   const QString &label) {
        if (!name.isEmpty() && !generated.contains(name.toLower()))
            add(ValidationIssue::Info, loc,
                QStringLiteral("%1 channel '%2' has no generator yet — it reads its default "
                               "value until a receive row or a calculation writes it")
                    .arg(label, name));
    };
    for (int i = 0; i < config.mathRows.size(); ++i) {
        const MathRow &m = config.mathRows[i];
        if (!m.active)
            continue;
        const QString loc = QStringLiteral("Math %1").arg(i + 1);
        // A blank input set to "channel" is an unfinished row, which is still an
        // error; a filled-in one is a reference, which never is. Only the
        // operands the op actually reads (mathOpArity) are looked at — an
        // unused operand can hold anything without affecting the device.
        const int arity = mathOpArity(m.op);
        if (m.aIsChannel && m.aChannel.isEmpty())
            add(ValidationIssue::Error, loc, QStringLiteral("no input A channel selected"));
        else if (m.aIsChannel)
            noteReference(m.aChannel, loc, QStringLiteral("input A"));
        if (arity >= 2) {
            if (m.bIsChannel && m.bChannel.isEmpty())
                add(ValidationIssue::Error, loc, QStringLiteral("no input B channel selected"));
            else if (m.bIsChannel)
                noteReference(m.bChannel, loc, QStringLiteral("input B"));
        }
        if (arity >= 3) {
            if (m.cIsChannel && m.cChannel.isEmpty())
                add(ValidationIssue::Error, loc, QStringLiteral("no input C channel selected"));
            else if (m.cIsChannel)
                noteReference(m.cChannel, loc, QStringLiteral("input C"));
        }
        if (m.destChannel.isEmpty())
            add(ValidationIssue::Error, loc, QStringLiteral("no destination channel"));
        // An average (MATH_OP_EMA) runs on a CAN Triple 2.0 from 2.0.12 alone,
        // and a constant time constant of 0 or below averages nothing.
        if (m.op == MATH_OP_EMA) {
            if (!config.capacity().movingAverages())
                add(ValidationIssue::Error, loc,
                    QStringLiteral("an exponential moving average, which this configuration's "
                                   "target does not run (it needs a CAN Triple 2.0 on firmware "
                                   "2.0.12 or later: File > Target Firmware…)"));
            else if (!m.bIsChannel && !(m.bConst > 0.0))
                add(ValidationIssue::Warning, loc,
                    QStringLiteral("an exponential moving average with a time constant of %1 s "
                                   "averages nothing: its output is input A")
                        .arg(m.bConst));
        } else if (m.op >= MATH_OP_RATE && m.op <= MATH_OP_MINHOLD) {
            // The other ops with a memory: a CAN Triple 2.0 from 2.1.0.
            if (!config.capacity().memoryMaths())
                add(ValidationIssue::Error, loc,
                    QStringLiteral("%1, which this configuration's target does not run (it needs "
                                   "a CAN Triple 2.0 on firmware 2.1.0 or later: File > Target "
                                   "Firmware…)")
                        .arg(QString::fromLatin1(mathOpName(m.op))));
            else if (m.op == MATH_OP_SLEW && !m.bIsChannel && !(m.bConst > 0.0))
                add(ValidationIssue::Info, loc,
                    QStringLiteral("SLEW with a rate of %1 a second limits nothing: its output "
                                   "follows input A at once")
                        .arg(m.bConst));
            else if (m.op == MATH_OP_HOLD && !m.bIsChannel)
                add(ValidationIssue::Warning, loc,
                    QStringLiteral("HOLD with a constant B %1: give B a channel that says when to "
                                   "follow input A")
                        .arg(m.bConst > 0.0 ? QStringLiteral("above 0 always follows A")
                                            : QStringLiteral("of 0 or below never does")));
            else if ((m.op == MATH_OP_MAXHOLD || m.op == MATH_OP_MINHOLD) && !m.bIsChannel
                     && m.bConst > 0.0)
                add(ValidationIssue::Warning, loc,
                    QStringLiteral("%1 with a constant B above 0 starts again every pass, so its "
                                   "output is input A: give B a channel that goes above 0 to "
                                   "start it again, or 0 to keep the %2 since the configuration "
                                   "loaded")
                        .arg(QString::fromLatin1(mathOpName(m.op)),
                             m.op == MATH_OP_MAXHOLD ? QStringLiteral("highest")
                                                     : QStringLiteral("lowest")));
        } else if (!config.capacity().runsMathOp(m.op)) {
            add(ValidationIssue::Error, loc,
                QStringLiteral("operation %1, which this configuration's target does not run")
                    .arg(m.op));
        }
    }
    for (int i = 0; i < config.conditionRows.size(); ++i) {
        const ConditionRow &c = config.conditionRows[i];
        if (!c.active)
            continue;
        const QString loc = QStringLiteral("User Condition %1").arg(i + 1);
        // Both expressions, each checked the same way and each named in its own
        // findings — a Reset with a dangling reference is a latch that never
        // clears, which is worth as much of the user's attention as a broken Set.
        //
        // A Momentary's Reset half is NOT checked: it is kept in the document so
        // switching modes does not destroy what was typed, but it reaches no
        // device and a half-finished expression there is not a fault.
        struct ExprToCheck {
            const QList<ConditionTermRow> *terms;
            const QList<int> *joiners;
            const char *label;
        };
        QList<ExprToCheck> exprs{{&c.setTerms, &c.setJoiners, "Set"}};
        if (c.mode == ConditionMode::SetReset)
            exprs.append({&c.resetTerms, &c.resetJoiners, "Reset"});

        for (const ExprToCheck &e : exprs) {
            const QString side = QString::fromLatin1(e.label) + QLatin1Char(' ');
            for (int t = 0; t < e.terms->size(); ++t) {
                const ConditionTermRow &term = e.terms->at(t);
                const QString which = e.terms->size() > 1
                                          ? QStringLiteral("comparison %1: ").arg(t + 1)
                                          : QString();
                if (term.isMessageOp()) {
                    // A message operand is not a channel reference, so it is
                    // checked against the document's messages instead. An empty
                    // one is a comparison the user never finished.
                    if (term.aMessage.isEmpty()) {
                        add(ValidationIssue::Error, loc,
                            QStringLiteral("%1%2no message selected").arg(side, which));
                    } else {
                        bool found = false;
                        const int b = term.aMessageBus - 1;
                        if (b >= 0 && b <= 2)
                            for (const CommsSection &ms : config.bus[b].sections)
                                if (ms.device != SectionDevice::Off && !ms.isRelay()
                                    && ms.name.compare(term.aMessage, Qt::CaseInsensitive) == 0) {
                                    found = true;
                                    break;
                                }
                        if (!found)
                            add(ValidationIssue::Error, loc,
                                QStringLiteral("%1%2CAN %3 has no message named '%4'")
                                    .arg(side, which)
                                    .arg(term.aMessageBus)
                                    .arg(term.aMessage));
                    }
                    continue;
                }
                // An EMPTY left side is still an error — that is a comparison
                // the user never finished, not a reference to something
                // ungenerated.
                if (term.aChannel.isEmpty())
                    add(ValidationIssue::Error, loc,
                        QStringLiteral("%1%2no input channel selected").arg(side, which));
                else
                    noteReference(term.aChannel, loc, side + which + QStringLiteral("input"));
                if (term.bIsChannel)
                    noteReference(term.bChannel, loc, side + which + QStringLiteral("input"));
            }
            if (e.terms->isEmpty())
                add(ValidationIssue::Error, loc,
                    QStringLiteral("%1expression has no comparisons").arg(side));
            if (e.joiners->size() != qMax(0, int(e.terms->size()) - 1))
                add(ValidationIssue::Error, loc,
                    QStringLiteral("%1expression is malformed (%2 comparisons but %3 AND/OR "
                                   "joins)")
                        .arg(side).arg(e.terms->size()).arg(e.joiners->size()));
        }
        if (c.mode == ConditionMode::Momentary
            && (c.latchHz < 1 || c.latchHz > int(COND_LATCH_MAX_HZ)))
            add(ValidationIssue::Error, loc,
                QStringLiteral("latch frequency must be 1–%1 Hz").arg(int(COND_LATCH_MAX_HZ)));
        if (c.outputChannel.isEmpty())
            add(ValidationIssue::Error, loc, QStringLiteral("no output channel"));
    }

    const auto &checkInput = noteReference; // trigger/enable/reset inputs are references
    // A counter's message input, checked the way a User Condition's message
    // operand is: not a channel, so it is looked up among the document's
    // messages instead. Same two failures, same severity — nothing selected is
    // an unfinished input, and a name no section matches is a reference to
    // something that has gone. Both used to surface for the first time as
    // "cannot map the configuration to the device", which refuses the whole
    // Send and names the mapper rather than the row.
    const auto checkMessageRef = [&](int bus, const QString &name, const QString &loc,
                                     const QString &side) {
        if (name.isEmpty()) {
            add(ValidationIssue::Error, loc,
                QStringLiteral("%1: no message selected").arg(side));
            return;
        }
        bool found = false;
        const int b = bus - 1;
        if (b >= 0 && b <= 2)
            for (const CommsSection &ms : config.bus[b].sections)
                if (ms.device != SectionDevice::Off && !ms.isRelay()
                    && ms.name.compare(name, Qt::CaseInsensitive) == 0) {
                    found = true;
                    break;
                }
        if (!found)
            add(ValidationIssue::Error, loc,
                QStringLiteral("%1: CAN %2 has no message named '%3'")
                    .arg(side)
                    .arg(bus)
                    .arg(name));
    };
    const auto checkCounterMessage = [&](const ct::CounterSource &src, const QString &loc,
                                         const QString &side) {
        checkMessageRef(src.messageBus, src.message, loc, side);
    };
    // MESSAGE EVENTS ON A CAN TRIPLE (1.x), AND A 2.0 BEFORE 2.0.3
    // (DeviceCapacity::actsOnEveryMessageEvent). Its timers read their message
    // triggers on the 10 ms pass alone, after each received frame's own
    // evaluation has spent the event, and its counters step on an event only
    // when their previous evaluation saw none. Measured on the 1.x engine on the
    // host (2026-11-03): a timer started on a received message never started,
    // and a counter took 10 back-to-back frames as 1 step, and a message it sent
    // every 10 ms over a quiet second as 1 step for 100 frames. The firmware is
    // frozen, so the configuration is told instead (help: timers.html and
    // counters.html, #messages-1x).
    const bool eventsSeenOnce = !config.capacity().actsOnEveryMessageEvent();
    const QString eventsUnit = config.capacity().isCanTriple2()
                                   ? QStringLiteral("a CAN Triple 2.0 before firmware 2.0.3")
                                   : QStringLiteral("a CAN Triple");
    const auto messageName = [](int bus, const QString &name) {
        return QStringLiteral("CAN %1 '%2'").arg(bus).arg(name);
    };
    for (int i = 0; i < config.counterRows.size(); ++i) {
        const CounterRow &c = config.counterRows[i];
        if (!c.active)
            continue;
        const QString loc = QStringLiteral("Counter %1").arg(i + 1);
        if (c.outputChannel.isEmpty())
            add(ValidationIssue::Error, loc, QStringLiteral("no output channel"));
        // Only what the MODE reads, asked through the row so this walk cannot
        // drift from the mapper's. Walking an input the counter does not read
        // would report it as referencing a channel it demonstrably does not,
        // which is how an unused channel stays alive in Check Channels forever.
        const bool isRate = (c.mode == ct::COUNTER_MODE_RATE);
        if (c.readsUpDown()) {
            // A MESSAGE INPUT IS NOT A CHANNEL, so each side is checked as one
            // or the other, never both. Nothing checked the message sources at
            // all before, which left two states passing Check Channels and then
            // failing the Send: a message kind with nothing selected (reachable
            // directly — the picker is empty on a document with no sections),
            // and one naming a section since deleted or renamed.
            if (c.upSource.isMessage())
                checkCounterMessage(c.upSource, loc, QStringLiteral("up"));
            else
                checkInput(c.upChannel, loc, QStringLiteral("up"));
            if (c.downSource.isMessage())
                checkCounterMessage(c.downSource, loc, QStringLiteral("down"));
            else
                checkInput(c.downChannel, loc, QStringLiteral("down"));
        }
        if (c.readsFollow())
            checkInput(c.followChannel, loc, QStringLiteral("follow"));
        if (c.resetSource.isMessage())
            checkCounterMessage(c.resetSource, loc, QStringLiteral("reset"));
        else
            checkInput(c.resetChannel, loc, QStringLiteral("reset"));
        if (c.enableSource.isMessage())
            checkCounterMessage(c.enableSource, loc, QStringLiteral("enable"));
        else
            checkInput(c.enableChannel, loc, QStringLiteral("enable"));
        // "Neither an Up nor a Down" has to count MESSAGE inputs too. A counter
        // driven entirely by frames leaves both channel fields empty, so this
        // warned about a counter that was configured perfectly well.
        const bool hasUp = c.upSource.isMessage() || !c.upChannel.isEmpty();
        const bool hasDown = c.downSource.isMessage() || !c.downChannel.isEmpty();
        if (c.readsUpDown() && !hasUp && !hasDown)
            add(ValidationIssue::Warning, loc,
                QStringLiteral("up/down counter has neither an Up nor a Down input"));
        if (c.readsFollow() && c.followChannel.isEmpty())
            add(ValidationIssue::Warning, loc,
                QStringLiteral("follow-changes counter has no Follow channel"));
        if (isRate && !std::count(std::begin(ct::kCounterRateChoices),
                                  std::end(ct::kCounterRateChoices), c.rateHz))
            add(ValidationIssue::Warning, loc,
                QStringLiteral("rate of %1 Hz is not one of the offered rates").arg(c.rateHz));
        if (c.maxValue <= c.minValue)
            add(ValidationIssue::Warning, loc,
                QStringLiteral("maximum must exceed minimum"));
        // Up and Down only: the inputs that count. A Reset missed the same way
        // finds the counter still at its reset value (nothing ran between the
        // two events), and Enable is a level.
        if (eventsSeenOnce && c.readsUpDown()) {
            const auto warnEvents = [&](const ct::CounterSource &src, const QString &side) {
                if (!src.isMessage() || src.message.isEmpty())
                    return;
                const QString what = messageName(src.messageBus, src.message);
                if (src.kind == int(ct::COUNTER_SRC_MSG_TX))
                    add(ValidationIssue::Warning, loc,
                        QStringLiteral("%1: on %2, transmissions of %3 with no configured "
                                       "message received between them can count as one step: a "
                                       "message sent every 10 ms or faster counts once and then "
                                       "stops (a CAN Triple 2.0 from firmware 2.0.3 counts them)")
                            .arg(side, eventsUnit, what));
                else
                    add(ValidationIssue::Warning, loc,
                        QStringLiteral("%1: on %2, frames of %3 with no other configured message "
                                       "received and no 10 ms pass between them count as one "
                                       "step, so bursts, and a message faster than every 10 ms, "
                                       "are under-counted (a CAN Triple 2.0 from firmware 2.0.3 "
                                       "counts every frame)")
                            .arg(side, eventsUnit, what));
            };
            warnEvents(c.upSource, QStringLiteral("up"));
            warnEvents(c.downSource, QStringLiteral("down"));
        }
    }

    // "Preserve value" retains a value across power cycles, and a unit keeps
    // only so many, counters and integrators TOGETHER: the target's
    // retainedLimit() — 20 in the CAN Triple's flash ring, every one of them on
    // a CAN Triple 2.0. Beyond it the device keeps the counters and drops the
    // excess integrators, which would be a silent surprise, so it is an error
    // here instead.
    {
        int counters = 0, integrators = 0;
        for (const CounterRow &c : config.counterRows)
            if (c.active && c.preserveValue)
                ++counters;
        for (const IntegratorRow &g : config.integratorRows)
            if (g.active && g.preserveValue)
                ++integrators;
        const int preserved = counters + integrators;
        const DeviceCapacity &target = config.capacity();
        const int kMaxPreserved = target.retainedLimit();
        if (preserved > kMaxPreserved)
            add(ValidationIssue::Error, QStringLiteral("Preserved values"),
                QStringLiteral("%1 items have Preserve value enabled (%2 counters + %3 "
                               "integrators), but the device retains at most %4 across power "
                               "cycles — turn Preserve off on %5 of them")
                    .arg(preserved).arg(counters).arg(integrators).arg(kMaxPreserved)
                    .arg(preserved - kMaxPreserved));
        // Wear note, for a unit whose store wears (flash): a counter is
        // event-driven and often unchanged for a whole minute, so a flush costs
        // nothing; a running integrator changes every step and so writes a
        // record at essentially every 60 s flush. Worth saying out loud,
        // because the two look identical in the UI.
        if (integrators > 0 && target.retainedWearLimited())
            add(ValidationIssue::Info, QStringLiteral("Preserved values"),
                QStringLiteral("%1 preserved integrator(s) write to the retained-value store on "
                               "almost every 60 s flush, since their totals change constantly — "
                               "unlike counters, which usually don't. Expect roughly one flash "
                               "erase every %2 minutes of running")
                    .arg(integrators).arg(qMax(1, 254 / qMax(1, preserved))));
    }
    for (int i = 0; i < config.timerRows.size(); ++i) {
        const TimerRow &t = config.timerRows[i];
        if (!t.active)
            continue;
        const QString loc = QStringLiteral("Timer %1").arg(i + 1);
        if (t.outputChannel.isEmpty())
            add(ValidationIssue::Error, loc, QStringLiteral("no output channel"));
        // Both operands of both triggers. A message operand is not a channel, so
        // it is looked up among the document's messages instead — the same
        // check a User Condition's operand and a counter's input get. This used
        // to defer to the mapper, which meant a trigger naming a message that
        // had been deleted or renamed said nothing at Check Channels and then
        // refused the whole Send. Renaming now repoints these (see
        // Configuration::renameMessageReferences), so what is left to catch is
        // a deletion — and it is caught at the row that has the problem.
        const auto checkTerm = [&](const ConditionTermRow &tr, const QString &side) {
            if (tr.isMessageOp()) {
                checkMessageRef(tr.aMessageBus, tr.aMessage, loc, side);
                return;
            }
            checkInput(tr.aChannel, loc, side);
            if (tr.bIsChannel)
                checkInput(tr.bChannel, loc, side + QStringLiteral(" comparison"));
        };
        checkTerm(t.startTerm, QStringLiteral("start"));
        checkTerm(t.stopTerm, QStringLiteral("stop"));

        // "Set but empty" is what makes a trigger never fire, and it is asked of
        // whichever operand the operator actually reads.
        const auto unset = [](const ConditionTermRow &tr) {
            return tr.isMessageOp() ? tr.aMessage.isEmpty() : tr.aChannel.isEmpty();
        };
        if (unset(t.startTerm) && unset(t.stopTerm))
            add(ValidationIssue::Warning, loc,
                QStringLiteral("timer has neither a start nor a stop trigger — it never runs"));
        else if (unset(t.startTerm))
            add(ValidationIssue::Warning, loc,
                QStringLiteral("timer has no start trigger — it never starts"));
        if (eventsSeenOnce) {
            const auto warnTrigger = [&](const ConditionTermRow &tr, const QString &side) {
                if (!tr.isMessageOp() || tr.aMessage.isEmpty())
                    return;
                const QString what = messageName(tr.aMessageBus, tr.aMessage);
                if (tr.op == int(ct::COND_OP_MSG_RX))
                    add(ValidationIssue::Warning, loc,
                        QStringLiteral("%1: %2 received never fires on %3, which reads a timer's "
                                       "message triggers on its 10 ms pass, after each frame has "
                                       "used its event — trigger the timer from a Momentary User "
                                       "Condition whose Set is that \"was received\" comparison "
                                       "instead (a CAN Triple 2.0 from firmware 2.0.3 runs the "
                                       "timer on the frame)")
                            .arg(side, what, eventsUnit));
                else
                    add(ValidationIssue::Warning, loc,
                        QStringLiteral("%1: %2 transmitted fires on %3 only when no configured "
                                       "message is received between the transmission and the "
                                       "next 10 ms pass — trigger the timer from a Momentary User "
                                       "Condition whose Set is that \"was transmitted\" "
                                       "comparison instead")
                            .arg(side, what, eventsUnit));
            };
            warnTrigger(t.startTerm, QStringLiteral("start"));
            warnTrigger(t.stopTerm, QStringLiteral("stop"));
        }
        if (t.rollover && t.limitValue <= 0.0)
            add(ValidationIssue::Warning, loc,
                QStringLiteral("roll-over needs a positive limit value"));
    }
    for (int i = 0; i < config.integratorRows.size(); ++i) {
        const IntegratorRow &g = config.integratorRows[i];
        if (!g.active)
            continue;
        const QString loc = QStringLiteral("Integrator %1").arg(i + 1);
        if (g.outputChannel.isEmpty())
            add(ValidationIssue::Error, loc, QStringLiteral("no output channel"));
        if (g.inputIsChannel) {
            if (g.inputChannel.isEmpty())
                add(ValidationIssue::Error, loc, QStringLiteral("no input channel"));
            else
                checkInput(g.inputChannel, loc, QStringLiteral("input"));
            // Accumulating a channel into itself doubles it every step rather
            // than integrating anything, and diverges within seconds. A warning
            // rather than an error: it is one row reading and writing its own
            // slot, not two things fighting over one, so it is the user's call.
            if (!g.inputChannel.isEmpty()
                && g.inputChannel.compare(g.outputChannel, Qt::CaseInsensitive) == 0)
                add(ValidationIssue::Warning, loc,
                    QStringLiteral("input and output are the same channel ('%1') — each step "
                                   "adds the total to itself, so the value doubles rather than "
                                   "integrates and diverges within seconds")
                        .arg(g.outputChannel));
        }
        checkInput(g.enableChannel, loc, QStringLiteral("enable"));
        checkInput(g.resetChannel, loc, QStringLiteral("reset"));
        if (g.rateHz < 1 || g.rateHz > INTEGRATOR_MAX_HZ)
            add(ValidationIssue::Error, loc,
                QStringLiteral("rate must be 1–%1 Hz (the engine evaluates at %1 Hz)")
                    .arg(INTEGRATOR_MAX_HZ));
        const bool clamped = g.maxValue > g.minValue;
        if (!clamped)
            add(ValidationIssue::Warning, loc,
                QStringLiteral("maximum does not exceed minimum, so the value is never "
                               "clamped and can run away"));
        // Roll over needs limits to wrap against. With limiting off the flag
        // does nothing, and the row the author wanted to wrap instead runs
        // away and freezes once a float32 stops resolving 1 - so this reads as
        // "roll over" while behaving like the one case it cannot survive.
        if (g.rollover && !clamped)
            add(ValidationIssue::Warning, loc,
                QStringLiteral("rolls over at the limits, but maximum does not exceed "
                               "minimum, so there are no limits to roll at"));
        // A count-down integrator that starts at or below its floor is already
        // finished before it begins — the classic "forgot to set the peak".
        if (g.countDown && clamped && g.startValue <= g.minValue)
            add(ValidationIssue::Warning, loc,
                QStringLiteral("counts down but starts at %1, which is already at or below "
                               "the minimum (%2) — set a starting value to count down from")
                    .arg(g.startValue).arg(g.minValue));
        if (!g.countDown && clamped && g.startValue >= g.maxValue)
            add(ValidationIssue::Warning, loc,
                QStringLiteral("counts up but starts at %1, which is already at or above "
                               "the maximum (%2)").arg(g.startValue).arg(g.maxValue));
        // Nothing resets an integrator by itself. Preserve makes this sharper:
        // a retained total survives the power cycle that would otherwise have
        // cleared it, so with no reset input there is no way back at all.
        if (g.resetChannel.isEmpty())
            add(ValidationIssue::Warning, loc,
                g.preserveValue
                    ? QStringLiteral("no reset channel, and the value is preserved across "
                                     "power cycles — nothing can ever clear this total")
                    : QStringLiteral("no reset channel — the total can only be cleared by "
                                     "power-cycling the device"));
    }
    // PID controllers (a CAN Triple 2.0 from firmware 2.1.0).
    for (int i = 0; i < config.pidRows.size(); ++i) {
        const PidRow &p = config.pidRows[i];
        if (!p.active)
            continue;
        const QString loc = QStringLiteral("PID Controller %1").arg(i + 1);
        if (!config.capacity().pidControllers())
            add(ValidationIssue::Error, loc,
                QStringLiteral("a PID controller, which this configuration's target does not run "
                               "(it needs a CAN Triple 2.0 on firmware 2.1.0 or later: File > "
                               "Target Firmware…)"));
        if (p.outputChannel.isEmpty())
            add(ValidationIssue::Error, loc, QStringLiteral("no output channel"));
        if (p.measureChannel.isEmpty())
            add(ValidationIssue::Error, loc, QStringLiteral("no measured channel"));
        else
            checkInput(p.measureChannel, loc, QStringLiteral("measured"));
        // A setpoint or gain said to be a channel and naming none is an
        // unfinished row; one that names a channel is a reference.
        const auto valueOrChannel = [&](bool isChannel, const QString &name, const QString &what) {
            if (!isChannel)
                return;
            if (name.isEmpty())
                add(ValidationIssue::Error, loc, QStringLiteral("no %1 channel selected").arg(what));
            else
                checkInput(name, loc, what);
        };
        valueOrChannel(p.setpointIsChannel, p.setpointChannel, QStringLiteral("setpoint"));
        valueOrChannel(p.kpIsChannel, p.kpChannel, QStringLiteral("Kp"));
        valueOrChannel(p.kiIsChannel, p.kiChannel, QStringLiteral("Ki"));
        valueOrChannel(p.kdIsChannel, p.kdChannel, QStringLiteral("Kd"));
        checkInput(p.feedForwardChannel, loc, QStringLiteral("feed-forward"));
        checkInput(p.enableChannel, loc, QStringLiteral("enable"));
        checkInput(p.trackChannel, loc, QStringLiteral("track"));
        checkInput(p.resetChannel, loc, QStringLiteral("reset"));
        // Measuring its own output closes no loop: the error is the setpoint
        // less what it just wrote.
        if (!p.outputChannel.isEmpty()
            && p.measureChannel.compare(p.outputChannel, Qt::CaseInsensitive) == 0)
            add(ValidationIssue::Warning, loc,
                QStringLiteral("measures its own output ('%1') — the measured channel should be "
                               "what the output moves, read back from the vehicle")
                    .arg(p.outputChannel));
        const bool gainsFixed = !p.kpIsChannel && !p.kiIsChannel && !p.kdIsChannel;
        if (gainsFixed && p.kp == 0.0 && p.ki == 0.0 && p.kd == 0.0)
            add(ValidationIssue::Warning, loc,
                QStringLiteral("every gain is 0, so the output is only the feed-forward (or 0)"));
        // A reverse-acting loop takes every gain negative; a mix pulls two ways.
        if (gainsFixed) {
            const auto sign = [](double v) { return v > 0.0 ? 1 : v < 0.0 ? -1 : 0; };
            const int signs[3] = {sign(p.kp), sign(p.ki), sign(p.kd)};
            bool pos = false, neg = false;
            for (int s : signs) {
                pos = pos || s > 0;
                neg = neg || s < 0;
            }
            if (pos && neg)
                add(ValidationIssue::Warning, loc,
                    QStringLiteral("the gains have opposite signs (Kp %1, Ki %2, Kd %3) — a "
                                   "reverse-acting loop (more output, lower measurement) takes "
                                   "all three negative")
                        .arg(p.kp).arg(p.ki).arg(p.kd));
        }
        // Without output limits the integral is held by nothing while the
        // loop cannot reach its setpoint, and winds up.
        const bool integrates = p.kiIsChannel || p.ki != 0.0;
        if (integrates && !(p.outMax > p.outMin) && !(p.iMax > p.iMin))
            add(ValidationIssue::Warning, loc,
                QStringLiteral("no output limits and no integral limits — while the setpoint is "
                               "out of reach the integral grows without bound, and takes as long "
                               "to unwind; set the output's limits to what the actuator can do"));
        if (!p.trackChannel.isEmpty() && p.enableChannel.isEmpty())
            add(ValidationIssue::Info, loc,
                QStringLiteral("a track channel is followed only while the controller is disabled, "
                               "and no enable channel ever disables it"));
        if ((p.kdIsChannel || p.kd != 0.0) && !(p.derivativeFilter > 0.0))
            add(ValidationIssue::Info, loc,
                QStringLiteral("the derivative is not smoothed: noise on the measured channel "
                               "reaches the output amplified — a filter of a few passes "
                               "(0.02–0.05 s) usually helps"));
    }
    for (int i = 0; i < config.constantRows.size(); ++i) {
        const ConstantRow &k = config.constantRows[i];
        if (!k.active)
            continue;
        const QString loc = QStringLiteral("Constant %1").arg(i + 1);
        if (k.name.isEmpty())
            add(ValidationIssue::Error, loc, QStringLiteral("no channel name"));
        if (k.dataType.isEmpty())
            add(ValidationIssue::Warning, loc,
                QStringLiteral("no data type chosen — the constant defaults to float"));
    }

    // Lookup tables. Only the populated sites are used; axis inputs must be
    // generated, sites must ascend, and each populated site needs an output.
    // An axis READS a channel, so any channel is fair game; only a blank axis is
    // an error, because the lookup then has no input at all.
    const auto checkAxis = [&](const QString &name, const QString &loc, const QString &axis) {
        if (name.isEmpty())
            add(ValidationIssue::Error, loc,
                QStringLiteral("no %1 axis channel selected").arg(axis));
        else
            noteReference(name, loc, QStringLiteral("%1 axis").arg(axis));
    };
    const auto checkAscending = [&](const QList<double> &sites, const QString &loc,
                                    const QString &axis) {
        for (int k = 0; k + 1 < sites.size(); ++k)
            if (sites.value(k + 1) <= sites.value(k)) {
                add(ValidationIssue::Warning, loc,
                    QStringLiteral("%1 axis sites are not strictly ascending — the lookup "
                                   "may bracket incorrectly").arg(axis));
                break;
            }
    };
    // What the target runs: tables of any size and type on a CAN Triple 2.0
    // from 2.0.12, a 2x16 or an 8x8 in floats on any other, and no 3-axis
    // table there (lookup_table.h).
    const DeviceCapacity &tableTarget = config.capacity();
    const bool anyShape = tableTarget.flexibleTables();
    const QString needs2012 = QStringLiteral(" (more needs a CAN Triple 2.0 on firmware 2.0.12 or "
                                             "later: File > Target Firmware…)");
    for (int i = 0; i < config.tables.size(); ++i) {
        const LookupTable &t = config.tables[i];
        if (!t.active)
            continue;
        const QString loc = QStringLiteral("Table %1").arg(i + 1);
        if (t.outputChannel.isEmpty())
            add(ValidationIssue::Error, loc, QStringLiteral("no output channel name"));
        if (t.x.sites.isEmpty() || (t.hasY() && t.y.sites.isEmpty())
            || (t.hasZ() && t.z.sites.isEmpty())) {
            add(ValidationIssue::Warning, loc, QStringLiteral("has no sites — it generates nothing"));
            continue;
        }
        if (t.values.size() != t.cellCount())
            add(ValidationIssue::Error, loc,
                t.hasZ()   ? QStringLiteral("each Z site's grid needs a value per cell (%1 X x %2 Y x "
                                            "%3 Z, %4 values)")
                                 .arg(t.xCount()).arg(t.yCount()).arg(t.zCount()).arg(t.values.size())
                : t.hasY() ? QStringLiteral("the grid needs a value per cell (%1 X x %2 Y, %3 values)")
                                 .arg(t.xCount()).arg(t.yCount()).arg(t.values.size())
                           : QStringLiteral("each X site needs a value (%1 sites, %2 values)")
                                 .arg(t.xCount()).arg(t.values.size()));
        checkAxis(t.x.channel, loc, QStringLiteral("X"));
        checkAscending(t.x.sites, loc, QStringLiteral("X"));
        if (t.hasY()) {
            checkAxis(t.y.channel, loc, QStringLiteral("Y"));
            checkAscending(t.y.sites, loc, QStringLiteral("Y"));
        }
        if (t.hasZ()) {
            checkAxis(t.z.channel, loc, QStringLiteral("Z"));
            checkAscending(t.z.sites, loc, QStringLiteral("Z"));
        }
        const int most = maxTableSites(tableTarget, t.axes);
        if (most == 0) { // a 3-axis table, on a target with the 2x16 and 8x8 alone
            add(ValidationIssue::Error, loc,
                QStringLiteral("a 3-axis table, which this configuration's target does not run "
                               "(it needs a CAN Triple 2.0 on firmware 2.0.12 or later: File > "
                               "Target Firmware…)"));
            continue;
        }
        if (t.xCount() > most || t.yCount() > most || t.zCount() > most) {
            add(ValidationIssue::Error, loc,
                (t.hasZ()   ? QStringLiteral("%1 x %2 x %3 sites, but this configuration's target "
                                             "runs a 3-axis table of at most %4 a side")
                                  .arg(t.xCount()).arg(t.yCount()).arg(t.zCount()).arg(most)
                 : t.hasY() ? QStringLiteral("%1 x %2 sites, but this configuration's target runs "
                                             "a 2-axis table of at most %3 x %3")
                                  .arg(t.xCount()).arg(t.yCount()).arg(most)
                            : QStringLiteral("%1 sites, but this configuration's target runs a "
                                             "1-axis table of at most %2")
                                  .arg(t.xCount()).arg(most))
                    + (anyShape ? QString() : needs2012));
            continue;
        }
        if (!anyShape)
            continue; // the 2x16 and 8x8 keep floats: every number goes as it is
        // Kept in their types: every site in its axis's, and the values in the
        // output's, or as floats when one does not fit (packTable).
        const auto axisFits = [&](const TableAxis &axis, const QString &name) {
            const TableNumberType type = resolveAxisType(config, axis);
            for (int k = 0; k < axis.sites.size(); ++k)
                if (!fitsNumberType(axis.sites[k], type)) {
                    add(ValidationIssue::Error, loc,
                        QStringLiteral("%1 site %2 (%3) does not fit the axis's type, %4 with %5 "
                                       "decimal places%6 — change the site or the axis's type")
                            .arg(name)
                            .arg(k + 1)
                            .arg(axis.sites[k])
                            .arg(type.dataType)
                            .arg(type.decimalPlaces)
                            .arg(axis.channelType ? QStringLiteral(" (its channel's)") : QString()));
                    return;
                }
        };
        axisFits(t.x, QStringLiteral("X"));
        if (t.hasY())
            axisFits(t.y, QStringLiteral("Y"));
        if (t.hasZ())
            axisFits(t.z, QStringLiteral("Z"));
        const TableNumberType vt = tableValueType(config, t);
        for (int k = 0; k < t.values.size(); ++k)
            if (!fitsNumberType(t.values[k], vt)) {
                add(ValidationIssue::Warning, loc,
                    QStringLiteral("value %1 (%2) is not a %3 with %4 decimal places, the output's "
                                   "type — the table keeps its values as floats")
                        .arg(k + 1)
                        .arg(t.values[k])
                        .arg(vt.dataType)
                        .arg(vt.decimalPlaces));
                break;
            }
    }

    // Transmitting a channel READS it — every channel is transmittable, and
    // sending one changes nothing about its value, so this is never an error or
    // a warning. It is only worth noting when nothing writes the channel, since
    // the frame then carries its default value (allRows covers the
    // always-present rows + every compound identifier row).
    for (int busIdx = 0; busIdx < 3; ++busIdx)
        for (const CommsSection &s : config.bus[busIdx].sections)
            if (s.isTransmit() && s.device != SectionDevice::Off)
                for (const CommsChannelRow &row : s.allRows())
                    if (!row.channelName.isEmpty()
                        && !generated.contains(row.channelName.toLower()))
                        add(ValidationIssue::Info,
                            QStringLiteral("CAN %1 · %2 · %3")
                                .arg(busIdx + 1).arg(s.name, row.channelName),
                            QStringLiteral("transmitted channel has no generator yet "
                                           "(receive row or calculation) — the frame carries "
                                           "its default value"));
    // So does a UDS request's channel over its bytes (2.1.0).
    for (int busIdx = 0; busIdx < 3; ++busIdx)
        for (const CommsSection &s : config.bus[busIdx].sections)
            if (s.isUds())
                for (const CommsChannelRow &row : s.udsRequestRows)
                    if (!row.channelName.isEmpty()
                        && !generated.contains(row.channelName.toLower()))
                        add(ValidationIssue::Info,
                            QStringLiteral("CAN %1 · %2 · %3")
                                .arg(busIdx + 1).arg(s.name, row.channelName),
                            QStringLiteral("carried in the request, but nothing writes it yet "
                                           "(receive row, calculation or script) — the request "
                                           "carries its default value"));

    // Channels defined in the catalogue but not generated, used, or referenced
    // by anything (typically left behind after removing a message). Info only —
    // they cost nothing on the device; Check Channels offers a cleanup.
    const ChannelUsage channelUsage = analyzeChannelUsage(config);
    for (const QString &name : channelUsage.unused)
        add(ValidationIssue::Info, QStringLiteral("Channels"),
            QStringLiteral("channel '%1' is defined but not used by anything "
                           "(unused — removable)").arg(name));

    // A channel's declared range is the device's clamp, applied min first and
    // max second with no inverted-pair guard — min >= max pins every reading
    // to the maximum. The editor refuses to create the state, so this catches
    // what a file or a template can still carry. Unused channels are exempt:
    // they reach no signal row, so the pair clamps nothing.
    for (const Channel &c : config.catalog().userChannels())
        if (c.maxValue <= c.minValue
            && !channelUsage.unused.contains(c.name, Qt::CaseInsensitive))
            add(ValidationIssue::Error, QStringLiteral("Channels"),
                QStringLiteral("channel '%1' has Range Minimum (%2) not below Range "
                               "Maximum (%3) — the device would pin every reading to "
                               "the maximum")
                    .arg(c.name).arg(c.minValue).arg(c.maxValue));

    // Capacity summary (via the mapper, which also surfaces anything it can't express)
    const MappingResult mapped = mapToDevice(config);
    int rxCount = 0, txCount = 0;
    for (const CanMessageConfig &m : mapped.tables.messages)
        (m.flags & MSGFLAG_TRANSMIT) ? ++txCount : ++rxCount;
    // The "of" figures are the limits the tables were mapped against — the
    // document's target, which a Get set to the unit's report — not this
    // build's constants. On a target that takes a plan that is each table's
    // ceiling, and the budget below is what binds.
    const auto holds = [&mapped](DeviceTable t) { return mapped.tables.capacity.limitOf(t); };
    // The tables as the target keeps them: lookup tables of any shape on a CAN
    // Triple 2.0 from 2.0.12 (their chunks are the budget's business, below),
    // the 2x16 and 8x8 on any other. The 8x8 figure counts DEFINITIONS, which
    // is the capacity a user can exhaust. Its grid rows are a second device
    // table of eight rows per definition, but every table always contributes
    // exactly eight of them, so that count can never run out first and
    // reporting it would be one more number saying the same thing.
    const QString tablesUsage =
        mapped.tables.capacity.flexibleTables()
            ? QStringLiteral("%1/%2 lookup tables")
                  .arg(mapped.tables.tableDefs.size())
                  .arg(holds(DeviceTable::TableDefs))
            : QStringLiteral("%1/%2 2x16 + %3/%4 8x8 tables")
                  .arg(mapped.tables.tables2x16Def.size())
                  .arg(holds(DeviceTable::Tables2x16Def))
                  .arg(mapped.tables.tables8x8Def.size())
                  .arg(holds(DeviceTable::Tables8x8Def));
    add(ValidationIssue::Info, QStringLiteral("Device usage"),
        QStringLiteral("%1/%2 messages (%3 receive + %4 transmit), %5/%6 signals, "
                       "%7/%8 math, %9/%10 conditions, %11/%12 counters, %13/%14 timers, "
                       "%15/%16 constants, %17/%18 relays, %19, "
                       "%20/%21 integrators, %22/%23 %24%25")
            .arg(mapped.tables.messages.size()).arg(holds(DeviceTable::Messages))
            .arg(rxCount).arg(txCount)
            .arg(mapped.tables.signalConfigs.size()).arg(holds(DeviceTable::Signals))
            .arg(mapped.tables.math.size()).arg(holds(DeviceTable::Math))
            .arg(mapped.tables.conditions.size()).arg(holds(DeviceTable::Conditions))
            .arg(mapped.tables.counters.size()).arg(holds(DeviceTable::Counters))
            .arg(mapped.tables.timers.size()).arg(holds(DeviceTable::Timers))
            .arg(mapped.tables.constants.size()).arg(holds(DeviceTable::Constants))
            .arg(mapped.tables.relays.size()).arg(holds(DeviceTable::Relays))
            .arg(tablesUsage)
            .arg(mapped.tables.integrators.size()).arg(holds(DeviceTable::Integrators))
            .arg(mapped.tables.crc8.size()).arg(holds(DeviceTable::Crc8))
            // Records where a rule may take several (long rules), rules elsewhere.
            .arg(mapped.tables.capacity.crc8LongRules() ? QStringLiteral("CRC8 records")
                                                        : QStringLiteral("CRC8 rules"))
            // The UDS requests only where the target has their table (a 2.0 from
            // store v23): "0/0" on every CAN Triple would say nothing.
            .arg(mapped.tables.capacity.udsRequests()
                     ? QStringLiteral(", %1/%2 UDS requests")
                           .arg(mapped.tables.uds.size()).arg(holds(DeviceTable::Uds))
                     : QString())
            // And the PID controllers, likewise only where the target has them.
            + (mapped.tables.capacity.pidControllers()
                   ? QStringLiteral(", %1/%2 PID controllers")
                         .arg(mapped.tables.pid.size()).arg(holds(DeviceTable::Pid))
                   : QString()));

    // THE BUDGET, on a target that takes a plan (a CAN Triple 2.0 from phase
    // 4): what the tables take of its configuration storage, working memory
    // and room for names, and an error for each room they overrun, worded as
    // the Send's refusal is. The script's chunks are attached at the Send
    // (mapWithScript) and take configuration storage only, so they are left
    // out here and the Send counts them.
    const DeviceCapacity &target = mapped.tables.capacity;

    // CONFIG NOTES: a target that keeps them keeps 16 KB; the file keeps them
    // all. A warning, since nothing the unit runs depends on them.
    if (const int bytes = int(config.comments.toUtf8().size());
        target.keepsNotes() && bytes > LABEL_NOTE_SLOTS_MAX * LABEL_STORE_BYTES)
        add(ValidationIssue::Warning, QStringLiteral("Config Notes"),
            QStringLiteral("the notes are %1 bytes; the device keeps the first 16 KB of them "
                           "with the configuration (the file keeps them all)")
                .arg(QLocale().toString(bytes)));

    if (target.plansTables()) {
        const QVector<int> counts = tableCountsOf(mapped.tables);
        const qint64 references = planReferences(mapped.tables);
        const int valueNames = valueNamesOf(mapped.tables);
        const int notes = notesSlotsOf(mapped.tables);
        const qint64 udsBytes = planBufferBytes(mapped.tables);
        for (const QString &shortfall :
             countsExceeding(counts, target, references, valueNames, notes, udsBytes))
            add(ValidationIssue::Error, QStringLiteral("Device budget"),
                QStringLiteral("This configuration does not fit the device: %1").arg(shortfall));
        const PlanCostResult cost = target.planCost(planCapacities(counts), valueNames, notes);
        if (cost.costed) {
            const QLocale locale;
            const bool script = config.hasScriptSource() || !config.scriptBytecode().isEmpty();
            add(ValidationIssue::Info, QStringLiteral("Device budget"),
                QStringLiteral("%1 of %2 bytes of configuration storage%3, %4 of %5 bytes of "
                               "working memory, %6 of %7 bytes of names")
                    .arg(locale.toString(cost.flashBytes), locale.toString(target.plan.flashBytes),
                         script ? QStringLiteral(" (the script not counted)") : QString(),
                         locale.toString(target.arenaWithReferences(cost.arenaBytes, references,
                                                                    udsBytes)),
                         locale.toString(target.plan.arenaBytes),
                         locale.toString(cost.labelBytes),
                         locale.toString(target.plan.labelRegionBytes)));
        }
    }

    // OBD-II answers (2.1.0): a "PIDs supported" answer that no longer says
    // what its address answers, or a PID no such answer leads a scan tool to.
    for (int busIdx = 0; busIdx < 3; ++busIdx)
        for (const auto &m : obdSupportedMismatches(config, busIdx))
            add(ValidationIssue::Warning,
                QStringLiteral("CAN %1 · %2").arg(busIdx + 1).arg(m.first), m.second);

    return issues;
}

} // namespace ct
