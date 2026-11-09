#include "device_mapper.h"

#include <QSet>
#include <QtMath>

#include <algorithm>
#include <cstring>

#include "configuration.h"
#include "dbc_import.h" // storageTypeForRange — one sizing rule for both directions
#include "lookup_table.h" // packTable / unpackTable: tables of any shape
#include "plan_budget.h"

// The DEVICE's script verifier, compiled in — not a host-side reimplementation
// of the format. A retained image is sent back to a unit unchanged, so the only
// question worth asking about it is the one the unit itself asks, and asking it
// with the unit's own code is what makes "this will be accepted" a fact rather
// than a belief. Same argument as fw_image.c in the firmware-update path.
extern "C" {
#include "script_vm.h"
}

namespace ct {

// The verifier's verdict in words. The enum ordering is stable ABI precisely so
// a host can do this (script_vm.h, "Verifier results"). Not file-static: the
// Script Editor reports the same verdicts about the images it compiles and the
// disassembler about the ones it refuses to list, and three tables would be
// three chances to describe one refusal three ways.
QString scriptVerifyText(quint8 code)
{
    switch (code) {
    case SCRIPT_OK: return QStringLiteral("valid");
    case SCRIPT_ERR_MAGIC: return QStringLiteral("not a script image");
    case SCRIPT_ERR_VERSION: return QStringLiteral("bytecode newer than this build runs");
    case SCRIPT_ERR_VERSION_OLD: return QStringLiteral("bytecode older than supported");
    case SCRIPT_ERR_SIZE: return QStringLiteral("the declared length does not fit the bytes present");
    case SCRIPT_ERR_CRC: return QStringLiteral("checksum mismatch");
    case SCRIPT_ERR_STATE_COUNT: return QStringLiteral("too many state registers");
    case SCRIPT_ERR_OPCODE: return QStringLiteral("unknown opcode");
    case SCRIPT_ERR_REGISTER: return QStringLiteral("register out of range");
    case SCRIPT_ERR_SIGNAL: return QStringLiteral("channel index out of range");
    case SCRIPT_ERR_STATE_INDEX: return QStringLiteral("state index out of range");
    case SCRIPT_ERR_JUMP: return QStringLiteral("jump out of range");
    case SCRIPT_ERR_ENTRY: return QStringLiteral("entry point out of range");
    case SCRIPT_ERR_NO_HALT: return QStringLiteral("the code does not end in HALT");
    case SCRIPT_ERR_NONFINITE: return QStringLiteral("a constant is NaN or infinite");
    case SCRIPT_ERR_RESERVED: return QStringLiteral("a reserved header field is set");
    default: return QStringLiteral("verifier code %1").arg(code);
    }
}

bool validateScriptImage(const QByteArray &image, QString *reason, int signalSlots)
{
    // avail is the image's OWN length, so a header claiming more code than it
    // was given is rejected by the size check rather than walking the verifier
    // off the end of a QByteArray.
    const quint8 verdict =
        script_verify(image.constData(), quint32(image.size()), quint16(signalSlots));
    if (verdict != SCRIPT_OK) {
        if (reason)
            *reason = scriptVerifyText(verdict);
        return false;
    }
    return true;
}

RetainedScript scriptImageFromChunks(const QVector<ScriptChunk> &chunks, int signalSlots)
{
    RetainedScript out;
    if (chunks.isEmpty())
        return out; // firmware too old to answer the read, or nothing stored

    const QByteArray raw(reinterpret_cast<const char *>(chunks.constData()),
                         chunks.size() * int(sizeof(ScriptChunk)));

    // ALL ZERO is "this device has no script", not "this device has a broken
    // one", and the distinction is the difference between silence and a false
    // alarm on every Get. engine_table_read zero-fills every slot past the
    // active prefix and a Get reads the table's full capacity, so a unit with a
    // perfectly good configuration and no script answers this read with 32 KB of
    // zeros. Checked before the verifier, which would call the same bytes
    // ERR_MAGIC and could not tell the two apart.
    if (raw.count('\0') == raw.size())
        return out;
    out.present = true;

    QString reason;
    if (!validateScriptImage(raw, &reason, signalSlots)) {
        out.error = reason;
        return out;
    }

    // Trim to the image the compiler emitted: header + code_bytes, and in
    // bytecode version 2 the link table after the code (script_vm.h, FRAMES),
    // with the chunk padding dropped. This is what makes the round trip
    // BYTE-IDENTICAL rather than merely equivalent — the padding is a function
    // of the chunk size, so re-chunking a trimmed image reproduces the original
    // chunks exactly, while re-chunking a padded one would grow the image by a
    // chunk every trip through a device. The verifier above has already proven
    // the length fits, links and all.
    ScriptHeader header{};
    std::memcpy(&header, raw.constData(), sizeof(header));
    const qint64 links =
        header.version >= SCRIPT_VERSION_FRAMES ? qint64(header.links) * qint64(sizeof(ScriptLink)) : 0;
    out.image = raw.left(int(sizeof(ScriptHeader) + header.code_bytes + links));
    return out;
}

bool computeExtraction(const CommsChannelRow &row, SectionAlignment alignment,
                       int messageLengthBytes, ExtractionFields *out, QString *reason)
{
    auto fail = [&](const QString &why) {
        if (reason)
            *reason = why;
        return false;
    };

    const bool ieee = row.dbcType == int(DbcType::IEEE754);
    const int bitLen = ieee ? 32 : row.bitLength; // IEEE-754 is always 32-bit
    if (bitLen < 1 || bitLen > 64)
        return fail(QStringLiteral("bit length must be 1–64 (32 for IEEE754)"));
    if (row.startBit < 0)
        return fail(QStringLiteral("start bit must be ≥ 0"));

    // Alignment picks the byte order the whole message uses:
    // Word Swap = Intel (little-endian), Normal = Motorola (big-endian).
    const quint8 byteOrder = (alignment == SectionAlignment::WordSwap) ? 0 : 1;

    // DBC bit numbering: bit S sits at byte S/8, bit S%8 (bits 0..7 right-to-
    // left within a byte, bytes left-to-right). The START BIT IS THE SIGNAL'S
    // LSB for both byte orders; the walk ascends the bit within the byte and
    // steps to the NEXT byte (Intel / Word Swap) or the PREVIOUS byte
    // (Motorola / Normal) on each byte boundary — the same traversal the
    // firmware's engine_extract_raw / dbc_decode use. Reject any step that
    // leaves the frame.
    {
        int byteIndex = row.startBit / 8;
        int bitIndex = row.startBit % 8;
        for (int i = 0; i < bitLen; ++i) {
            if (byteIndex < 0 || byteIndex >= messageLengthBytes)
                return fail(QStringLiteral("field (start bit %1, %2 bits, %3) does not fit the "
                                           "%4-byte message")
                                .arg(row.startBit).arg(bitLen)
                                .arg(byteOrder == 0 ? QStringLiteral("Intel")
                                                    : QStringLiteral("Motorola"))
                                .arg(messageLengthBytes));
            if (++bitIndex == 8) {
                bitIndex = 0;
                byteIndex += byteOrder == 0 ? 1 : -1;
            }
        }
    }

    ExtractionFields f;
    f.startBit = quint16(row.startBit);
    f.bitLength = quint8(bitLen);
    f.byteOrder = byteOrder;
    if (ieee)
        f.valueType = SIGNAL_TYPE_FLOAT;
    else if (row.dbcType == int(DbcType::Signed))
        f.valueType = bitLen <= 8 ? SIGNAL_TYPE_INT8
                                  : bitLen <= 16 ? SIGNAL_TYPE_INT16 : SIGNAL_TYPE_INT32;
    else
        f.valueType = bitLen <= 8 ? SIGNAL_TYPE_UINT8
                                  : bitLen <= 16 ? SIGNAL_TYPE_UINT16 : SIGNAL_TYPE_UINT32;

    if (out)
        *out = f;
    return true;
}

QList<int> rowBitPositions(const CommsChannelRow &row, SectionAlignment alignment)
{
    QList<int> bits;
    const bool ieee = row.dbcType == int(DbcType::IEEE754);
    const int bitLen = ieee ? 32 : row.bitLength; // IEEE-754 is always 32-bit
    if (bitLen < 1 || bitLen > 64 || row.startBit < 0)
        return bits;
    bits.reserve(bitLen);
    const bool intel = alignment == SectionAlignment::WordSwap;
    int byteIndex = row.startBit / 8;
    int bitIndex = row.startBit % 8;
    for (int i = 0; i < bitLen; ++i) {
        const int pos = byteIndex * 8 + bitIndex;
        if (byteIndex >= 0 && pos < MAX_FRAME_BITS)
            bits.append(pos);
        if (++bitIndex == 8) {
            bitIndex = 0;
            byteIndex += intel ? 1 : -1;
        }
    }
    return bits;
}

// Stamp a section's protection tier into a message's or a relay's flags. ONE
// helper for all three emit sites — transmit, receive and relay — because three
// near-identical copies is precisely how one of them gets missed, and the one
// that was missed was the relay: a marked relay section concealed in the GUI and
// reached the device carrying nothing, so a Get read it back as ordinary and the
// next Send wrote it back that way.
//
// It reads section.protection, the FACT, and never Configuration's
// isChannelConcealed()/isChannelEditLocked(), which answer the different,
// per-viewer question "should this session be shown the detail" and are false
// for anyone holding the password. Sending from an unlocked session would then
// strip the protection off the device. This distinction has to be restated at
// every call site's expense because getting it wrong looks like a simplification.
//
// The bits are transported for ROUND-TRIP FIDELITY ONLY. As of 2.3.0 the device
// enforces nothing about them; what they buy is that a Get followed by a Send
// cannot launder a Hidden message into an ordinary one.
static void applyProtection(quint8 &flags, CommsProtection protection)
{
    flags = quint8((flags & ~MSGPROT_MASK) | commsProtectionToWire(protection));
}

// Storage data-type name (Channel::dataType / ConstantRow::dataType) -> wire
// value_type. Blank/unknown falls back to 0 (the "unset" virtual-slot marker).
static quint8 valueTypeForDataType(const QString &dataType)
{
    if (dataType == QLatin1String("boolean") || dataType == QLatin1String("u8"))
        return SIGNAL_TYPE_UINT8;
    if (dataType == QLatin1String("u16"))
        return SIGNAL_TYPE_UINT16;
    if (dataType == QLatin1String("u32"))
        return SIGNAL_TYPE_UINT32;
    if (dataType == QLatin1String("s8"))
        return SIGNAL_TYPE_INT8;
    if (dataType == QLatin1String("s16"))
        return SIGNAL_TYPE_INT16;
    if (dataType == QLatin1String("s32"))
        return SIGNAL_TYPE_INT32;
    if (dataType == QLatin1String("float"))
        return SIGNAL_TYPE_FLOAT;
    return 0;
}

// How wide a virtual value slot of this type is described as. Every generated
// channel (constant, table output, device channel) stamps the same thing, so it
// lives here rather than being spelled out at each site.
static quint8 bitLengthForValueType(quint8 vt)
{
    if (vt == SIGNAL_TYPE_UINT8 || vt == SIGNAL_TYPE_INT8)
        return 8;
    if (vt == SIGNAL_TYPE_UINT16 || vt == SIGNAL_TYPE_INT16)
        return 16;
    return 32; // u32/s32/float
}

// Reverse of valueTypeForDataType (boolean is indistinguishable from u8 on the
// wire, so a UINT8 slot reads back as "u8").
static QString dataTypeForValueType(quint8 vt)
{
    switch (vt) {
    case SIGNAL_TYPE_UINT8:  return QStringLiteral("u8");
    case SIGNAL_TYPE_UINT16: return QStringLiteral("u16");
    case SIGNAL_TYPE_UINT32: return QStringLiteral("u32");
    case SIGNAL_TYPE_INT8:   return QStringLiteral("s8");
    case SIGNAL_TYPE_INT16:  return QStringLiteral("s16");
    case SIGNAL_TYPE_INT32:  return QStringLiteral("s32");
    case SIGNAL_TYPE_FLOAT:  return QStringLiteral("float");
    default:                 return {};
    }
}

// Clip a name to the device label budget without cutting a multi-byte UTF-8
// codepoint in half. The name dialogs already refuse anything longer; this is
// the backstop for configurations saved before that limit existed.
// `budget` because there are now TWO label fields with different sizes: a
// signal's 32 bytes and a message's 18. The walk-back rule is identical, and
// duplicating it for the second field is how the two would drift.
static QByteArray clipToLabel(const QString &name, int budget = MAX_CHANNEL_NAME_BYTES)
{
    QByteArray utf8 = name.toUtf8();
    if (utf8.size() > budget) {
        // Walk back ONLY when the cut lands inside a codepoint, i.e. when the
        // first dropped byte is a continuation byte (10xxxxxx). If it is a lead
        // byte or ASCII the cut is already on a boundary and chopping would eat
        // a whole character that fits — the reason this is not just "chop while
        // the last byte is a continuation byte". That shorter form also leaves
        // the split codepoint's LEAD byte behind, which is not a shorter name
        // but an invalid string. Same test as config_transfer.cpp's config-name
        // clip; keep the two in step.
        const bool splitsCodepoint = (quint8(utf8[budget]) & 0xC0) == 0x80;
        utf8.truncate(budget);
        if (splitsCodepoint) {
            while (!utf8.isEmpty() && (quint8(utf8.back()) & 0xC0) == 0x80)
                utf8.chop(1);
            if (!utf8.isEmpty())
                utf8.chop(1); // the lead byte of the split codepoint
        }
    }
    return utf8;
}

// Writes the whole SIGNAL_LABEL_LEN-byte field (32 since the label widened from
// v15's 16): the clipped name, then NUL to the end. Both halves are sized off
// the struct rather than off a literal, so the field growing is a one-line
// change in wire_structs.h and not a hunt through here — and the memset is what
// keeps the tail of a reused stack record out of the frame.
//
// The full name also goes into `labels` at the record's index, clipped to
// `budget`: what the target keeps whole. On a CAN Triple 2.0 whose names are in
// its label store that list is what is sent (32 bytes a name) and the field is
// not; on a 1.x the field is sent and the list rides along.
static void keepLabel(QVector<QByteArray> &labels, int idx, const QByteArray &utf8)
{
    if (labels.size() <= idx)
        labels.resize(idx + 1);
    labels[idx] = utf8;
}

static void fillLabel(CanSignalConfig &sig, const QString &name, QVector<QByteArray> &labels,
                      int idx, int budget)
{
    const QByteArray utf8 = clipToLabel(name);
    std::memset(sig.label, 0, sizeof(sig.label));
    std::memcpy(sig.label, utf8.constData(), size_t(utf8.size()));
    keepLabel(labels, idx, clipToLabel(name, budget));
}

// A 32-bit identifier's upper halves, beside a CAN Triple 2.0's record
// (DeviceTables::signalMuxHigh); 0 for one of 2 bytes, which clears what an
// earlier pass may have left at the index.
static void keepMuxHigh(DeviceTables &t, int idx, quint32 id, quint32 mask)
{
    const quint32 maskHi = mask >> 16;
    const quint32 high = (maskHi << 16) | (maskHi ? (id >> 16) : 0u);
    if (high == 0 && idx >= t.signalMuxHigh.size())
        return;
    if (t.signalMuxHigh.size() <= idx)
        t.signalMuxHigh.resize(idx + 1);
    t.signalMuxHigh[idx] = high;
}

// Whether a channel's record names a message the unit receives.
static bool onReceivedMessage(const DeviceTables &t, int i)
{
    const quint16 m = sigMsgIdx(t.signalConfigs[i], t.capacity.wideMessageIndex());
    return m != SIG_MSG_NONE && int(m) < int(t.messages.size())
           && !(t.messages[m].flags & MSGFLAG_TRANSMIT);
}

quint32 signalMuxHighOf(const DeviceTables &t, int i)
{
    if (i < 0 || i >= int(t.signalConfigs.size()))
        return 0;
    if (const quint32 high = t.signalMuxHigh.value(i); high != 0)
        return high;
    // A CAN Triple's record: a received channel's spare room. On a CAN Triple
    // 2.0's the same bits are its message index's top bits and the bit that
    // keeps a channel, and a transmitted channel's tx_source is its source.
    if (t.capacity.isCanTriple2() || !onReceivedMessage(t, i))
        return 0;
    const CanSignalConfig &s = t.signalConfigs[i];
    const quint16 maskHi = sigRxMuxMaskHi(s);
    return maskHi ? (quint32(maskHi) << 16) | s.tx_source : 0u;
}

SelectorWidthCheck checkSelectorWidth(const CompoundIdentifier &ident, const DeviceCapacity &target,
                                      bool transmit)
{
    SelectorWidthCheck c;
    const quint32 maskHi = ident.idMask >> 16;
    if (maskHi == 0 || target.selector32())
        return c;
    const QString mask =
        compoundBytesText(ident.idMask, compoundSelectorBytes(ident.id, ident.idMask));
    c.error = true;
    if (target.isCanTriple2()) {
        c.text = QStringLiteral("identifier mask %1 is wider than 2 bytes, which this target "
                                "firmware does not compare — a CAN Triple 2.0 does from firmware "
                                "2.0.6 (File > Target Firmware)")
                     .arg(mask);
        return c;
    }
    if (transmit) {
        c.text = QStringLiteral("identifier mask %1 is wider than 2 bytes: a CAN Triple transmits "
                                "identifiers of up to 2 bytes (a CAN Triple 2.0 transmits 4)")
                     .arg(mask);
        return c;
    }
    if (!muxMaskHiByDigits(quint16(maskHi))) {
        c.text = QStringLiteral("identifier mask %1: a CAN Triple compares bytes 2 and 3 of a "
                                "received identifier in whole hex digits, each 0 or F")
                     .arg(mask);
        return c;
    }
    c.error = false;
    if (!target.selector32Receive())
        c.text = QStringLiteral("identifier mask %1 is wider than 2 bytes, which a CAN Triple "
                                "compares on received messages from firmware 1.0.16 — the Send "
                                "checks the unit")
                     .arg(mask);
    return c;
}

// The unit of a record's channel, as a CAN Triple 2.0 keeps it beside the name
// (LABEL_KIND_UNIT; phase 4, step 3b): its catalogue unit, empty for none,
// clipped to a slot. Kept for every target, like the names.
static void fillUnit(QVector<QByteArray> &units, int idx, const Channel &ch)
{
    keepLabel(units, idx, ch.isValid() ? clipToLabel(ch.unit, LABEL_STORE_BYTES) : QByteArray());
}

QByteArray valueNameSlot(int signal, qint32 value, const QString &name)
{
    ValueNameLabel v{};
    v.signal = quint16(qBound(0, signal, 0xFFFF));
    v.value = value;
    const QByteArray utf8 = clipToLabel(name, VALUE_NAME_BYTES);
    std::memcpy(v.name, utf8.constData(), size_t(utf8.size()));
    return QByteArray(reinterpret_cast<const char *>(&v), int(sizeof(v)));
}

bool readValueNameSlot(const QByteArray &slot, int *signal, qint32 *value, QString *name)
{
    if (slot.size() < int(sizeof(ValueNameLabel)))
        return false;
    ValueNameLabel v;
    std::memcpy(&v, slot.constData(), sizeof(v));
    const QString text = QString::fromUtf8(v.name, int(qstrnlen(v.name, sizeof(v.name))));
    if (text.isEmpty())
        return false;
    if (signal)
        *signal = int(v.signal);
    if (value)
        *value = v.value;
    if (name)
        *name = text;
    return true;
}

// The same for a MESSAGE's name, into the narrower field (store v18). Written
// for every message including a concealed one: the device already holds that
// message's id, timing and every channel label belonging to it, so withholding
// the name would cost a Get its names without making the device disclose less.
// See protocol.h.
//
// A section the user never named stores EMPTY rather than the generated
// "Receive 0x640", so that mapFromDevice can tell "no name" from "a name that
// happens to look generated" and fall through to its own naming rules — which
// include the concealing-name rule that must not print an id.
static void fillMessageLabel(CanMessageConfig &msg, const QString &name,
                             QVector<QByteArray> &labels, int idx, int budget)
{
    const QByteArray utf8 = clipToLabel(name.trimmed(), MAX_MESSAGE_NAME_BYTES);
    std::memset(msg.label, 0, sizeof(msg.label));
    std::memcpy(msg.label, utf8.constData(), size_t(utf8.size()));
    keepLabel(labels, idx, clipToLabel(name.trimmed(), budget));
}

// And back. The field is NUL-PADDED rather than NUL-terminated — a name that
// fills it exactly leaves no terminator — so the length is bounded by the field
// and handed to fromUtf8 instead of leaving it to look for a zero that need not
// be there.
//
// Empty for a message whose author never named it, which is the answer the
// caller wants: it separates "the device stored no name" from "a name that
// happens to look generated", and lets the older rules run untouched in the
// first case — including the concealing-name rule that must not print a CAN id.
// The relay table's copy. A separate overload rather than a template because
// the two records share nothing but the field, and one line of duplication is
// cheaper to read than a template over two unrelated structs.
static void fillRelayLabel(RelayConfig &rl, const QString &name, QVector<QByteArray> &labels,
                           int idx, int budget)
{
    const QByteArray utf8 = clipToLabel(name.trimmed(), MAX_MESSAGE_NAME_BYTES);
    std::memset(rl.label, 0, sizeof(rl.label));
    std::memcpy(rl.label, utf8.constData(), size_t(utf8.size()));
    keepLabel(labels, idx, clipToLabel(name.trimmed(), budget));
}

static QString nameFromLabel(const char *field, int size)
{
    int len = 0;
    while (len < size && field[len] != '\0')
        ++len;
    return QString::fromUtf8(field, len).trimmed();
}

// A record's stored name: the label store's, when a Get read one (a CAN Triple
// 2.0 keeps its names apart, and its records' fields then come back empty),
// else the record's own field.
static QString storedName(const QVector<QByteArray> &labels, int idx, const char *field, int size)
{
    if (idx >= 0 && idx < labels.size() && !labels[idx].isEmpty())
        return QString::fromUtf8(labels[idx]).trimmed();
    return nameFromLabel(field, size);
}

// The document's handle for a message: its bus and its name, lower-cased. Used
// by both directions of the condition mapping, so the two cannot disagree about
// what counts as the same message. Deliberately the same shape as
// sectionNameIdentity below, which the Get reconciliation pass already uses.
QString messageRefKey(int bus, const QString &name)
{
    return QStringLiteral("%1/%2").arg(bus).arg(name.trimmed().toLower());
}

// A section name longer than the device label is CLIPPED, and says so. Silence
// would be the worst of both worlds: the name survives a Get, but as a
// different name than the one on screen, and nothing ever mentioned it. The
// channel budget has warned about exactly this for as long as it has had a
// label; this is the same warning for the field that just gained one.
static void noteIfNameClipped(MappingResult &r, int busIdx, const QString &name, int budget)
{
    const QString trimmed = name.trimmed();
    const QByteArray clipped = clipToLabel(trimmed, budget);
    if (clipped.size() == trimmed.toUtf8().size())
        return;
    r.warnings.append(QStringLiteral(
        "CAN %1: message name '%2' is longer than the %3-byte device label and "
        "stores as '%4' - a Get returns the shorter name")
                          .arg(busIdx + 1)
                          .arg(trimmed)
                          .arg(budget)
                          .arg(QString::fromUtf8(clipped)));
}

// What of a Transmit CRC8 recipe `cap` cannot run, in words, or empty when it
// can run all of it: the CAN Triple 2.0's elements (the whole identifier, runs
// of frame bytes) and byte positions past 7 go only to a target that states
// them. A firmware without them skips an element it does not know and stamps a
// different checksum, silently, so the mapper refuses rather than sends it.
// Validation says the same at Check Channels, as an error per element.
static QString crc8Unsupported(const CommsSection &section, const DeviceCapacity &cap)
{
    const QString needs2 = QStringLiteral("needs a CAN Triple 2.0");
    // The checksum rule (store v26): a CAN Triple 2.0 from firmware 2.1.0.
    const QString needsRule = cap.isCanTriple2()
                                  ? QStringLiteral("needs CAN Triple 2.0 firmware 2.1.0 or later")
                                  : needs2;
    // More elements than a rule takes there: 15 in a CAN Triple's one record,
    // up to 70 on a CAN Triple 2.0 whose rules run on into more (long rules).
    if (int(section.crcElements.size()) > cap.crc8MaxElements())
        return QStringLiteral("a CRC recipe of %1 elements %2").arg(section.crcElements.size()).arg(needs2);
    if (section.crcByteLocation > cap.crc8MaxByte())
        return QStringLiteral("CRC byte location %1 %2").arg(section.crcByteLocation).arg(needs2);
    if (!cap.crc8Algorithms()) {
        if (section.crcAlgorithm != CHKALGO_CRC)
            return QStringLiteral("a %1 checksum %2")
                .arg(section.crcAlgorithm == CHKALGO_SUM ? QStringLiteral("SUM") : QStringLiteral("XOR"),
                     needsRule);
        if (section.crcWidth != 8)
            return QStringLiteral("a %1-bit checksum %2").arg(section.crcWidth).arg(needsRule);
        if (section.crcBitOffset != 0)
            return QStringLiteral("a checksum starting at bit %1 of its byte %2")
                .arg(section.crcBitOffset)
                .arg(needsRule);
        if (section.crcNegate || section.crcNibbles)
            return QStringLiteral("a negated or nibble checksum %1").arg(needsRule);
    }
    for (const CommsSection::CrcElement &el : section.crcElements) {
        if (el.type == CommsSection::CrcElement::IdAll && !cap.crc8WholeId())
            return QStringLiteral("the whole-identifier CRC element %1").arg(needs2);
        if (el.type == CommsSection::CrcElement::DataRun && !cap.crc8DataRuns())
            return QStringLiteral("a run of frame bytes in the CRC %1").arg(needs2);
        if (el.type == CommsSection::CrcElement::Data && el.value > cap.crc8MaxByte())
            return QStringLiteral("CRC element frame byte %1 %2").arg(el.value).arg(needs2);
        if ((el.type == CommsSection::CrcElement::Length
             || el.type == CommsSection::CrcElement::DataId)
            && !cap.crc8Algorithms())
            return QStringLiteral("the %1 CRC element %2")
                .arg(el.type == CommsSection::CrcElement::Length ? QStringLiteral("frame length")
                                                                  : QStringLiteral("Data ID"),
                     needsRule);
    }
    return QString();
}

// Whether a recipe names a Data ID (CRC8_ELEM_DATAID), whose sixteen IDs then
// go in a record of their own after the rule's (store v26).
static bool crc8HasDataId(const CommsSection &section)
{
    return std::any_of(section.crcElements.cbegin(), section.crcElements.cend(),
                       [](const CommsSection::CrcElement &el) {
                           return el.type == CommsSection::CrcElement::DataId;
                       });
}

// A CRC element in a record's two bytes (wire_structs.h, CRC8_ELEM_*), and back.
static void crc8Encode(const CommsSection::CrcElement &el, quint8 *type, quint8 *value)
{
    if (el.type == CommsSection::CrcElement::DataRun) {
        *type = quint8(CRC8_ELEM_DATA_RUN | (el.value & CRC8_RUN_FIRST_MASK));
        *value = quint8(el.last & CRC8_RUN_LAST_MASK);
    } else if (el.type == CommsSection::CrcElement::IdAll) {
        *type = CRC8_ELEM_ID_ALL;
        *value = quint8((qBound(0, el.value, 4) & CRC8_IDALL_BYTES_MASK)
                        | (el.lsbFirst ? CRC8_IDALL_LSB_FIRST : 0));
    } else if (el.type == CommsSection::CrcElement::Length) {
        *type = CRC8_ELEM_LENGTH;
        *value = 0;
    } else if (el.type == CommsSection::CrcElement::DataId) {
        *type = CRC8_ELEM_DATAID;
        *value = quint8((el.value & CRC8_DATAID_BYTE_MASK) | (el.highNibble ? CRC8_DATAID_HIGH : 0));
    } else {
        *type = quint8(el.type);
        *value = quint8(el.value & 0xFF);
    }
}

static CommsSection::CrcElement crc8Decode(quint8 t, quint8 v)
{
    CommsSection::CrcElement el;
    if ((t & CRC8_ELEM_RUN_MASK) == CRC8_ELEM_DATA_RUN) {
        el.type = CommsSection::CrcElement::DataRun;
        el.value = t & CRC8_RUN_FIRST_MASK;
        el.last = v & CRC8_RUN_LAST_MASK;
    } else if (t == CRC8_ELEM_ID_ALL) {
        el.type = CommsSection::CrcElement::IdAll;
        el.value = qMin(int(v & CRC8_IDALL_BYTES_MASK), 4);
        el.lsbFirst = (v & CRC8_IDALL_LSB_FIRST) != 0;
    } else if (t == CRC8_ELEM_LENGTH) {
        el.type = CommsSection::CrcElement::Length;
        el.value = 0;
    } else if (t == CRC8_ELEM_DATAID) {
        el.type = CommsSection::CrcElement::DataId;
        el.value = v & CRC8_DATAID_BYTE_MASK;
        el.highNibble = (v & CRC8_DATAID_HIGH) != 0;
    } else {
        el.type = t == CRC8_ELEM_ID    ? CommsSection::CrcElement::Id
                  : t == CRC8_ELEM_RAW ? CommsSection::CrcElement::Raw
                                       : CommsSection::CrcElement::Data;
        el.value = v;
    }
    return el;
}

// The records a CRC8 rule of `elements` elements takes on `cap`: one, or where
// a record holds 8 (crc8LongRules, a CAN Triple 2.0 from its store v22), one
// per 8 of them.
static int crc8RecordsFor(int elements, const DeviceCapacity &cap, bool dataId = false)
{
    // A Data ID list (store v26) is one record more, the rule's last.
    const int list = (dataId && cap.crc8Algorithms()) ? 1 : 0;
    if (!cap.crc8LongRules() || elements <= CRC8_V2_RECORD_ELEMENTS)
        return 1 + list;
    return (elements + CRC8_V2_RECORD_ELEMENTS - 1) / CRC8_V2_RECORD_ELEMENTS + list;
}

// A rule's records, appended to `out`: its own (`head`'s fields, the whole
// rule's element count and its first elements), then in the long form a record
// per CRC8_V2_RECORD_ELEMENTS more, flagged CRC8FLAG_CONTINUATION alone, with
// the rule's message and the count it holds (wire_structs.h, LONG RULES). The
// short form is one record of up to CRC8_MAX_ELEMENTS; a longer rule never
// reaches it (crc8Unsupported, validation), and would be cut to it here.
static void appendCrc8Rule(QVector<Crc8Config> *out, Crc8Config head, const QVector<quint8> &types,
                           const QVector<quint8> &values, bool longForm)
{
    const int n = qMin(int(types.size()), longForm ? CRC8_MAX_RULE_ELEMENTS : CRC8_MAX_ELEMENTS);
    const int per = longForm ? CRC8_V2_RECORD_ELEMENTS : CRC8_MAX_ELEMENTS;
    head.element_count = quint8(n);
    for (int e = 0; e < CRC8_MAX_ELEMENTS; ++e)
        head.elem_type[e] = head.elem_value[e] = 0;
    for (int e = 0; e < qMin(n, per); ++e) {
        head.elem_type[e] = types[e];
        head.elem_value[e] = values[e];
    }
    out->append(head);
    for (int first = per; first < n; first += per) {
        Crc8Config more{};
        more.msg_idx = head.msg_idx;
        more.flags = CRC8FLAG_CONTINUATION;
        const int held = qMin(per, n - first);
        more.element_count = quint8(held);
        for (int k = 0; k < held; ++k) {
            more.elem_type[k] = types[first + k];
            more.elem_value[k] = values[first + k];
        }
        out->append(more);
    }
}

// The elements of the rule whose own record is records[at]: from it and, in the
// long form, the continuation records after it. False when those do not add up
// (one missing, or not this rule's continuation): what was read comes back,
// which is all that can be said of it.
static bool crc8RuleElements(const QVector<Crc8Config> &records, int at, bool longForm,
                             QVector<quint8> *types, QVector<quint8> *values)
{
    types->clear();
    values->clear();
    const Crc8Config &head = records.at(at);
    const int per = longForm ? CRC8_V2_RECORD_ELEMENTS : CRC8_MAX_ELEMENTS;
    const int total = qMin(int(head.element_count),
                           longForm ? CRC8_MAX_RULE_ELEMENTS : CRC8_MAX_ELEMENTS);
    for (int e = 0; e < qMin(total, per); ++e) {
        types->append(head.elem_type[e]);
        values->append(head.elem_value[e]);
    }
    for (int k = 1, first = per; first < total; ++k, first += per) {
        const int held = qMin(per, total - first);
        if (at + k >= records.size())
            return false;
        const Crc8Config &more = records.at(at + k);
        if (more.flags != CRC8FLAG_CONTINUATION || more.msg_idx != head.msg_idx
            || more.element_count != held)
            return false;
        for (int e = 0; e < held; ++e) {
            types->append(more.elem_type[e]);
            values->append(more.elem_value[e]);
        }
    }
    return true;
}

// Notes text into the label store's slots (LABEL_KIND_NOTE): UTF-8, cut at
// 16 KB on a character's boundary, LABEL_STORE_BYTES a slot, the last
// zero-padded. And back: the slots joined, to the first zero byte.
static QVector<QByteArray> noteSlotsOf(const QString &notes)
{
    QByteArray bytes = notes.toUtf8();
    const int most = LABEL_NOTE_SLOTS_MAX * LABEL_STORE_BYTES;
    if (bytes.size() > most) {
        int cut = most;
        while (cut > 0 && (quint8(bytes[cut]) & 0xC0) == 0x80)
            --cut; // never inside a character
        bytes.truncate(cut);
    }
    QVector<QByteArray> out;
    for (int at = 0; at < bytes.size(); at += LABEL_STORE_BYTES) {
        QByteArray slot = bytes.mid(at, LABEL_STORE_BYTES);
        slot.append(LABEL_STORE_BYTES - int(slot.size()), '\0');
        out.append(slot);
    }
    return out;
}

static QString notesOfSlots(const QVector<QByteArray> &noteSlots)
{
    QByteArray bytes;
    for (const QByteArray &slot : noteSlots)
        bytes += slot.left(LABEL_STORE_BYTES).leftJustified(LABEL_STORE_BYTES, '\0');
    const int end = int(bytes.indexOf('\0'));
    return QString::fromUtf8(end < 0 ? bytes : bytes.left(end));
}

MappingResult mapToDevice(const Configuration &config)
{
    MappingResult r;
    const ChannelCatalog &catalog = config.catalog();

    // The capacity the tables are sized against travels with them. Every
    // "table is full" and every channel-slot bound below is judged against
    // these rather than against this build's MAX_* constants, so a document
    // targeting a differently sized firmware maps against THAT firmware's
    // numbers — the constants are only what builtIn() says a firmware without
    // a report holds.
    const DeviceCapacity &cap = config.capacity();
    r.tables.capacity = cap;
    // The longest names the target keeps whole: 32 bytes on a CAN Triple 2.0
    // whose names are in its label store, the 1.x fields' 31 and 17 otherwise.
    const int sigLabelBudget = cap.channelNameBytes();
    const int msgLabelBudget = cap.messageNameBytes();
    // The message index in the target's form: twelve bits on a CAN Triple 2.0
    // that takes a plan, nine everywhere else (wire_structs.h, SIG_MSG_HI_*).
    const bool wide = cap.wideMessageIndex();
    // Each table's limit. On a target that takes a plan it is the table's
    // ceiling, and the budget below decides the rest (the end of this function);
    // elsewhere it is the table's capacity.
    const int maxMessages = cap.limitOf(DeviceTable::Messages);
    const int maxSignals = cap.limitOf(DeviceTable::Signals);
    const int maxMath = cap.limitOf(DeviceTable::Math);
    const int maxConditions = cap.limitOf(DeviceTable::Conditions);
    const int maxCounters = cap.limitOf(DeviceTable::Counters);
    const int maxTimers = cap.limitOf(DeviceTable::Timers);
    const int maxConstants = cap.limitOf(DeviceTable::Constants);
    const int maxRelays = cap.limitOf(DeviceTable::Relays);
    const int maxTables2x16 = cap.limitOf(DeviceTable::Tables2x16Def);
    const int maxTables8x8 = cap.limitOf(DeviceTable::Tables8x8Def);
    const int maxTableDefs = cap.limitOf(DeviceTable::TableDefs);
    const int maxTableChunks = cap.limitOf(DeviceTable::TableData);
    const int maxIntegrators = cap.limitOf(DeviceTable::Integrators);
    const int maxPid = cap.limitOf(DeviceTable::Pid);
    const int maxCrc8 = cap.limitOf(DeviceTable::Crc8);

    // Device labels are MAX_CHANNEL_NAME_BYTES UTF-8 bytes — 31, since the
    // record's label went back to 32 bytes with the capacity expansion (it was
    // 15 while v15 had it at 16). Distinct channels whose names truncate
    // identically would collide on read-back. Only reachable for configurations
    // saved before the name dialogs enforced the limit — the editors refuse
    // longer names now, and a file written under the 15-byte budget is
    // comfortably inside the 31-byte one, so widening the label can only ever
    // silence one of these warnings, never raise a new one.
    //
    // The budget is a BYTE count, not a character count: the dialogs cap typing
    // at 31 characters, but one non-ASCII character is 2-4 UTF-8 bytes, so a
    // legal-looking 31-character name can still overrun the label. That is the
    // case this check exists for.
    // Triggered transmit, deferred. A message names its User Condition by the
    // condition's OUTPUT CHANNEL, but the wire wants the condition's INDEX, and
    // the index does not exist yet: messages are mapped here at the top and the
    // condition table is built several hundred lines below. Rather than guess
    // the numbering twice — the condition loop skips inactive and malformed rows,
    // so predicting it would mean duplicating those rules and getting them to
    // stay duplicated — each transmit message parks what it wants here and the
    // bindings are resolved once the real indices are known.
    struct PendingTrigger {
        int msgIdx;
        QString conditionChannel;
        QString where;
    };
    QList<PendingTrigger> pendingTriggers;
    // The same for a message options record (store v26) whose `source` names a
    // User Condition (On Event, by its output channel) or a receive message
    // (On Receipt, by bus and section name): resolved once both are numbered.
    struct PendingOption {
        int optIdx;
        bool event;   // On Event: a condition; otherwise On Receipt: a message
        QString name; // the condition's output channel, or the message's name
        int bus;      // On Receipt: 1..3
        QString where;
    };
    QList<PendingOption> pendingOptions;
    const int maxOptions = cap.limitOf(DeviceTable::MsgOptions);

    // (bus, lower-cased section name) -> the message index it landed at, for the
    // "was received" / "was transmitted" comparisons a User Condition can carry.
    //
    // Bus AND name, because a name alone is not unique across buses and a
    // cross-bus match would let a section on CAN 2 answer for one on CAN 1 —
    // the hazard sectionNameIdentity already documents. Lower-cased, because
    // every other name comparison in the document is case-insensitive.
    //
    // A duplicate name within one bus resolves to the FIRST section, which is
    // the same rule the device applies to two receive rows sharing a CAN ID.
    // Validation reports the ambiguity rather than this silently picking.
    QHash<QString, int> messageIndexByBusName;
    // The diagnostic request addresses' receive messages, one per bus, format
    // and identifier ("bus:extended:id"), however many answers share one.
    QHash<QString, int> diagAddresses;

    QHash<QByteArray, QString> truncatedLabels;
    auto checkLabelCollision = [&](const QString &channelName) {
        const QByteArray label = clipToLabel(channelName, sigLabelBudget);
        if (label.size() != channelName.toUtf8().size())
            r.warnings.append(QStringLiteral(
                "channel '%1' is longer than the %2-byte device label and stores as '%3' — "
                "rename it to keep the name through a read-back")
                .arg(channelName).arg(sigLabelBudget).arg(QString::fromUtf8(label)));
        const QByteArray key = label.toLower();
        const QString existing = truncatedLabels.value(key);
        if (existing.isEmpty())
            truncatedLabels.insert(key, channelName);
        else if (existing.compare(channelName, Qt::CaseInsensitive) != 0)
            r.warnings.append(QStringLiteral(
                "channels '%1' and '%2' share the same %3-byte device label — rename one "
                "or read-back will merge them")
                .arg(existing, channelName).arg(sigLabelBudget));
    };

    // channel name (lower) -> allocated signal index
    auto signalFor = [&](const QString &channelName, bool *created = nullptr) -> int {
        const QString key = channelName.toLower();
        const auto it = r.channelToSignal.constFind(key);
        if (it != r.channelToSignal.constEnd()) {
            if (created)
                *created = false;
            return *it;
        }
        checkLabelCollision(channelName);
        const int idx = r.tables.signalConfigs.size();
        CanSignalConfig sig{};
        // virtual until a comms row claims it; byte order irrelevant while so
        sigSetHeader(sig, SIG_MSG_NONE, 0, 1, wide);
        sig.factor = 1.0f;
        sig.offset = 0.0f;
        const Channel ch = catalog.findByName(channelName);
        sig.min_val = float(ch.isValid() ? ch.minValue : -1e9);
        sig.max_val = float(ch.isValid() ? ch.maxValue : 1e9);
        fillLabel(sig, channelName, r.tables.signalLabels, idx, sigLabelBudget);
        fillUnit(r.tables.unitLabels, idx, ch);
        r.tables.signalConfigs.append(sig);
        r.channelToSignal.insert(key, idx);
        r.signalToChannel.insert(idx, channelName);
        if (created)
            *created = true;
        return idx;
    };


    for (int busIdx = 0; busIdx < 3; ++busIdx) {
        const BusConfig &busCfg = config.bus[busIdx];
        // Messages on an Off bus upload deactivated (no MSGFLAG_ACTIVE): the
        // stopped bus wouldn't run them anyway, and a later Get must not
        // mistake them for evidence that the bus is on.
        const bool busOn = busCfg.enabled;
        if (!busOn && std::any_of(busCfg.sections.cbegin(), busCfg.sections.cend(),
                                  [](const CommsSection &s) {
                                      return s.device != SectionDevice::Off;
                                  }))
            r.warnings.append(QStringLiteral(
                "CAN %1 mode is Off — its messages upload deactivated").arg(busIdx + 1));
        for (const CommsSection &section : busCfg.sections) {
            const QString where = QStringLiteral("CAN %1 · %2").arg(busIdx + 1).arg(section.name);
            if (section.device == SectionDevice::Off)
                continue;
            if (section.isTransmit()) {
                if (r.tables.messages.size() >= maxMessages) {
                    r.errors.append(QStringLiteral("%1: device message table is full (%2)")
                                        .arg(where).arg(maxMessages));
                    continue;
                }
                CanMessageConfig msg{};
                msg.can_id = section.baseAddress;
                msg.flags = (busOn ? MSGFLAG_ACTIVE : 0) | MSGFLAG_TRANSMIT;
                if (section.extended)
                    msg.flags |= MSGFLAG_EXTENDED;
                if (section.fd)
                    msg.flags |= MSGFLAG_FD;
                // v10: compound transmit cadence — Sequential sends one variant
                // per period (round-robin); Batch (default) sends all each period.
                if (section.compound && section.compoundTxMode == CompoundTxMode::Sequential)
                    msg.flags |= MSGFLAG_TX_SEQUENTIAL;
                applyProtection(msg.flags, section.protection);
                // The one surviving byte of the retired per-message key, written
                // zero. Value-initialised above, so this only says so on purpose
                // — the firmware scrubs it on the way in, and a field that is
                // only usually zero stops being reserved.
                // v16: WHICH OF THE FOUR DOCUMENT PASSWORDS GUARDS THIS MESSAGE, as a
                // slot number. 0 for an unmarked message, and 0 too for a marked one
                // whose key is not one of the four - which validation refuses before a
                // Send gets here, so reaching it means the document is already wrong
                // and the honest wire value is "no password" rather than a made-up one.
                msg.password_slot =
                    quint8(config.commsPasswordSlotFor(section.messageKey));
                noteIfNameClipped(r, busIdx, section.name, msgLabelBudget);
                fillMessageLabel(msg, section.name, r.tables.messageLabels,
                                 int(r.tables.messages.size()), msgLabelBudget);
                // Cyclic until the resolve pass below says otherwise. Naming the
                // sentinel rather than leaning on the zero-init matters: 0 is a
                // perfectly good condition index, and a message that ended up
                // with tx_trigger_cond = 0 and no flag would read back from a
                // device as "triggered on condition 1" the moment anything set
                // the flag by accident.
                msg.tx_trigger_cond = TX_TRIGGER_COND_NONE;
                // The bit rate switch (MSGTX_NO_BRS): off only for a CAN FD
                // frame, and only where the target honours it. Check Channels
                // refuses it anywhere else, so a Send never gets here with it off
                // for a target that would ignore it.
                msg.tx_trigger_flags =
                    (section.fd && !section.brs && cap.brsPerMessage()) ? MSGTX_NO_BRS : 0;
                // Sent by the device script alone: never due on its own, so no
                // trigger is resolved for it. Only to a target that knows the
                // bit — an older one would send the message on its period.
                // A message sent on a change, an event or receipt (store v26) is
                // none of these: its options record says how (below).
                if (section.isDiagAnswer()) {
                    // A diagnostic answer (2.1.0): never due on its own; its
                    // responder record, below, says what brings it.
                    if (cap.diagResponder())
                        msg.tx_trigger_flags |= MSGTX_DIAG_RESPONSE;
                    else
                        r.errors.append(QStringLiteral(
                            "%1: answering diagnostic requests needs a CAN Triple 2.0 with "
                            "firmware 2.1.0 or later (see File > Target Firmware)").arg(where));
                } else if (section.txMode != CommsSection::TxMode::Standard) {
                    // nothing here: the record is a plain one, its option decides
                } else if (section.scriptSent) {
                    if (cap.scriptFrames())
                        msg.tx_trigger_flags |= MSGTX_SCRIPT_ONLY;
                    else
                        r.errors.append(QStringLiteral(
                            "%1: sent by the device script, which this configuration's target "
                            "does not do (a CAN Triple 2.0 on firmware 2.0.12 or later)")
                                            .arg(where));
                } else if (!section.cyclic) {
                    if (section.transmitCondition.isEmpty()) {
                        // Refused rather than silently sent as cyclic. The
                        // section says "only transmit on a condition" and names
                        // none; mapping it to a message that transmits
                        // CONTINUOUSLY is the one outcome the author certainly
                        // did not ask for.
                        r.errors.append(QStringLiteral(
                            "%1: Triggered transmit with no User Condition selected").arg(where));
                    } else {
                        pendingTriggers.append({r.tables.messages.size(),
                                                section.transmitCondition, where});
                    }
                }
                msg.src_bus = quint8(busIdx + 1);
                // A diagnostic answer's frame is cut into the transport's frames
                // however long it is, so up to 64 bytes on a classic bus too.
                msg.dlc = quint8(qBound(0, section.messageLengthBytes,
                                        (section.fd || section.isDiagAnswer()) ? 64 : 8));
                // An explicit period (set on Get) is authoritative and survives
                // the round-trip exactly; otherwise derive it from the rate.
                // The 5 ms floor is the device's own: the transmit scheduler
                // runs 5 ms slots (ENGINE_TX_SERVICE_MS), so 200 Hz is the
                // fastest a message can actually be honoured at.
                const int rate = qBound(1, section.transmitRateHz, 200);
                msg.period_ms = section.transmitPeriodMs > 0
                                    ? quint16(qBound(5, section.transmitPeriodMs, 65535))
                                    : quint16(qMax(5, 1000 / rate));
                // On Change: the period is its heartbeat, and 0 none.
                if (section.txMode == CommsSection::TxMode::OnChange && !section.txHeartbeat)
                    msg.period_ms = 0;
                const int msgIdx = r.tables.messages.size();
                messageIndexByBusName.insert(messageRefKey(busIdx + 1, section.name),
                                             msgIdx);
                r.messageToSection.insert(msgIdx, section.name.trimmed());
                r.tables.messages.append(msg);

                // A DIAGNOSTIC ANSWER (store v26, firmware 2.1.0): a responder
                // record binding the message to the request it answers, and the
                // request's addresses as receive messages flagged
                // MSGRX_DIAG_REQUEST, one per bus, format and identifier however
                // many answers share it (every PID of an ECU arrives on 0x7E0).
                if (section.isDiagAnswer() && cap.diagResponder()) {
                    const auto addressIdx = [&](quint32 id) -> int {
                        const QString key = QStringLiteral("%1:%2:%3")
                                                .arg(busIdx + 1)
                                                .arg(section.extended ? 1 : 0)
                                                .arg(id);
                        const auto it = diagAddresses.constFind(key);
                        if (it != diagAddresses.constEnd())
                            return it.value();
                        if (r.tables.messages.size() >= maxMessages) {
                            r.errors.append(QStringLiteral("%1: device message table is full (%2)")
                                                .arg(where).arg(maxMessages));
                            return -1;
                        }
                        CanMessageConfig rq{};
                        rq.can_id = id & (section.extended ? 0x1FFFFFFFu : 0x7FFu);
                        rq.flags = (busOn ? MSGFLAG_ACTIVE : 0)
                                   | (section.extended ? MSGFLAG_EXTENDED : 0);
                        rq.src_bus = quint8(busIdx + 1);
                        rq.dlc = 8;
                        rq.tx_trigger_cond = TX_TRIGGER_COND_NONE;
                        rq.tx_trigger_flags = MSGRX_DIAG_REQUEST;
                        const int idx = r.tables.messages.size();
                        fillMessageLabel(rq,
                                         QStringLiteral("Diagnostic request 0x%1")
                                             .arg(QString::number(rq.can_id, 16).toUpper()),
                                         r.tables.messageLabels, idx, msgLabelBudget);
                        r.tables.messages.append(rq);
                        diagAddresses.insert(key, idx);
                        return idx;
                    };
                    const int physical = addressIdx(section.diagRequestAddress);
                    const int functional =
                        section.diagFunctional ? addressIdx(section.diagFunctionalAddress) : -2;
                    if (r.tables.uds.size() >= cap.limitOf(DeviceTable::Uds)) {
                        r.errors.append(QStringLiteral("%1: device UDS table is full (%2)")
                                            .arg(where).arg(cap.limitOf(DeviceTable::Uds)));
                    } else if (physical >= 0 && functional != -1) {
                        UdsConfig uc{};
                        uc.request_msg = quint16(physical);
                        uc.functional_msg = functional >= 0 ? quint16(functional) : SIG_MSG_NONE;
                        uc.response_msg = quint16(msgIdx);
                        uc.status_signal_idx = SIG_MSG_NONE;
                        if (!section.diagCountChannel.isEmpty()) {
                            const int count = signalFor(section.diagCountChannel);
                            if (count >= maxSignals)
                                r.errors.append(QStringLiteral("%1: device signal table is full (%2)")
                                                    .arg(where).arg(maxSignals));
                            else
                                uc.status_signal_idx = quint16(count);
                        }
                        uc.flags = UDSFLAG_ACTIVE | UDSFLAG_RESPONDER
                                   | (section.diagPadByte >= 0 ? UDSFLAG_PAD : 0);
                        uc.pad_byte = quint8(qBound(0, section.diagPadByte, 255));
                        const QByteArray request = section.diagRequest.left(DIAG_REQUEST_MAX);
                        const QByteArray fixed =
                            section.diagFixed.left(UDS_REQUEST_MAX - int(request.size()));
                        uc.request_len = quint8(request.size());
                        uc.reserved = quint8(fixed.size());
                        memcpy(uc.request, request.constData(), size_t(request.size()));
                        memcpy(uc.request + request.size(), fixed.constData(), size_t(fixed.size()));
                        r.tables.uds.append(uc);
                    }
                }

                // THE GATEWAY'S FUNCTIONS (store v26, firmware 2.1.0): how the
                // message goes beyond Cyclic and Triggered, and its alive
                // counter, in a message options record bound to it by index —
                // appended right behind it, so the table is in msg_idx order
                // as the unit wants it.
                if (section.hasMessageOptions()) {
                    using Mode = CommsSection::TxMode;
                    const bool moded = section.txMode != Mode::Standard;
                    if ((moded && !cap.txModes()) || (section.counterEnabled && !cap.aliveCounters())) {
                        r.errors.append(QStringLiteral(
                            "%1: %2 needs a CAN Triple 2.0 with firmware 2.1.0 or later (see "
                            "File > Target Firmware)")
                                            .arg(where,
                                                 !moded ? QStringLiteral("an alive counter")
                                                 : section.txMode == Mode::OnChange
                                                     ? QStringLiteral("sending on a change")
                                                 : section.txMode == Mode::OnEvent
                                                     ? QStringLiteral("sending on an event")
                                                     : QStringLiteral("sending on receipt")));
                    } else if (r.tables.msgOptions.size() >= maxOptions) {
                        r.errors.append(QStringLiteral("%1: device message options table is full (%2)")
                                            .arg(where).arg(maxOptions));
                    } else {
                        MessageOptionConfig o{};
                        o.msg_idx = quint16(msgIdx);
                        o.flags = MSGOPT_ACTIVE;
                        o.source = 0xFFFF;
                        o.dest_signal_idx = SIG_MSG_NONE;
                        o.tx_mode = section.txMode == Mode::OnChange    ? TXMODE_ON_CHANGE
                                    : section.txMode == Mode::OnEvent   ? TXMODE_ON_EVENT
                                    : section.txMode == Mode::OnReceipt ? TXMODE_ON_RECEIPT
                                                                        : TXMODE_NONE;
                        o.gap_ms = quint16(qBound(0, section.txGapMs, 65535));
                        o.repeats = quint8(qBound(1, section.txRepeats, 255));
                        if (section.txMode == Mode::OnReceipt && section.txKeepLength)
                            o.flags |= MSGOPT_KEEP_LENGTH;
                        if (section.counterEnabled) {
                            // In the section's byte order, as its channels are.
                            o.flags |= MSGOPT_COUNTER;
                            if (section.alignment == SectionAlignment::Normal)
                                o.flags |= MSGOPT_COUNTER_MOTOROLA;
                            o.counter_start = quint16(qBound(0, section.counterStartBit, 511));
                            o.counter_bits = quint8(qBound(1, section.counterBits, MSGOPT_COUNTER_BITS_MAX));
                            o.counter_min = quint16(qBound(0, section.counterMin, 0xFFFF));
                            o.counter_max = quint16(qBound(0, section.counterMax, 0xFFFF));
                            o.counter_step = quint8(qBound(1, section.counterStep, 255));
                            if (!section.counterChannel.isEmpty()) {
                                // The unit writes the value each frame went
                                // with: generated, like a CRC8 rule's channel.
                                const int dest = signalFor(section.counterChannel);
                                if (dest >= maxSignals)
                                    r.errors.append(QStringLiteral("%1: device signal table is full (%2)")
                                                        .arg(where).arg(maxSignals));
                                else
                                    o.dest_signal_idx = quint16(dest);
                            }
                        }
                        const int optIdx = int(r.tables.msgOptions.size());
                        if (section.txMode == Mode::OnEvent) {
                            if (section.transmitCondition.isEmpty())
                                r.errors.append(QStringLiteral(
                                    "%1: On Event transmit with no User Condition selected").arg(where));
                            else
                                pendingOptions.append({optIdx, true, section.transmitCondition, 0, where});
                        } else if (section.txMode == Mode::OnReceipt) {
                            if (section.txSourceBus < 1 || section.txSourceBus > 3
                                || section.txSourceMessage.trimmed().isEmpty())
                                r.errors.append(QStringLiteral(
                                    "%1: On Receipt transmit with no received message selected").arg(where));
                            else
                                pendingOptions.append({optIdx, false, section.txSourceMessage,
                                                       section.txSourceBus, where});
                        }
                        r.tables.msgOptions.append(o);
                    }
                }

                // Transmit CRC8: the section's checksum recipe becomes one
                // Crc8Config bound to the message record just appended — emitted
                // here, inside the message walk, because msgIdx is the binding
                // and nowhere else knows it. The section is otherwise an
                // ordinary transmit message (isTransmit() is true for it, so
                // the channel/compound/routing paths below apply unchanged);
                // this block adds only the stamp.
                if (section.isCrc8()) {
                    // The records this rule takes: one, or on a target whose
                    // records hold 8 elements, one per 8 of them.
                    const bool dataId = crc8HasDataId(section);
                    const int crcRecords =
                        crc8RecordsFor(int(section.crcElements.size()), cap, dataId);
                    if (r.tables.crc8.size() + crcRecords > maxCrc8) {
                        r.errors.append(QStringLiteral("%1: device CRC8 table is full (%2)")
                                            .arg(where).arg(maxCrc8));
                    } else if (section.crcChannel.isEmpty()) {
                        // The editor refuses to close without a CRC channel, so
                        // this is a hand-edited .ct3. Mapping it anyway would
                        // mean dest SIG_MSG_NONE — the device stamps the frame
                        // and publishes nothing, silently — and a silent
                        // divergence from what every editor-built section does
                        // is worth a refusal that says why.
                        r.errors.append(QStringLiteral(
                            "%1: no CRC channel — the checksum needs a channel to publish to")
                                            .arg(where));
                    } else if (const QString what = crc8Unsupported(section, cap);
                               !what.isEmpty()) {
                        r.errors.append(QStringLiteral("%1: %2").arg(where, what));
                    } else {
                        // The CRC channel's value slot. The DEVICE writes it (the
                        // composer publishes each stamped frame's checksum there),
                        // so it goes through the same allocator a receive row
                        // uses: the slot lands in signalToChannel and the monitor
                        // can watch the wire's checksum like any other channel.
                        const int destIdx = signalFor(section.crcChannel);
                        if (destIdx >= maxSignals) {
                            r.errors.append(QStringLiteral(
                                "%1: device signal table is full (%2)")
                                                .arg(where).arg(maxSignals));
                        } else {
                            Crc8Config cc{};
                            cc.msg_idx = quint16(msgIdx);
                            cc.dest_signal_idx = quint16(destIdx);
                            cc.byte_location = quint8(qBound(0, section.crcByteLocation, 63));
                            cc.polynomial = quint8(section.crcPolynomial & 0xFF);
                            cc.init_value = quint8(section.crcInitValue & 0xFF);
                            cc.final_xor = quint8(section.crcFinalXor & 0xFF);
                            // ALWAYS ACTIVE, even on an Off bus — the message's
                            // own ACTIVE flag is the on/off switch (an
                            // un-composed frame is never stamped), and !ACTIVE
                            // must stay free to mean "empty slot" on read-back.
                            // See the crc8 table's comment in device_mapper.h.
                            cc.flags = CRC8FLAG_ACTIVE;
                            if (section.crcRefIn)
                                cc.flags |= CRC8FLAG_REF_IN;
                            if (section.crcRefOut)
                                cc.flags |= CRC8FLAG_REF_OUT;
                            // THE CHECKSUM RULE (store v26): the algorithm, its
                            // width and high bytes, where its LSB is, and in the
                            // section's byte order, as a channel's. Only to a
                            // target that runs it (crc8Unsupported refused the
                            // rest); every other target's record ends before
                            // these bytes, and takes the CRC-8 at byte_location
                            // they leave zero.
                            if (cap.crc8Algorithms()) {
                                const int width = section.crcAlgorithm == CHKALGO_CRC
                                                      ? (section.crcWidth > 8 ? 16 : 8)
                                                      : qBound(4, section.crcWidth, 16);
                                cc.algo_width = chkAlgoWidth(quint8(section.crcAlgorithm),
                                                             quint8(width == 8 ? 0 : width));
                                cc.poly_hi = quint8((section.crcPolynomial >> 8) & 0xFF);
                                cc.init_hi = quint8((section.crcInitValue >> 8) & 0xFF);
                                cc.xor_hi = quint8((section.crcFinalXor >> 8) & 0xFF);
                                cc.start_bit = quint16(qBound(0, section.crcByteLocation, 63) * 8
                                                       + qBound(0, section.crcBitOffset, 7));
                                if (section.alignment == SectionAlignment::Normal)
                                    cc.flags |= CHKFLAG_MOTOROLA;
                                if (section.crcNegate)
                                    cc.flags |= CHKFLAG_NEGATE;
                                if (section.crcNibbles)
                                    cc.flags |= CHKFLAG_NIBBLES;
                                if (dataId)
                                    cc.flags |= CHKFLAG_DATAID;
                            }
                            // The elements, in the target's record form: one
                            // record of up to CRC8_MAX_ELEMENTS, or on a CAN
                            // Triple 2.0 whose records hold 8 (store v22) the
                            // rule's record and a continuation record per 8
                            // more, up to CRC8_MAX_RULE_ELEMENTS
                            // (appendCrc8Rule). Zero is a real spelling: nothing
                            // feeds the register, so the stamp is the constant
                            // init/final-XOR transform — the engine's element
                            // loop simply runs no iterations. The editor can
                            // build one (Element Count 0) and the validator
                            // warns about it; the mapper transports it
                            // faithfully. Tails past each record's count stay
                            // zero, so a reused slot cannot leak a longer
                            // recipe's leftovers into a Verify comparison.
                            const int n = int(section.crcElements.size());
                            QVector<quint8> types(n), values(n);
                            for (int e = 0; e < n; ++e)
                                crc8Encode(section.crcElements.at(e), &types[e], &values[e]);
                            appendCrc8Rule(&r.tables.crc8, cc, types, values,
                                           cap.crc8LongRules());
                            // The Data ID list, the rule's last record: the IDs
                            // for counter values 0..7 in its element types and
                            // 8..15 in its values (the 2.0's protocol.h, "THE
                            // CHECKSUM RULE"). Missing IDs are 0.
                            if (cc.flags & CHKFLAG_DATAID) {
                                Crc8Config ids{};
                                ids.msg_idx = cc.msg_idx;
                                ids.flags = CRC8FLAG_CONTINUATION | CHKFLAG_DATAID;
                                for (int k = 0; k < CRC8_DATAID_COUNT; ++k) {
                                    const quint8 id = quint8(section.crcDataIds.value(k, 0) & 0xFF);
                                    if (k < CRC8_V2_RECORD_ELEMENTS)
                                        ids.elem_type[k] = id;
                                    else
                                        ids.elem_value[k - CRC8_V2_RECORD_ELEMENTS] = id;
                                }
                                r.tables.crc8.append(ids);
                            }
                        }
                    }
                }

                // Emit one transmit signal, optionally mux-gated (compound). The
                // composer reads its channel's value slot (unit_type/unit_val)
                // and, for compound, writes muxId/muxMask into each variant frame.
                auto emitTxSignal = [&](const CommsChannelRow &row, quint8 muxOffset,
                                        quint32 muxId, quint32 muxMask) {
                    ExtractionFields fields;
                    QString reason;
                    if (!computeExtraction(row, section.alignment, section.messageLengthBytes,
                                           &fields, &reason)) {
                        r.errors.append(QStringLiteral("%1 · %2: %3")
                                            .arg(where, row.channelName, reason));
                        return;
                    }
                    // Canonical value slot for the channel (created virtual if
                    // nothing generates it yet), read by the TX composer.
                    const int sourceIdx = signalFor(row.channelName);
                    if (r.tables.signalConfigs.size() >= maxSignals || sourceIdx >= maxSignals) {
                        r.errors.append(QStringLiteral("%1: device signal table is full (%2)")
                                            .arg(where).arg(maxSignals));
                        return;
                    }
                    const Channel ch = catalog.findByName(row.channelName);
                    CanSignalConfig sig{};
                    // belongs to this (transmit) message
                    sigSetHeader(sig, quint16(msgIdx), fields.byteOrder, 1, wide);
                    // The ONE place the model's polarity meets the wire's. The
                    // row says "clamp" because that is the box the user ticks;
                    // the record says "wrap" because a zero bit has to mean the
                    // behaviour every configuration written before it had.
                    sigSetTxWrap(sig, !row.clampToRange);
                    sigSetBits(sig, fields.startBit, fields.bitLength, fields.valueType,
                               0 /* scaling is fully in factor/offset */, muxOffset);
                    // Receive reads physical = raw x factor + offset; transmit
                    // packs raw = (physical + offset) / factor. Both directions
                    // ADD the offset, in channel units - see comms_types.h.
                    sig.factor = float(row.dbcFactor);
                    sig.offset = float(row.dbcOffset);
                    sig.min_val = float(ch.isValid() ? ch.minValue : -1e9);
                    sig.max_val = float(ch.isValid() ? ch.maxValue : 1e9);
                    sig.default_value = float(row.defaultValue); // preserved so Send→Get round-trips
                    sig.mux_id = quint16(muxId);
                    sig.mux_mask = quint16(muxMask);
                    // The value slot the composer reads to pack this field
                    // ("source index + 1"; 0 would mean this signal's own slot).
                    sig.tx_source = quint16(sourceIdx + 1);
                    // A 32-bit identifier's upper halves, beside the record on a
                    // CAN Triple 2.0 (checkSelectorWidth refused one on anything
                    // that transmits 2 bytes).
                    keepMuxHigh(r.tables, int(r.tables.signalConfigs.size()), muxId, muxMask);
                    fillLabel(sig, row.channelName, r.tables.signalLabels,
                              int(r.tables.signalConfigs.size()), sigLabelBudget);
                    fillUnit(r.tables.unitLabels, int(r.tables.signalConfigs.size()), ch);
                    r.tables.signalConfigs.append(sig);
                };

                // Non-compound: section.rows are the message's signals. Compound:
                // channels live only inside identifiers; each identifier's rows
                // are gated and written into that identifier's variant frame.
                if (!section.compound)
                    for (const CommsChannelRow &row : section.rows)
                        emitTxSignal(row, 0, 0, 0);
                if (section.compound) {
                    // Distinct selectors this section actually emits, keyed the
                    // way the firmware's collectMuxIdentifiers keys them
                    // (offset + mask + MASKED id). Its MAX_TX_MUX_IDS cap is
                    // silent — variants past it are stored and never appear on
                    // the wire — so exceeding it must be reported here, from
                    // the same count the device will arrive at.
                    QList<QPair<quint64, quint32>> selectors; // (offset, mask), masked id
                    for (const CompoundIdentifier &ident : section.identifiers) {
                        // Wider than the target compares: refused rather than
                        // truncated, which would zero the mask's upper half and
                        // gate on less than was asked.
                        const SelectorWidthCheck width = checkSelectorWidth(ident, cap, true);
                        if (width.error) {
                            r.errors.append(QStringLiteral("%1: %2").arg(where, width.text));
                            continue;
                        }
                        if (ident.idMask == 0) {
                            r.warnings.append(QStringLiteral(
                                "%1: compound identifier %2 has a zero mask; its %3 channel(s) "
                                "cannot be transmitted as a distinct variant — skipped")
                                    .arg(where)
                                    .arg(compoundBytesText(ident.id, compoundSelectorBytes(ident.id, 0)))
                                    .arg(ident.rows.size()));
                            continue;
                        }
                        if (!ident.rows.isEmpty() || ident.configured) {
                            // Counted when it reaches the wire format, which a
                            // channel-less identifier now does too — it emits a
                            // selector-only signal below, and the device collects
                            // that exactly like any other.
                            const QPair<quint64, quint32> sel{
                                (quint64(quint8(ident.byteOffset)) << 32) | quint64(ident.idMask),
                                ident.id & ident.idMask};
                            if (!selectors.contains(sel))
                                selectors.append(sel);
                        }
                        if (ident.rows.isEmpty()) {
                            // A variant whose whole content is its selector — a
                            // request or ping frame, where the ID byte IS the
                            // message. The device infers a compound message's
                            // variants by walking its SIGNALS, so an identifier
                            // with nothing bound to it used to infer nothing and
                            // never went out. One selector-only signal declares
                            // it; the composer packs no bits for it, so the frame
                            // carries its selector over a zeroed payload.
                            //
                            // Gated on `configured`: the editor hands out
                            // identifier SLOTS, and an untouched slot is not a
                            // sub-message somebody wants on the bus every period.
                            if (!ident.configured)
                                continue;
                            if (r.tables.signalConfigs.size() >= maxSignals) {
                                r.errors.append(
                                    QStringLiteral("%1: device signal table is full (%2)")
                                        .arg(where).arg(maxSignals));
                                continue;
                            }
                            CanSignalConfig sel{};
                            // Same rule computeExtraction applies (line 122): WordSwap is
                            // Intel, Normal is Motorola. It packs nothing, so this
                            // only matters because Get reads a message's alignment
                            // back off its signals.
                            const quint8 selOrder =
                                (section.alignment == SectionAlignment::WordSwap) ? 0 : 1;
                            sigSetHeader(sel, quint16(msgIdx), selOrder, 1, wide);
                            sigSetSelectorOnly(sel, true);
                            // Width is a formality — nothing is packed from it —
                            // but a zero-length field is not a legal record, and
                            // the mux byte offset has to ride in the bits word.
                            sigSetBits(sel, 0, 1, SIGNAL_TYPE_UINT8, 0, quint8(ident.byteOffset));
                            sel.factor = 1.0f;
                            sel.mux_id = quint16(ident.id);
                            sel.mux_mask = quint16(ident.idMask);
                            keepMuxHigh(r.tables, int(r.tables.signalConfigs.size()), ident.id,
                                        ident.idMask);
                            // No label: it names no channel, and Get recognises
                            // it by the flag rather than by anything written here.
                            r.tables.signalConfigs.append(sel);
                            continue;
                        }
                        for (const CommsChannelRow &row : ident.rows)
                            emitTxSignal(row, quint8(ident.byteOffset), ident.id, ident.idMask);
                    }
                    if (selectors.size() > MAX_TX_MUX_IDS)
                        r.warnings.append(QStringLiteral(
                            "%1: %2 compound identifiers, but the firmware transmits only "
                            "the first %3 — the rest are sent to the device and never "
                            "appear on the wire")
                                .arg(where)
                                .arg(selectors.size())
                                .arg(MAX_TX_MUX_IDS));
                }
                continue;
            }
            if (section.isRelay()) {
                // v11: message relay — a masked-ID gateway rule, not a message.
                if (r.tables.relays.size() >= maxRelays) {
                    r.errors.append(QStringLiteral("%1: device relay table is full (%2)")
                                        .arg(where).arg(maxRelays));
                    continue;
                }
                RelayConfig rl{};
                rl.address = section.baseAddress;
                rl.bitmask = section.relayBitmask;
                rl.flags = busOn ? RELAYFLAG_ACTIVE : 0;
                if (section.extended)
                    rl.flags |= RELAYFLAG_EXTENDED;
                if (section.relayInvert)
                    rl.flags |= RELAYFLAG_INVERT;
                // Relays carry the tier too, in the same top two bits of their
                // own flags byte (RELAYFLAG_* only ever used bits 0-2). Without
                // this a marked relay concealed in the GUI, reached the device
                // bare, and came back from a Get as an ordinary relay — the
                // laundering the transport exists to prevent, on the one section
                // kind that had been left out of it.
                applyProtection(rl.flags, section.protection);
                rl.src_bus = quint8(busIdx + 1);
                // Never forward back onto the source bus — mask that bit out.
                rl.forward_bus_mask = quint8(section.routeBusMask & 0x7 & ~(1 << busIdx));
                // store v18: a relay is a section in the list like any other,
                // and its name travels on the same terms as a message's.
                noteIfNameClipped(r, busIdx, section.name, msgLabelBudget);
                fillRelayLabel(rl, section.name, r.tables.relayLabels, int(r.tables.relays.size()),
                               msgLabelBudget);
                r.tables.relays.append(rl);
                continue;
            }
            if (r.tables.messages.size() >= maxMessages) {
                r.errors.append(QStringLiteral("%1: device message table is full (%2)")
                                    .arg(where).arg(maxMessages));
                continue;
            }

            // A UDS REQUEST (a CAN Triple 2.0 from its store v23) is two message
            // records and a UdsConfig. The request is a transmit message timed
            // as any (cyclic or triggered), flagged MSGTX_UDS_REQUEST, whose bytes
            // are the record's, built here; the response is the receive message
            // below with the response's identifier, flagged MSGRX_UDS_RESPONSE,
            // and the section's rows decode it. The section's name is the
            // request's, and names the response in a condition's message terms.
            // A request that awaits no response (Tester Present) keeps its
            // response message all the same — the ECU's flow control for a
            // multi-frame request arrives on it — and its record says so
            // (UDSFLAG_NO_RESPONSE). One ECU answers every request on one
            // identifier, so response messages may share one: the unit's
            // transport tells the responses apart by the request in flight.
            const auto udsRecordFor = [&](int requestIdx, int responseIdx) {
                UdsConfig uc{};
                uc.request_msg = quint16(requestIdx);
                uc.response_msg = responseIdx < 0 ? SIG_MSG_NONE : quint16(responseIdx);
                uc.status_signal_idx = SIG_MSG_NONE;
                if (!section.udsResultChannel.isEmpty()) {
                    const int statusIdx = signalFor(section.udsResultChannel);
                    if (statusIdx >= maxSignals)
                        r.errors.append(QStringLiteral("%1: device signal table is full (%2)")
                                            .arg(where).arg(maxSignals));
                    else
                        uc.status_signal_idx = quint16(statusIdx);
                }
                uc.timeout_ms = quint16(qBound(1, section.udsTimeoutMs, 65535));
                uc.pending_ms = quint16(qBound(1, section.udsPendingMs, 65535));
                uc.response_max = quint16(qBound(1, section.messageLengthBytes, UDS_RESPONSE_MAX));
                uc.flags = UDSFLAG_ACTIVE | (section.udsPadByte >= 0 ? UDSFLAG_PAD : 0)
                           | (section.udsAwaitResponse ? 0 : UDSFLAG_NO_RESPONSE);
                uc.pad_byte = quint8(qBound(0, section.udsPadByte, 255));
                uc.block_size = quint8(qBound(0, section.udsBlockSize, 255));
                uc.st_min = quint8(qBound(0, section.udsStMin, 127));
                const QByteArray bytes = section.udsRequest.left(UDS_REQUEST_MAX);
                uc.request_len = quint8(bytes.size());
                memcpy(uc.request, bytes.constData(), size_t(bytes.size()));
                return uc;
            };
            int udsRequestIdx = -1;
            if (section.isUds()) {
                if (!cap.udsRequests()) {
                    r.errors.append(QStringLiteral(
                        "%1: the target firmware makes no UDS requests (a CAN Triple 2.0 with "
                        "firmware 2.0.4 or later does; see File > Target Firmware)").arg(where));
                    continue;
                }
                if (r.tables.messages.size() + 1 >= maxMessages) {
                    r.errors.append(QStringLiteral("%1: device message table is full (%2)")
                                        .arg(where).arg(maxMessages));
                    continue;
                }
                if (r.tables.uds.size() >= cap.limitOf(DeviceTable::Uds)) {
                    r.errors.append(QStringLiteral("%1: device UDS table is full (%2)")
                                        .arg(where).arg(cap.limitOf(DeviceTable::Uds)));
                    continue;
                }
                CanMessageConfig req{};
                req.can_id = section.baseAddress;
                req.flags = (busOn ? MSGFLAG_ACTIVE : 0) | MSGFLAG_TRANSMIT;
                if (section.extended)
                    req.flags |= MSGFLAG_EXTENDED;
                if (section.fd)
                    req.flags |= MSGFLAG_FD;
                applyProtection(req.flags, section.protection);
                req.password_slot = quint8(config.commsPasswordSlotFor(section.messageKey));
                req.src_bus = quint8(busIdx + 1);
                req.dlc = 8; /* not read: the record's bytes are the request */
                req.tx_trigger_cond = TX_TRIGGER_COND_NONE;
                req.tx_trigger_flags = MSGTX_UDS_REQUEST
                                       | ((section.fd && !section.brs && cap.brsPerMessage())
                                              ? MSGTX_NO_BRS
                                              : 0);
                if (!section.cyclic) {
                    if (section.transmitCondition.isEmpty())
                        r.errors.append(QStringLiteral(
                            "%1: Triggered request with no User Condition selected").arg(where));
                    else
                        pendingTriggers.append({r.tables.messages.size(),
                                                section.transmitCondition, where});
                }
                const int rate = qBound(1, section.transmitRateHz, 200);
                req.period_ms = section.transmitPeriodMs > 0
                                    ? quint16(qBound(5, section.transmitPeriodMs, 65535))
                                    : quint16(qMax(5, 1000 / rate));
                udsRequestIdx = r.tables.messages.size();
                noteIfNameClipped(r, busIdx, section.name, msgLabelBudget);
                fillMessageLabel(req, section.name, r.tables.messageLabels, udsRequestIdx,
                                 msgLabelBudget);
                r.messageToSection.insert(udsRequestIdx, section.name.trimmed());
                r.tables.messages.append(req);

                // Its channels over the request's bytes (2.1.0): transmit
                // signals bound to the request message, as a transmit
                // message's are to it, laid out over the request's bytes in the
                // section's byte order; the unit packs them as it goes.
                if (!section.udsRequestRows.isEmpty() && !cap.udsRequestChannels())
                    r.errors.append(QStringLiteral(
                        "%1: channels in a UDS request need a CAN Triple 2.0 with firmware 2.1.0 "
                        "or later (see File > Target Firmware)").arg(where));
                else
                    for (const CommsChannelRow &row : section.udsRequestRows) {
                        ExtractionFields fields;
                        QString reason;
                        if (!computeExtraction(row, section.alignment, int(section.udsRequest.size()),
                                               &fields, &reason)) {
                            r.errors.append(QStringLiteral("%1 · %2: %3")
                                                .arg(where, row.channelName, reason));
                            continue;
                        }
                        const int sourceIdx = signalFor(row.channelName);
                        if (r.tables.signalConfigs.size() >= maxSignals || sourceIdx >= maxSignals) {
                            r.errors.append(QStringLiteral("%1: device signal table is full (%2)")
                                                .arg(where).arg(maxSignals));
                            continue;
                        }
                        const Channel ch = catalog.findByName(row.channelName);
                        CanSignalConfig sig{};
                        sigSetHeader(sig, quint16(udsRequestIdx), fields.byteOrder, 1, wide);
                        sigSetTxWrap(sig, !row.clampToRange);
                        sigSetBits(sig, fields.startBit, fields.bitLength, fields.valueType, 0, 0);
                        // raw = (physical + offset) / factor, as every transmit row.
                        sig.factor = float(row.dbcFactor);
                        sig.offset = float(row.dbcOffset);
                        sig.min_val = float(ch.isValid() ? ch.minValue : -1e9);
                        sig.max_val = float(ch.isValid() ? ch.maxValue : 1e9);
                        sig.default_value = float(row.defaultValue);
                        sig.tx_source = quint16(sourceIdx + 1);
                        keepMuxHigh(r.tables, int(r.tables.signalConfigs.size()), 0, 0);
                        fillLabel(sig, row.channelName, r.tables.signalLabels,
                                  int(r.tables.signalConfigs.size()), sigLabelBudget);
                        fillUnit(r.tables.unitLabels, int(r.tables.signalConfigs.size()), ch);
                        r.tables.signalConfigs.append(sig);
                    }
            }

            CanMessageConfig msg{};
            msg.can_id = section.isUds() ? section.udsResponseAddress : section.baseAddress;
            msg.flags = busOn ? MSGFLAG_ACTIVE : 0;
            if (section.extended)
                msg.flags |= MSGFLAG_EXTENDED;
            if (section.fd)
                msg.flags |= MSGFLAG_FD;
            if (section.routeEnable) {
                msg.flags |= MSGFLAG_ROUTING;
                msg.route_bus_mask = quint8(section.routeBusMask & 0x7);
            }
            // Same helper as the transmit branch above, and the same reasoning.
            applyProtection(msg.flags, section.protection);
            // v16: WHICH OF THE FOUR DOCUMENT PASSWORDS GUARDS THIS MESSAGE, as a
            // slot number. 0 for an unmarked message, and 0 too for a marked one
            // whose key is not one of the four - which validation refuses before a
            // Send gets here, so reaching it means the document is already wrong
            // and the honest wire value is "no password" rather than a made-up one.
            msg.password_slot =
                quint8(config.commsPasswordSlotFor(section.messageKey));
            noteIfNameClipped(r, busIdx, section.name, msgLabelBudget);
            fillMessageLabel(msg, section.name, r.tables.messageLabels,
                             int(r.tables.messages.size()), msgLabelBudget);
            // A receive message has no trigger, and says so rather than leaving
            // the sentinel to the zero-init — see the transmit branch.
            msg.tx_trigger_cond = TX_TRIGGER_COND_NONE;
            msg.tx_trigger_flags = section.isUds() ? MSGRX_UDS_RESPONSE : 0;
            msg.src_bus = quint8(busIdx + 1);
            msg.dlc = section.isUds() ? 8
                                      : quint8(qBound(0, section.messageLengthBytes,
                                                      section.fd ? 64 : 8));
            // period_ms doubles as the receive timeout: signals revert to their
            // defaults after this long without a frame. 0 disables the feature
            // (the "Default value on timeout" box is unchecked or timeout is 0).
            msg.period_ms = (section.defaultValueOnTimeout && section.receiveTimeoutMs > 0)
                                ? quint16(qBound(0, section.receiveTimeoutMs, 65535))
                                : 0;
            const int msgIdx = r.tables.messages.size();
            messageIndexByBusName.insert(messageRefKey(busIdx + 1, section.name), msgIdx);
            r.messageToSection.insert(msgIdx, section.name.trimmed());
            r.tables.messages.append(msg);

            // The UDS record, now that both messages have their indices.
            if (section.isUds())
                r.tables.uds.append(udsRecordFor(udsRequestIdx, msgIdx));

            // A RECEIVED IDENTIFIER'S MASK (store v26, firmware 2.1.0): a
            // message options record says the message takes every identifier
            // that matches its own where the mask has a 1, and where the
            // identifier's other bits go — right behind the message, as the
            // transmit branch's.
            if (section.hasMessageOptions()) {
                if (!cap.rxIdMask()) {
                    r.errors.append(QStringLiteral(
                        "%1: receiving a range of identifiers under a mask needs a CAN Triple 2.0 "
                        "with firmware 2.1.0 or later (see File > Target Firmware)").arg(where));
                } else if (r.tables.msgOptions.size() >= maxOptions) {
                    r.errors.append(QStringLiteral("%1: device message options table is full (%2)")
                                        .arg(where).arg(maxOptions));
                } else {
                    MessageOptionConfig o{};
                    o.msg_idx = quint16(msgIdx);
                    o.flags = MSGOPT_ACTIVE | MSGOPT_ID_MASK;
                    o.source = 0xFFFF;
                    o.id_mask = section.rxIdMask & 0x1FFFFFFFu;
                    o.dest_signal_idx = SIG_MSG_NONE;
                    if (!section.rxIdChannel.isEmpty()) {
                        const int dest = signalFor(section.rxIdChannel);
                        if (dest >= maxSignals)
                            r.errors.append(QStringLiteral("%1: device signal table is full (%2)")
                                                .arg(where).arg(maxSignals));
                        else
                            o.dest_signal_idx = quint16(dest);
                    }
                    r.tables.msgOptions.append(o);
                }
            }

            // Emit one receive signal, optionally mux-gated (compound). muxMask
            // == 0 means always active; otherwise the firmware extracts the
            // signal only while (frame selector & muxMask) == (muxId & muxMask).
            auto emitRxSignal = [&](const CommsChannelRow &row, quint8 muxOffset,
                                    quint32 muxId, quint32 muxMask) {
                ExtractionFields fields;
                QString reason;
                if (!computeExtraction(row, section.alignment, section.messageLengthBytes,
                                       &fields, &reason)) {
                    r.errors.append(QStringLiteral("%1 · %2: %3").arg(where, row.channelName, reason));
                    return;
                }
                const Channel ch = catalog.findByName(row.channelName);
                int sigIdx;
                if (muxMask != 0) {
                    // Compound identifier signal: a distinct receive signal per
                    // identifier occurrence, so the same channel may be defined in
                    // several identifiers (each decodes under its own selector).
                    // Its value slot is the first such signal; the name resolves
                    // there for calculations/monitoring.
                    if (r.tables.signalConfigs.size() >= maxSignals) {
                        r.errors.append(QStringLiteral("%1: device signal table is full (%2)")
                                            .arg(where).arg(maxSignals));
                        return;
                    }
                    sigIdx = r.tables.signalConfigs.size();
                    r.tables.signalConfigs.append(CanSignalConfig{});
                    const QString key = row.channelName.toLower();
                    if (!r.channelToSignal.contains(key)) {
                        checkLabelCollision(row.channelName); // distinct over-long names
                        r.channelToSignal.insert(key, sigIdx);
                        r.signalToChannel.insert(sigIdx, row.channelName);
                    }
                } else {
                    bool created = false;
                    sigIdx = signalFor(row.channelName, &created);
                    if (sigIdx >= maxSignals) {
                        r.errors.append(QStringLiteral("%1: device signal table is full (%2)")
                                            .arg(where).arg(maxSignals));
                        return;
                    }
                    if (!created && sigMsgIdx(r.tables.signalConfigs[sigIdx], wide) != SIG_MSG_NONE)
                        r.warnings.append(QStringLiteral(
                            "%1 · %2: channel is already generated by another comms row; "
                            "this row overrides it").arg(where, row.channelName));
                }
                CanSignalConfig &sig = r.tables.signalConfigs[sigIdx];
                sigSetHeader(sig, quint16(msgIdx), fields.byteOrder, 1, wide);
                // Receive never wraps, and this slot may be one an earlier pass
                // created, so the bit is cleared rather than assumed clear.
                sigSetTxWrap(sig, false);
                // decimals 0: the scaling is fully expressed in factor/offset
                sigSetBits(sig, fields.startBit, fields.bitLength, fields.valueType, 0, muxOffset);
                // See the transmit branch above: the offset adds in channel
                // units in both directions.
                sig.factor = float(row.dbcFactor);
                sig.offset = float(row.dbcOffset);
                sig.min_val = float(ch.isValid() ? ch.minValue : -1e9);
                sig.max_val = float(ch.isValid() ? ch.maxValue : 1e9);
                // Physical value the firmware writes to this slot on timeout.
                sig.default_value = float(row.defaultValue);
                sig.mux_id = quint16(muxId);
                sig.mux_mask = quint16(muxMask);
                // A 32-bit identifier's upper halves (checkSelectorWidth has
                // refused one the target cannot compare): beside the record on
                // a CAN Triple 2.0, in the record's spare room on a CAN Triple
                // (1.0.16). Written, or cleared, either way: this slot may be one
                // an earlier pass gave another identifier.
                if (cap.isCanTriple2())
                    keepMuxHigh(r.tables, sigIdx, muxId, muxMask);
                else
                    sigSetRxMuxHigh(sig, quint16(muxId >> 16), quint16(muxMask >> 16));
                fillLabel(sig, row.channelName, r.tables.signalLabels, sigIdx, sigLabelBudget);
                fillUnit(r.tables.unitLabels, sigIdx, ch);
                if (!ch.isValid())
                    r.warnings.append(QStringLiteral(
                        "%1 · %2: channel not found in the catalogue; using base resolution 1")
                                          .arg(where, row.channelName));
            };

            // Non-compound: section.rows are the message's signals (all active).
            // Compound: channels live only inside identifiers (gated by each
            // identifier's byteOffset/id/mask) — section.rows is unused.
            if (!section.compound)
                for (const CommsChannelRow &row : section.rows)
                    emitRxSignal(row, 0, 0, 0);
            if (section.compound) {
                for (const CompoundIdentifier &ident : section.identifiers) {
                    const SelectorWidthCheck width = checkSelectorWidth(ident, cap, false);
                    if (width.error) {
                        r.errors.append(QStringLiteral("%1: %2").arg(where, width.text));
                        continue;
                    }
                    if (ident.idMask == 0) {
                        r.warnings.append(QStringLiteral(
                            "%1: compound identifier %2 has a zero mask; its %3 channel(s) "
                            "would always match — skipped")
                                .arg(where)
                                .arg(compoundBytesText(ident.id, compoundSelectorBytes(ident.id, 0)))
                                .arg(ident.rows.size()));
                        continue;
                    }
                    for (const CommsChannelRow &row : ident.rows)
                        emitRxSignal(row, quint8(ident.byteOffset), ident.id, ident.idMask);
                }
            }
        }
    }

    // Pre-allocate every generated output (math/condition/counter/timer/
    // integrator destination) so rows may reference each other regardless of
    // order (the
    // firmware evaluates all slots each pass; a reference sees the value with
    // one-pass delay).
    for (const MathRow &m : config.mathRows)
        if (m.active && !m.destChannel.isEmpty())
            signalFor(m.destChannel);
    for (const ConditionRow &c : config.conditionRows)
        if (c.active && !c.outputChannel.isEmpty())
            signalFor(c.outputChannel);
    for (const CounterRow &c : config.counterRows)
        if (c.active && !c.outputChannel.isEmpty())
            signalFor(c.outputChannel);
    for (const TimerRow &t : config.timerRows)
        if (t.active && !t.outputChannel.isEmpty())
            signalFor(t.outputChannel);
    for (const IntegratorRow &g : config.integratorRows)
        if (g.active && !g.outputChannel.isEmpty())
            signalFor(g.outputChannel);
    for (const PidRow &p : config.pidRows)
        if (p.active && !p.outputChannel.isEmpty())
            signalFor(p.outputChannel);
    for (const ConstantRow &c : config.constantRows)
        if (c.active && !c.name.isEmpty())
            signalFor(c.name);
    for (const LookupTable &t : config.tables)
        if (t.active && !t.outputChannel.isEmpty())
            signalFor(t.outputChannel);
    // Device channels are allocated only if the document reads them. Unlike
    // every other producer above, nothing in the configuration creates this
    // channel — the firmware does — so the trigger is a REFERENCE to it
    // anywhere, which signalFor() has already recorded by the time the rows
    // below are walked. Handled after the mapping loops, near the end of this
    // function, where the full reference set is known.

    // Math rows
    for (int i = 0; i < config.mathRows.size(); ++i) {
        const MathRow &m = config.mathRows[i];
        if (!m.active)
            continue;
        const QString where = QStringLiteral("Math %1").arg(i + 1);
        if (r.tables.math.size() >= maxMath) {
            r.errors.append(QStringLiteral("%1: device math table is full").arg(where));
            break;
        }
        // An op the target does not run (an average, MATH_OP_EMA, before a CAN
        // Triple 2.0's 2.0.12): the unit would leave the row's output alone.
        if (!cap.runsMathOp(m.op)) {
            r.errors.append(m.op == MATH_OP_EMA
                                ? QStringLiteral("%1: an exponential moving average, which this "
                                                 "configuration's target does not run (it needs a "
                                                 "CAN Triple 2.0 on firmware 2.0.12 or later)")
                                      .arg(where)
                            : (m.op >= MATH_OP_RATE && m.op <= MATH_OP_MINHOLD)
                                ? QStringLiteral("%1: %2, which this configuration's target does "
                                                 "not run (it needs a CAN Triple 2.0 on firmware "
                                                 "2.1.0 or later)")
                                      .arg(where, QString::fromLatin1(mathOpName(m.op)))
                                : QStringLiteral("%1: operation %2, which this configuration's "
                                                 "target does not run")
                                      .arg(where)
                                      .arg(m.op));
            continue;
        }
        MathConfig mc{};
        mc.op = quint8(m.op);
        mc.is_active = 1;
        auto resolveInput = [&](bool isChannel, const QString &name, double constVal,
                                quint8 &type, quint16 &idx, float &constOut) -> bool {
            if (!isChannel) {
                type = 0;
                idx = 0;
                constOut = float(constVal);
                return true;
            }
            if (name.isEmpty()) {
                r.errors.append(QStringLiteral("%1: no input channel selected").arg(where));
                return false;
            }
            // Reading a channel is always expressible: signalFor() hands back
            // its value slot, creating a virtual one holding the default if
            // nothing writes it — the same slot a transmit row reads from. The
            // math row reads that slot and leaves it alone, so this cannot
            // clash with whatever else reads or writes the channel.
            const int inputIdx = signalFor(name);
            if (inputIdx >= maxSignals) {
                r.errors.append(QStringLiteral("%1: device signal table is full (%2)")
                                    .arg(where).arg(maxSignals));
                return false;
            }
            type = 1;
            idx = quint16(inputIdx);
            constOut = 0;
            return true;
        };
        // Only the operands the op reads are resolved; the rest stay at the
        // zero-initialised defaults (const 0), which is what the engine
        // ignores and what a Get reads back.
        const int arity = mathOpArity(m.op);
        const bool okA = resolveInput(m.aIsChannel, m.aChannel, m.aConst, mc.input_a_type,
                                      mc.input_a_idx, mc.input_a_const);
        bool okB = true;
        if (arity >= 2)
            okB = resolveInput(m.bIsChannel, m.bChannel, m.bConst, mc.input_b_type,
                               mc.input_b_idx, mc.input_b_const);
        bool okC = true;
        if (arity == 3) {
            // Same resolution (and pre-allocation of a referenced channel) as
            // A/B; only the packing differs — C is four raw bytes on the wire.
            quint8 cType = 0;
            quint16 cIdx = 0;
            float cConst = 0;
            okC = resolveInput(m.cIsChannel, m.cChannel, m.cConst, cType, cIdx, cConst);
            if (okC) {
                if (cType == 1)
                    mathSetInputCSignal(mc, cIdx);
                else
                    mathSetInputCConst(mc, cConst);
            }
        }
        if (!okA || !okB || !okC)
            continue;
        if (m.destChannel.isEmpty()) {
            r.errors.append(QStringLiteral("%1: no destination channel").arg(where));
            continue;
        }
        const int destIdx = signalFor(m.destChannel);
        if (destIdx >= maxSignals) {
            r.errors.append(QStringLiteral("%1: device signal table is full").arg(where));
            continue;
        }
        mc.dest_signal_idx = quint16(destIdx);
        r.tables.math.append(mc);
    }

    // Describe a generated value slot from its data type, so a later Get can
    // recover the channel's type and decimals. Only stamps a slot no other
    // generator has typed yet: a name shared between, say, a table output and a
    // condition must not have one silently rewrite the other's type — validation
    // flags the overlap instead.
    //
    // Defined HERE, above the conditions, rather than beside the lookup tables
    // that first needed it: conditions type their output too now, and they are
    // mapped first.
    auto typeOutputSignal = [&](int destIdx, const QString &dataType, int decimals) {
        CanSignalConfig &sig = r.tables.signalConfigs[destIdx];
        if (sigValueType(sig) != 0)
            return; // already typed by another generator (overlap flagged by validation)
        const quint8 vt = valueTypeForDataType(dataType);
        if (vt != 0) {
            sigSetValueType(sig, vt);
            sigSetBitLength(sig, (vt == SIGNAL_TYPE_FLOAT)                                ? 32
                                 : (vt == SIGNAL_TYPE_UINT8 || vt == SIGNAL_TYPE_INT8)   ? 8
                                 : (vt == SIGNAL_TYPE_UINT16 || vt == SIGNAL_TYPE_INT16) ? 16
                                                                                         : 32);
        }
        sigSetDecimalPlaces(sig, int8_t(qBound(0, decimals, 8)));
    };

    // Condition rows. The output channel of each one that actually reaches the
    // device, against the index it landed at — the lookup the Triggered-transmit
    // resolve pass below needs, recorded HERE because this loop is the only
    // thing that knows which rows survived and in what order.
    //
    // No deferral is needed for the MESSAGE operands, unlike the transmit
    // trigger: every bus has been walked by the time this loop runs, so
    // messageIndexByBusName is already complete.
    QHash<QString, int> conditionIndexByOutput;
    for (int i = 0; i < config.conditionRows.size(); ++i) {
        const ConditionRow &c = config.conditionRows[i];
        if (!c.active)
            continue;
        const QString where = QStringLiteral("User Condition %1").arg(i + 1);
        if (r.tables.conditions.size() >= maxConditions) {
            r.errors.append(QStringLiteral("%1: device condition table is full").arg(where));
            break;
        }
        if (c.outputChannel.isEmpty()) {
            r.errors.append(QStringLiteral("%1: no output channel selected").arg(where));
            continue;
        }
        ConditionConfig cc{};
        // The term slots this condition does not use name no channel on a
        // unit that sizes its memory by the configuration (a CAN Triple 2.0
        // that takes a plan). Its engine makes a dependency reference for every
        // slot that names a channel, used or not, and a zeroed slot names
        // channel 0: two bytes of the unit's working memory each (four slots in
        // a condition of one comparison a side), and the condition run again
        // whenever channel 0 changes. mapExpr fills the slots in use, and a
        // Momentary's Reset side stays unused. Every other target is sent the
        // zeroed record it always has been.
        if (cap.plansTables())
            for (int t = 0; t < COND_MAX_TERMS; ++t)
                cc.set_terms[t].input_a_signal_idx = cc.reset_terms[t].input_a_signal_idx =
                    kConditionTermUnused;
        cc.flags = CONDFLAG_ACTIVE;
        if (c.mode == ConditionMode::SetReset)
            cc.flags |= CONDFLAG_SETRESET;
        cc.latch_hz = quint8(qBound(1, c.latchHz, int(COND_LATCH_MAX_HZ)));
        // Milliseconds to CENTISECONDS, rounded to nearest and clamped to what
        // a u16 can say (655.35 s). The editor's 0.01 s step means the rounding
        // never actually fires; it is here because a document can arrive from a
        // hand-edited file or an older writer.
        const auto toCs = [](int ms) {
            return quint16(qBound(0, (ms + 5) / 10, 65535));
        };
        cc.set_qualify_cs = toCs(qMax(0, c.qualifySetMs));
        cc.reset_qualify_cs = toCs(qMax(0, c.qualifyResetMs));
        // Masked to the terms that expression actually HAS. A bit standing for a
        // comparison that was deleted would qualify a term the device never
        // evaluates, and that side would wait forever for it.
        const auto termBits = [](int n) {
            return (1 << qMin(n, int(COND_MAX_TERMS))) - 1;
        };
        // ...and masked again to the comparisons that CAN honour a hold time.
        // A message operator is an EVENT: true for the single evaluation pass
        // in which the frame arrived and false on the next. A bit standing for
        // one asks the device to hold an instant for two seconds, which it can
        // never do, so that side waits forever and nothing anywhere says why.
        //
        // THE CONDITIONS EDITOR ALREADY REFUSES TO SET SUCH A BIT, and this is
        // deliberately not a duplicate of that rule. The editor only runs when
        // somebody opens a row and presses OK; a document reaches the device by
        // many other roads — a file written before that rule existed, a secure
        // package installed without ever opening the row, a readback from a
        // device configured by an older build, a firmware-update restore. All
        // of them arrive at this line. mapToDevice() is the chokepoint every
        // write-to-device path crosses, so it is where the rule actually holds;
        // the editor's copy is what keeps the on-screen tick honest while you
        // are looking at it.
        const auto timeableBits = [](const QList<ConditionTermRow> &terms) {
            int bits = 0;
            for (int t = 0; t < terms.size() && t < int(COND_MAX_TERMS); ++t)
                if (!terms[t].isMessageOp())
                    bits |= (1 << t);
            return bits;
        };
        cc.set_qualify_terms = quint8(c.qualifySetTerms & termBits(int(c.setTerms.size()))
                                      & timeableBits(c.setTerms));
        cc.reset_qualify_terms = quint8(c.qualifyResetTerms & termBits(int(c.resetTerms.size()))
                                        & timeableBits(c.resetTerms));

        // One expression into its three wire slots. Shared by Set and Reset so
        // the two can never disagree about how a term is packed; `side` is
        // carried only to name the right one in an error a user has to act on.
        const auto mapExpr = [&](const QList<ConditionTermRow> &terms,
                                 const QList<int> &joiners, const QString &side,
                                 ConditionTerm *out, quint8 *countOut,
                                 quint8 *joinersOut) -> bool {
            const int n = qMin(int(terms.size()), COND_MAX_TERMS);
            if (n < 1) {
                r.errors.append(QStringLiteral("%1: no %2 comparisons").arg(where, side));
                return false;
            }
            for (int t = 0; t < n; ++t) {
                const ConditionTermRow &tr = terms[t];
                ConditionTerm &wt = out[t];
                wt.op = quint8(tr.op);
                if (tr.isMessageOp()) {
                    // input_a is a MESSAGE index for these, and input_b is
                    // unused — left zero by the value-initialised record above,
                    // which also zeroes the whole union.
                    if (tr.aMessage.isEmpty()) {
                        r.errors.append(
                            QStringLiteral("%1 %2 comparison %3: no message selected")
                                .arg(where, side).arg(t + 1));
                        return false;
                    }
                    const auto mit = messageIndexByBusName.constFind(
                        messageRefKey(tr.aMessageBus, tr.aMessage));
                    if (mit == messageIndexByBusName.constEnd()) {
                        // Refused, not skipped. A term that silently evaluated
                        // false would leave a Set that never sets or a Reset
                        // that never clears, and the configuration would look
                        // like it had mapped cleanly.
                        r.errors.append(
                            QStringLiteral("%1 %2 comparison %3: CAN %4 has no message "
                                           "named %5")
                                .arg(where, side).arg(t + 1).arg(tr.aMessageBus)
                                .arg(tr.aMessage));
                        return false;
                    }
                    wt.input_a_signal_idx = quint16(*mit);
                    continue;
                }
                // Both sides are reads, so any named channel resolves — to a
                // virtual default-valued slot when nothing writes it. Only a
                // term left blank is unmappable: there is no value to compare.
                const auto readSlot = [&](const QString &name) -> int {
                    if (name.isEmpty()) {
                        r.errors.append(
                            QStringLiteral("%1 %2 comparison %3: no input channel selected")
                                .arg(where, side).arg(t + 1));
                        return -1;
                    }
                    const int idx = signalFor(name);
                    if (idx >= maxSignals) {
                        r.errors.append(QStringLiteral("%1: device signal table is full (%2)")
                                            .arg(where).arg(maxSignals));
                        return -1;
                    }
                    return idx;
                };
                const int idxA = readSlot(tr.aChannel);
                if (idxA < 0)
                    return false;
                wt.input_a_signal_idx = quint16(idxA);
                if (tr.bIsChannel) {
                    const int idxB = readSlot(tr.bChannel);
                    if (idxB < 0)
                        return false;
                    wt.input_b_type = 1;
                    wt.b.input_b_idx = quint16(idxB);
                } else {
                    wt.input_b_type = 0;
                    wt.b.input_b_const = float(tr.bConst);
                }
            }
            *countOut = quint8(n);
            *joinersOut = 0;
            // One joiner bit per gap; a missing entry defaults to AND.
            for (int g = 0; g + 1 < n; ++g)
                if (joiners.value(g, int(COND_JOIN_AND)) == int(COND_JOIN_OR))
                    *joinersOut |= quint8(1u << g);
            return true;
        };

        // Any unresolved term invalidates the WHOLE condition — a partially
        // built expression would evaluate to something the user never wrote.
        if (!mapExpr(c.setTerms, c.setJoiners, QStringLiteral("Set"), cc.set_terms,
                     &cc.set_count, &cc.set_joiners))
            continue;
        // The Reset half is only sent for a Set/Reset. A Momentary keeps the
        // editor's Reset expression in the document so switching modes does not
        // destroy what was typed, but the device must not see it: reset_count 0
        // is how the engine is told there is no Reset, and a Momentary has none.
        if (c.mode == ConditionMode::SetReset) {
            if (!mapExpr(c.resetTerms, c.resetJoiners, QStringLiteral("Reset"), cc.reset_terms,
                         &cc.reset_count, &cc.reset_joiners))
                continue;
        }

        const int destIdx = signalFor(c.outputChannel);
        if (destIdx >= maxSignals) {
            r.errors.append(QStringLiteral("%1: device signal table is full").arg(where));
            continue;
        }
        cc.dest_signal_idx = quint16(destIdx);
        // A User Condition's output is boolean by definition — the engine writes
        // 1.0 or 0.0 into it and nothing else ever has. Stamping the slot says
        // so on the wire, which matters for the round trip: a Get reads the type
        // back out, and an untyped slot comes home with no data type at all.
        //
        // Math, counter, timer and integrator outputs are equally untyped, and
        // deliberately so: what they produce depends on what the user configured,
        // so there is nothing for the mapper to declare. A condition is the case
        // where the type IS knowable without being declared, which is why leaving
        // this slot blank was a gap rather than a policy.
        typeOutputSignal(destIdx, QStringLiteral("boolean"), 0);
        conditionIndexByOutput.insert(c.outputChannel.toLower(), r.tables.conditions.size());
        r.tables.conditions.append(cc);
    }

    // Triggered transmit: bind each waiting message to the condition it named.
    //
    // Anything unresolved is an ERROR rather than a quiet fall back to cyclic,
    // for the reason the parking comment above gives — a message configured to
    // speak only on a condition must not become one that never stops.
    for (const PendingTrigger &pt : pendingTriggers) {
        const auto it = conditionIndexByOutput.constFind(pt.conditionChannel.toLower());
        if (it == conditionIndexByOutput.constEnd()) {
            r.errors.append(QStringLiteral(
                "%1: Triggered transmit names '%2', which is not the output of any active "
                "User Condition").arg(pt.where, pt.conditionChannel));
            continue;
        }
        CanMessageConfig &msg = r.tables.messages[pt.msgIdx];
        msg.tx_trigger_cond = quint16(*it);
        msg.tx_trigger_flags |= TXTRIG_ENABLED; // beside MSGTX_NO_BRS, which shares the byte
    }

    // The message options' sources (store v26), on the same terms: an On Event
    // message's User Condition, an On Receipt message's received message. A
    // reference that resolves to nothing is an error, never a message left to
    // send on its period instead.
    for (const PendingOption &po : pendingOptions) {
        MessageOptionConfig &o = r.tables.msgOptions[po.optIdx];
        if (po.event) {
            const auto it = conditionIndexByOutput.constFind(po.name.toLower());
            if (it == conditionIndexByOutput.constEnd())
                r.errors.append(QStringLiteral(
                    "%1: On Event transmit names '%2', which is not the output of any active "
                    "User Condition").arg(po.where, po.name));
            else
                o.source = quint16(*it);
            continue;
        }
        const auto it = messageIndexByBusName.constFind(messageRefKey(po.bus, po.name));
        if (it == messageIndexByBusName.constEnd()) {
            r.errors.append(QStringLiteral("%1: On Receipt transmit names CAN %2 '%3', which is no "
                                           "message of this configuration")
                                .arg(po.where)
                                .arg(po.bus)
                                .arg(po.name));
            continue;
        }
        const CanMessageConfig &source = r.tables.messages[*it];
        if ((source.flags & MSGFLAG_TRANSMIT) || (source.tx_trigger_flags & MSGRX_UDS_RESPONSE)) {
            // A transmit message brings no frames, and a UDS response's are the
            // transport's: the unit would forward nothing.
            r.errors.append(QStringLiteral("%1: On Receipt transmit names CAN %2 '%3', which is not "
                                           "a received message")
                                .arg(po.where)
                                .arg(po.bus)
                                .arg(po.name));
            continue;
        }
        o.source = quint16(*it);
    }

    // Resolves a boolean-input channel to a signal index (0xFFFF when empty,
    // which the device reads as "no trigger"). A named channel always resolves:
    // the trigger READS the slot, so nothing writing it yet just means the
    // trigger reads its default — the same thing that happens on the device
    // before the first frame arrives. Only a full signal table can fail.
    auto resolveBoolInput = [&](const QString &name, const QString &where,
                                const QString &label) -> quint16 {
        if (name.isEmpty())
            return SIG_MSG_NONE;
        const int idx = signalFor(name);
        if (idx >= maxSignals) {
            r.errors.append(QStringLiteral("%1: %2 channel '%3': device signal table is full (%4)")
                                .arg(where, label, name).arg(maxSignals));
            return SIG_MSG_NONE;
        }
        return quint16(idx);
    };

    // v16: THE FOUR DOCUMENT-WIDE MESSAGE PASSWORDS. Copied verbatim, empty
    // slots included — an empty slot is what CLEARS one a previous configuration
    // left on the unit, and a marked message's slot number only means anything
    // against the same four it was chosen from.
    for (int s = 1; s <= Configuration::kCommsPasswordSlots; ++s)
        r.tables.messagePasswords.key[s - 1] = quint32(config.commsPassword(s));

    // Counter rows
    for (int i = 0; i < config.counterRows.size(); ++i) {
        const CounterRow &c = config.counterRows[i];
        if (!c.active)
            continue;
        const QString where = QStringLiteral("Counter %1").arg(i + 1);
        if (r.tables.counters.size() >= maxCounters) {
            r.errors.append(QStringLiteral("%1: device counter table is full (%2)")
                                .arg(where).arg(maxCounters));
            break;
        }
        if (c.outputChannel.isEmpty()) {
            r.errors.append(QStringLiteral("%1: no output channel").arg(where));
            continue;
        }
        CounterConfig cfg{};
        // ONLY THE INPUTS THIS MODE READS are resolved. Leaving the rest at
        // SIG_MSG_NONE keeps a stale reference from a type change out of the
        // record, and out of the reference walks that would otherwise report
        // the counter as reading a channel it no longer looks at.
        //
        // This used to exclude Rate alone, which was right about Rate and wrong
        // about the other two: a Follow counter still resolved its leftover Up
        // and Down, and an Up/Down counter still resolved its leftover Follow.
        // Resolving is not free — a message that has since been deleted is an
        // ERROR here, and main_window treats any mapper error as fatal, so the
        // entire configuration could not be sent because of an input the
        // counter demonstrably does not read. A leftover Follow channel also
        // consumed a device signal slot out of the channel capacity.
        //
        // Reset and Enable are read in every mode — a rate counter can still be
        // gated and zeroed, which is most of what makes one useful.
        const bool isRate = (c.mode == COUNTER_MODE_RATE); // rate_hz / direction below

        // A MESSAGE input puts a message index where a signal index would go and
        // records its kind in input_kinds; a channel input is untouched, which is
        // why COUNTER_SRC_SIGNAL is 0 and an old record needs no migration.
        //
        // Refused rather than skipped when the message has gone, for the reason
        // a condition refuses it: an input that silently read false would leave
        // a counter that never counts, and the configuration would look as
        // though it had mapped cleanly.
        cfg.input_kinds = 0;
        const auto resolveInput = [&](const CounterSource &src, const QString &channel,
                                      const QString &side, int shift) -> quint16 {
            if (!src.isMessage())
                return resolveBoolInput(channel, where, side);
            if (src.message.isEmpty()) {
                r.errors.append(QStringLiteral("%1 %2: no message selected").arg(where, side));
                return SIG_MSG_NONE;
            }
            const auto mit =
                messageIndexByBusName.constFind(messageRefKey(src.messageBus, src.message));
            if (mit == messageIndexByBusName.constEnd()) {
                r.errors.append(QStringLiteral("%1 %2: CAN %3 has no message named %4")
                                    .arg(where, side)
                                    .arg(src.messageBus)
                                    .arg(src.message));
                return SIG_MSG_NONE;
            }
            cfg.input_kinds |= quint8(quint8(src.kind) << shift);
            return quint16(*mit);
        };

        cfg.up_signal_idx = c.readsUpDown() ? resolveInput(c.upSource, c.upChannel,
                                                           QStringLiteral("up"),
                                                           kCounterSrcShiftUp)
                                            : SIG_MSG_NONE;
        cfg.down_signal_idx = c.readsUpDown() ? resolveInput(c.downSource, c.downChannel,
                                                             QStringLiteral("down"),
                                                             kCounterSrcShiftDown)
                                              : SIG_MSG_NONE;
        // Follow keeps reading a channel: it tracks a VALUE, and a frame
        // arriving has none.
        cfg.follow_signal_idx =
            c.readsFollow() ? resolveBoolInput(c.followChannel, where, QStringLiteral("follow"))
                            : SIG_MSG_NONE;
        cfg.reset_signal_idx = resolveInput(c.resetSource, c.resetChannel,
                                            QStringLiteral("reset"), kCounterSrcShiftReset);
        cfg.enable_signal_idx = resolveInput(c.enableSource, c.enableChannel,
                                             QStringLiteral("enable"), kCounterSrcShiftEnable);
        cfg.dest_signal_idx = quint16(signalFor(c.outputChannel));
        cfg.min_value = float(c.minValue);
        cfg.max_value = float(c.maxValue);
        cfg.reset_value = float(c.resetValue);
        cfg.step = float(c.step);
        cfg.mode = quint8(c.mode == COUNTER_MODE_RATE     ? COUNTER_MODE_RATE
                          : c.mode == COUNTER_MODE_FOLLOW ? COUNTER_MODE_FOLLOW
                                                          : COUNTER_MODE_UPDOWN);
        // Zero outside rate mode so a record cannot carry a rate the editor no
        // longer shows -- a Get would otherwise read it back and resurrect it.
        cfg.rate_hz = isRate ? quint8(qBound(1, c.rateHz, COUNTER_MAX_HZ)) : quint8(0);
        cfg.flags = COUNTERFLAG_ACTIVE;
        if (isRate && c.rateCountDown)
            cfg.flags |= COUNTERFLAG_RATE_DOWN;
        if (c.rollAtLimits)
            cfg.flags |= COUNTERFLAG_ROLL;
        if (c.preserveValue)
            cfg.flags |= COUNTERFLAG_PRESERVE;
        r.tables.counters.append(cfg);
    }

    // Timer rows
    for (int i = 0; i < config.timerRows.size(); ++i) {
        const TimerRow &t = config.timerRows[i];
        if (!t.active)
            continue;
        const QString where = QStringLiteral("Timer %1").arg(i + 1);
        if (r.tables.timers.size() >= maxTimers) {
            r.errors.append(QStringLiteral("%1: device timer table is full (%2)")
                                .arg(where).arg(maxTimers));
            break;
        }
        if (t.outputChannel.isEmpty()) {
            r.errors.append(QStringLiteral("%1: no output channel").arg(where));
            continue;
        }
        // ONE TERM PER SIDE, and an EMPTY one is legal here where it is not in
        // a condition: a timer with no Stop simply never stops itself, which is
        // what an empty Stop channel always meant. Unused is spelled by an
        // out-of-range operand, the same convention the old 0xFFFF used, and
        // the device reads it as false forever.
        const auto mapTimerTerm = [&](const ConditionTermRow &tr, const QString &side,
                                      ConditionTerm *out) -> bool {
            *out = ConditionTerm{};
            out->input_a_signal_idx = kTimerTermUnused;
            const bool blank = tr.isMessageOp() ? tr.aMessage.isEmpty() : tr.aChannel.isEmpty();
            if (blank)
                return true; // unused half
            out->op = quint8(tr.op);
            if (tr.isMessageOp()) {
                const auto mit =
                    messageIndexByBusName.constFind(messageRefKey(tr.aMessageBus, tr.aMessage));
                if (mit == messageIndexByBusName.constEnd()) {
                    // Refused, not skipped, for the reason a condition refuses
                    // it: a term that silently read false would leave a timer
                    // that never starts, and the configuration would look as
                    // though it had mapped cleanly.
                    r.errors.append(QStringLiteral("%1 %2: CAN %3 has no message named %4")
                                        .arg(where, side)
                                        .arg(tr.aMessageBus)
                                        .arg(tr.aMessage));
                    return false;
                }
                out->input_a_signal_idx = quint16(*mit);
                return true;
            }
            const int idxA = signalFor(tr.aChannel);
            if (idxA >= maxSignals) {
                r.errors.append(QStringLiteral("%1: device signal table is full (%2)")
                                    .arg(where)
                                    .arg(maxSignals));
                return false;
            }
            out->input_a_signal_idx = quint16(idxA);
            if (tr.bIsChannel) {
                if (tr.bChannel.isEmpty()) {
                    r.errors.append(QStringLiteral("%1 %2: no channel to compare against")
                                        .arg(where, side));
                    return false;
                }
                const int idxB = signalFor(tr.bChannel);
                if (idxB >= maxSignals) {
                    r.errors.append(QStringLiteral("%1: device signal table is full (%2)")
                                        .arg(where)
                                        .arg(maxSignals));
                    return false;
                }
                out->input_b_type = 1;
                out->b.input_b_idx = quint16(idxB);
            } else {
                out->input_b_type = 0;
                out->b.input_b_const = float(tr.bConst);
            }
            return true;
        };

        TimerConfig cfg{};
        bool termsOk = mapTimerTerm(t.startTerm, QStringLiteral("start"), &cfg.start_term);
        termsOk = mapTimerTerm(t.stopTerm, QStringLiteral("stop"), &cfg.stop_term) && termsOk;
        if (!termsOk)
            continue;
        cfg.dest_signal_idx = quint16(signalFor(t.outputChannel));
        cfg.limit_value = float(t.limitValue);
        cfg.start_value = float(t.startValue);
        cfg.stop_value = float(t.stopValue);
        cfg.flags = TIMERFLAG_ACTIVE;
        if (t.countDown)
            cfg.flags |= TIMERFLAG_COUNTDOWN;
        if (t.rollover)
            cfg.flags |= TIMERFLAG_ROLLOVER;
        if (t.setOnStart)
            cfg.flags |= TIMERFLAG_SET_ON_START;
        if (t.setOnStop)
            cfg.flags |= TIMERFLAG_SET_ON_STOP;
        r.tables.timers.append(cfg);
    }

    // Integrator rows (v16). The input side is deliberately NOT resolved with
    // resolveBoolInput: that helper returns SIG_MSG_NONE for an EMPTY name,
    // which the device reads as "no channel" — fine for a trigger, wrong here,
    // where the input is the value being accumulated. A blank channel input is
    // an error, and INTEGFLAG_CONST_INPUT (not a sentinel index) is what tells
    // the device to use the fixed value, so a blank name can never masquerade
    // as a constant.
    for (int i = 0; i < config.integratorRows.size(); ++i) {
        const IntegratorRow &g = config.integratorRows[i];
        if (!g.active)
            continue;
        const QString where = QStringLiteral("Integrator %1").arg(i + 1);
        if (r.tables.integrators.size() >= maxIntegrators) {
            r.errors.append(QStringLiteral("%1: device integrator table is full (%2)")
                                .arg(where).arg(maxIntegrators));
            break;
        }
        if (g.outputChannel.isEmpty()) {
            r.errors.append(QStringLiteral("%1: no output channel").arg(where));
            continue;
        }
        IntegratorConfig cfg{};
        cfg.flags = INTEGFLAG_ACTIVE;
        if (g.inputIsChannel) {
            if (g.inputChannel.isEmpty()) {
                r.errors.append(QStringLiteral("%1: no input channel").arg(where));
                continue;
            }
            const int inputIdx = signalFor(g.inputChannel);
            if (inputIdx >= maxSignals) {
                r.errors.append(QStringLiteral("%1: device signal table is full (%2)")
                                    .arg(where).arg(maxSignals));
                continue;
            }
            cfg.input_signal_idx = quint16(inputIdx);
        } else {
            cfg.flags |= INTEGFLAG_CONST_INPUT;
            cfg.input_signal_idx = SIG_MSG_NONE;
            cfg.input_const = float(g.inputValue);
        }
        if (g.countDown)
            cfg.flags |= INTEGFLAG_COUNT_DOWN;
        if (g.preserveValue)
            cfg.flags |= INTEGFLAG_PRESERVE;
        if (g.rollover)
            cfg.flags |= INTEGFLAG_ROLL;
        cfg.reset_signal_idx = resolveBoolInput(g.resetChannel, where, QStringLiteral("reset"));
        cfg.enable_signal_idx = resolveBoolInput(g.enableChannel, where, QStringLiteral("enable"));
        cfg.dest_signal_idx = quint16(signalFor(g.outputChannel));
        cfg.min_value = float(g.minValue);
        cfg.max_value = float(g.maxValue);
        cfg.reset_value = float(g.resetValue);
        cfg.start_value = float(g.startValue);
        cfg.rate_hz = quint8(qBound(1, g.rateHz, INTEGRATOR_MAX_HZ));
        r.tables.integrators.append(cfg);
    }

    // PID controllers (a CAN Triple 2.0 from firmware 2.1.0). Every channel but
    // the measured one and the output may be left out: a setpoint or a gain is
    // then its fixed value, and the feed-forward, enable, track and reset are
    // none (SIG_MSG_NONE), which the unit reads as the documented default. One
    // the row says is a channel and names none is an error, never a fixed 0.
    for (int i = 0; i < config.pidRows.size(); ++i) {
        const PidRow &p = config.pidRows[i];
        if (!p.active)
            continue;
        const QString where = QStringLiteral("PID Controller %1").arg(i + 1);
        if (!cap.pidControllers()) {
            r.errors.append(QStringLiteral("%1: this configuration's target does not run PID "
                                           "controllers (they need CAN Triple 2.0 firmware 2.1.0)")
                                .arg(where));
            continue;
        }
        if (r.tables.pid.size() >= maxPid) {
            r.errors.append(QStringLiteral("%1: device PID controller table is full (%2)")
                                .arg(where).arg(maxPid));
            break;
        }
        if (p.outputChannel.isEmpty()) {
            r.errors.append(QStringLiteral("%1: no output channel").arg(where));
            continue;
        }
        if (p.measureChannel.isEmpty()) {
            r.errors.append(QStringLiteral("%1: no measured channel").arg(where));
            continue;
        }
        // A setpoint or gain from a channel, or SIG_MSG_NONE for its fixed value.
        bool ok = true;
        const auto fromChannel = [&](bool isChannel, const QString &name, const QString &what) {
            if (!isChannel)
                return SIG_MSG_NONE;
            if (name.isEmpty()) {
                r.errors.append(QStringLiteral("%1: no %2 channel").arg(where, what));
                ok = false;
                return SIG_MSG_NONE;
            }
            return resolveBoolInput(name, where, what);
        };
        PidConfig cfg{};
        cfg.flags = quint8(PIDFLAG_ACTIVE | (p.derivativeOnError ? PIDFLAG_D_ON_ERROR : 0));
        cfg.measure_idx = resolveBoolInput(p.measureChannel, where, QStringLiteral("measured"));
        cfg.dest_signal_idx = quint16(signalFor(p.outputChannel));
        cfg.setpoint_idx = fromChannel(p.setpointIsChannel, p.setpointChannel,
                                       QStringLiteral("setpoint"));
        cfg.kp_idx = fromChannel(p.kpIsChannel, p.kpChannel, QStringLiteral("Kp"));
        cfg.ki_idx = fromChannel(p.kiIsChannel, p.kiChannel, QStringLiteral("Ki"));
        cfg.kd_idx = fromChannel(p.kdIsChannel, p.kdChannel, QStringLiteral("Kd"));
        if (!ok)
            continue;
        cfg.ff_idx = resolveBoolInput(p.feedForwardChannel, where, QStringLiteral("feed-forward"));
        cfg.enable_idx = resolveBoolInput(p.enableChannel, where, QStringLiteral("enable"));
        cfg.track_idx = resolveBoolInput(p.trackChannel, where, QStringLiteral("track"));
        cfg.reset_idx = resolveBoolInput(p.resetChannel, where, QStringLiteral("reset"));
        cfg.setpoint = float(p.setpointValue);
        cfg.kp = float(p.kp);
        cfg.ki = float(p.ki);
        cfg.kd = float(p.kd);
        cfg.out_min = float(p.outMin);
        cfg.out_max = float(p.outMax);
        cfg.i_min = float(p.iMin);
        cfg.i_max = float(p.iMax);
        cfg.d_filter_s = float(p.derivativeFilter);
        cfg.deadband = float(p.deadband);
        if (cfg.measure_idx == SIG_MSG_NONE || cfg.dest_signal_idx >= maxSignals)
            continue; // the signal table is full, said above
        r.tables.pid.append(cfg);
    }

    // Constant rows. Each writes a fixed value into its generated channel slot;
    // it also describes that slot (data type / decimals / range) so Get can
    // reconstruct the constant's channel definition.
    for (int i = 0; i < config.constantRows.size(); ++i) {
        const ConstantRow &k = config.constantRows[i];
        if (!k.active)
            continue;
        const QString where = QStringLiteral("Constant %1").arg(i + 1);
        if (r.tables.constants.size() >= maxConstants) {
            r.errors.append(QStringLiteral("%1: device constant table is full (%2)")
                                .arg(where).arg(maxConstants));
            break;
        }
        if (k.name.isEmpty()) {
            r.errors.append(QStringLiteral("%1: no channel name").arg(where));
            continue;
        }
        const int destIdx = signalFor(k.name);
        if (destIdx >= maxSignals) {
            r.errors.append(QStringLiteral("%1: device signal table is full").arg(where));
            continue;
        }
        CanSignalConfig &sig = r.tables.signalConfigs[destIdx];
        // A constant owns its slot: it writes it every pass. If the name is
        // already a communications signal (message-bound), the constant would
        // both overwrite that signal's live value and corrupt its extraction
        // fields below — reject rather than silently clobber.
        if (sigMsgIdx(sig, wide) != SIG_MSG_NONE) {
            r.errors.append(QStringLiteral(
                "%1: channel '%2' is already a communications signal — give the "
                "constant its own channel name").arg(where, k.name));
            continue;
        }
        // Describe the (virtual) value slot from the constant's data type so a
        // later Get recovers the channel's type/decimals. Only stamp a slot no
        // other generator has typed yet, so a name shared with a math/counter/
        // timer output doesn't rewrite that output's type (the overlap is
        // flagged by validation's duplicate-generator check instead).
        if (sigValueType(sig) == 0) {
            const quint8 vt = valueTypeForDataType(k.dataType);
            if (vt != 0) {
                sigSetValueType(sig, vt);
                sigSetBitLength(sig, bitLengthForValueType(vt));
            }
            sigSetDecimalPlaces(sig, int8_t(qBound(0, k.decimalPlaces, 8)));
        }
        ConstantConfig cc{};
        cc.dest_signal_idx = quint16(destIdx);
        cc.value = float(k.value);
        cc.is_active = 1;
        r.tables.constants.append(cc);
    }

    // Resolve a table's named output into a typed generated signal slot. Returns
    // -1 (with an error appended) if the name is empty, the table is full, or the
    // name already belongs to a communications signal.
    auto resolveTableOutput = [&](const QString &name, const QString &dataType, int decimals,
                                  const QString &where) -> int {
        if (name.isEmpty()) {
            r.errors.append(QStringLiteral("%1: no output channel name").arg(where));
            return -1;
        }
        const int destIdx = signalFor(name);
        if (destIdx >= maxSignals) {
            r.errors.append(QStringLiteral("%1: device signal table is full").arg(where));
            return -1;
        }
        if (sigMsgIdx(r.tables.signalConfigs[destIdx], wide) != SIG_MSG_NONE) {
            r.errors.append(QStringLiteral(
                "%1: channel '%2' is already a communications signal — give the table its "
                "own channel name").arg(where, name));
            return -1;
        }
        typeOutputSignal(destIdx, dataType, decimals);
        return destIdx;
    };
    // An axis READS its channel, so any named channel resolves — to a virtual
    // default-valued slot when nothing writes it yet. Only a blank axis, or a
    // full signal table, is unmappable.
    auto resolveAxis = [&](const QString &name, const QString &where, const QString &axis,
                           quint16 *idxOut) -> bool {
        if (name.isEmpty()) {
            r.errors.append(QStringLiteral("%1: no %2 axis channel").arg(where, axis));
            return false;
        }
        const int idx = signalFor(name);
        if (idx >= maxSignals) {
            r.errors.append(QStringLiteral("%1: device signal table is full (%2)")
                                .arg(where).arg(maxSignals));
            return false;
        }
        *idxOut = quint16(idx);
        return true;
    };

    // Lookup tables (Calculations > Tables). A unit that keeps tables of any
    // shape (a CAN Triple 2.0 from firmware 2.0.12) takes each as a Def and its
    // chunks, every number in its own type (lookup_table.h, packTable). Any
    // other runs a 1-axis table of up to 16 sites as a 2x16 and a 2-axis one of
    // up to 8 x 8 as an 8x8, in floats, and no 3-axis table; a larger one, or a
    // 3-axis one, is refused here, as Check Channels refuses it. The engine
    // runs the 2x16 tables before the 8x8, whatever order the list has them in;
    // tables of any shape run in it.
    const bool flexibleTables = cap.flexibleTables();
    for (int i = 0; i < config.tables.size(); ++i) {
        const LookupTable &t = config.tables[i];
        if (!t.active)
            continue;
        const QString where = QStringLiteral("Table %1").arg(i + 1);
        const int nx = t.xCount(), ny = t.yCount(), nz = t.zCount();
        if (nx < 1 || ny < 1 || nz < 1)
            continue; // empty table — nothing to send
        // The output channel's type, as the catalogue has it (Edit Custom
        // Channel), which its slot takes.
        const TableNumberType outType = tableValueType(config, t);

        if (flexibleTables) {
            const PackedTable p = packTable(config, t);
            if (!p.error.isEmpty()) {
                r.errors.append(QStringLiteral("%1: %2").arg(where, p.error));
                continue;
            }
            if (r.tables.tableDefs.size() >= maxTableDefs) {
                r.errors.append(QStringLiteral("%1: device lookup table list is full (%2)")
                                    .arg(where).arg(maxTableDefs));
                break;
            }
            const int chunks = int(p.bytes.size() / TABLE_CHUNK_BYTES);
            if (int(r.tables.tableData.size()) + chunks > maxTableChunks) {
                r.errors.append(QStringLiteral("%1: device lookup table data is full (%2 chunks)")
                                    .arg(where).arg(maxTableChunks));
                break;
            }
            quint16 xIdx = 0, yIdx = TABLE_NO_INPUT, zIdx = TABLE_NO_INPUT;
            if (!resolveAxis(t.x.channel, where, QStringLiteral("X"), &xIdx))
                continue;
            if (t.hasY() && !resolveAxis(t.y.channel, where, QStringLiteral("Y"), &yIdx))
                continue;
            if (t.hasZ() && !resolveAxis(t.z.channel, where, QStringLiteral("Z"), &zIdx))
                continue;
            const int destIdx = resolveTableOutput(t.outputChannel, outType.dataType,
                                                   outType.decimalPlaces, where);
            if (destIdx < 0)
                continue;
            // The chunks first, the Def after them: the Def names its first
            // chunk, and ConfigTransfer writes the chunks before the Defs so a
            // Send cut short never leaves a Def pointing past what landed.
            TableDef def = p.def;
            def.x_signal_idx = xIdx;
            def.y_signal_idx = t.hasY() ? yIdx : TABLE_NO_INPUT;
            def.z_signal_idx = t.hasZ() ? zIdx : TABLE_NO_INPUT;
            def.dest_signal_idx = quint16(destIdx);
            def.first_chunk = quint16(r.tables.tableData.size());
            for (int c = 0; c < chunks; ++c) {
                TableChunk chunk{};
                std::memcpy(chunk.bytes, p.bytes.constData() + c * TABLE_CHUNK_BYTES,
                            TABLE_CHUNK_BYTES);
                r.tables.tableData.append(chunk);
            }
            r.tables.tableDefs.append(def);
            continue;
        }

        if (t.hasZ()) {
            r.errors.append(QStringLiteral("%1: a 3-axis table, which this target does not run "
                                           "(it needs CAN Triple 2.0 firmware 2.0.12)")
                                .arg(where));
            continue;
        }
        if (!t.hasY()) {
            if (nx > TABLE_2X16_SITES) {
                r.errors.append(QStringLiteral("%1: %2 X sites, but this target runs a 1-axis table "
                                               "of at most %3 (more needs CAN Triple 2.0 "
                                               "firmware 2.0.12)")
                                    .arg(where).arg(nx).arg(TABLE_2X16_SITES));
                continue;
            }
            if (r.tables.tables2x16Def.size() >= maxTables2x16) {
                r.errors.append(QStringLiteral("%1: device 2x16 table is full (%2)")
                                    .arg(where).arg(maxTables2x16));
                break;
            }
            quint16 xIdx = 0;
            if (!resolveAxis(t.x.channel, where, QStringLiteral("X"), &xIdx))
                continue;
            const int destIdx = resolveTableOutput(t.outputChannel, outType.dataType,
                                                   outType.decimalPlaces, where);
            if (destIdx < 0)
                continue;
            // The definition and its outputs are appended together so the two
            // tables stay index-aligned — the device pairs them by index.
            Table2x16Def def{};
            Table2x16Out out{};
            def.x_signal_idx = xIdx;
            def.dest_signal_idx = quint16(destIdx);
            def.flags = quint8(TABLEFLAG_ACTIVE | (t.x.interp ? TABLEFLAG_X_INTERP : 0));
            def.x_count = quint8(nx);
            for (int k = 0; k < nx; ++k) {
                def.x_sites[k] = float(t.x.sites.value(k, 0.0));
                out.outputs[k] = float(t.values.value(k, 0.0));
            }
            r.tables.tables2x16Def.append(def);
            r.tables.tables2x16Out.append(out);
            continue;
        }

        if (nx > TABLE_8X8_SITES || ny > TABLE_8X8_SITES) {
            r.errors.append(QStringLiteral("%1: %2 x %3 sites, but this target runs a 2-axis table "
                                           "of at most %4 x %4 (more needs CAN Triple 2.0 "
                                           "firmware 2.0.12)")
                                .arg(where).arg(nx).arg(ny).arg(TABLE_8X8_SITES));
            continue;
        }
        if (r.tables.tables8x8Def.size() >= maxTables8x8) {
            r.errors.append(QStringLiteral("%1: device 8x8 table is full (%2)")
                                .arg(where).arg(maxTables8x8));
            break;
        }
        quint16 xIdx = 0, yIdx = 0;
        if (!resolveAxis(t.x.channel, where, QStringLiteral("X"), &xIdx))
            continue;
        if (!resolveAxis(t.y.channel, where, QStringLiteral("Y"), &yIdx))
            continue;
        const int destIdx =
            resolveTableOutput(t.outputChannel, outType.dataType, outType.decimalPlaces, where);
        if (destIdx < 0)
            continue;
        Table8x8Def def{};
        def.x_signal_idx = xIdx;
        def.y_signal_idx = yIdx;
        def.dest_signal_idx = quint16(destIdx);
        // ACTIVE lives on the Def and nowhere else: the rows carry no flags, so
        // the single record that switches the table on is the last one sent.
        def.flags = quint8(TABLEFLAG_ACTIVE | (t.x.interp ? TABLEFLAG_X_INTERP : 0)
                           | (t.y.interp ? TABLEFLAG_Y_INTERP : 0));
        def.x_count = quint8(nx);
        def.y_count = quint8(ny);
        for (int k = 0; k < nx; ++k)
            def.x_sites[k] = float(t.x.sites.value(k, 0.0));
        for (int k = 0; k < ny; ++k)
            def.y_sites[k] = float(t.y.sites.value(k, 0.0));
        // ALL EIGHT rows are appended, not just the ny in use. The device
        // addresses a grid row as t*8 + y, so a table that contributed fewer
        // would slide every later table's rows out from under their Def. The
        // unused rows are zeros, which the engine never reads (y < y_count).
        // The model's grid is strided by the table's own X width, which is
        // what places it top-left: values[y*nx + x] into v[0..nx-1] of row y.
        r.tables.tables8x8Def.append(def);
        for (int y = 0; y < TABLE_8X8_SITES; ++y) {
            Table8x8GridRow row{};
            if (y < ny)
                for (int x = 0; x < nx; ++x)
                    row.v[x] = float(t.values.value(y * nx + x, 0.0));
            r.tables.tables8x8Row.append(row);
        }
    }

    // Device channels. EVERY one gets a slot (every one the target's product
    // publishes: see below), whether or not the document mentions it —
    // deliberately, and not the way this once worked.
    //
    // It used to allocate only what something already referenced, on the
    // reasoning that an unread channel should cost nothing. That is true of a
    // user channel and false of these. A device channel that is not mapped is
    // not published, and one that is not published cannot appear in Monitor
    // Channels — which is precisely where somebody looks when a bus is
    // misbehaving. Requiring them to have predicted that need, and referenced
    // the channel beforehand, means the diagnostics are missing at the only
    // moment anyone wants them. They are a baseline, so they are allocated like
    // one.
    //
    // The cost is bounded and paid once: a slot each out of the channel
    // capacity, taken at the END of the table so no document channel's index
    // moves, and
    // 6 bytes per channel per tick on the value stream — and only while a
    // monitor is actually open, since the stream is off otherwise. A
    // configuration that genuinely cannot spare them trips the capacity check
    // below, which is the honest place for that to surface.
    //
    // Every one the target's PRODUCT publishes, that is. The ones only a CAN
    // Triple 2.0 publishes (the supply, vehicle sleep, Device Script Running:
    // Channel::canTriple2Only) would cost a configuration for the original CAN
    // Triple a slot each to read 0 forever — nine of its 1000 (Mitch,
    // 2026-11-07). Such a configuration maps one only when it reads it: that
    // reference keeps the slot it has, and is told it reads 0. They are the
    // catalogue's last rows, so leaving them out moves no other slot.
    //
    // Walked by catalogue rather than by name: each device channel carries the
    // wire index it publishes into, so adding one is a catalogue row and
    // nothing here changes.
    for (const Channel &dev : ChannelCatalog::deviceChannels()) {
        // Two lists, one id space: the header's first DEVCH_COUNT, then the
        // extended ones (firmware 1.0.15) — see DEVCH_EXT_BASE.
        const int id = dev.deviceChannelId;
        if (id < 0 || id >= DEVCH_TOTAL)
            continue;
        // Asked before signalFor() below gives every channel a slot: a slot
        // that already exists is one the document itself allocated.
        const bool read = r.channelToSignal.contains(dev.name.toLower());
        if (dev.canTriple2Only && !cap.isCanTriple2()) {
            // Nor is it pointed at a USER channel of the same name, one a file
            // had before the device channel existed (findByName gives the
            // user's the name): that slot is the user's, and a unit that
            // publishes 0 there would overwrite it.
            if (!read || catalog.findByName(dev.name).userDefined)
                continue;
            r.warnings.append(QStringLiteral("'%1' reads 0 here: only a CAN Triple 2.0 publishes "
                                             "it, and this configuration is for the original "
                                             "CAN Triple")
                                  .arg(dev.name));
        }
        if (id >= DEVCH_EXT_BASE && read) {
            r.readsExtendedDeviceChannels = true;
            r.extendedDeviceChannelsRead.append(id);
        }
        // signalFor() returns the EXISTING slot when the document already reads
        // this channel, so a referenced device channel is unaffected by the
        // change above — it does not get a second slot.
        const int idx = signalFor(dev.name);
        if (idx >= maxSignals)
            continue;
        if (id < DEVCH_COUNT)
            r.tables.deviceChannels.signal_idx[id] = quint16(idx);
        else
            r.tables.deviceChannelsExt.signal_idx[id - DEVCH_EXT_BASE] = quint16(idx);
        // Type the slot from the built-in definition, exactly as a constant or
        // a table output types the slot it owns, so a later Get can rebuild the
        // channel. Only if nothing else has claimed it: a document whose own
        // user channel shadows the name keeps its own typing, and validation
        // reports the collision rather than the mapper silently picking a side.
        CanSignalConfig &sig = r.tables.signalConfigs[idx];
        if (sigValueType(sig) == 0) {
            const quint8 vt = valueTypeForDataType(dev.dataType);
            if (vt != 0) {
                sigSetValueType(sig, vt);
                sigSetBitLength(sig, bitLengthForValueType(vt));
            }
            sigSetDecimalPlaces(sig, int8_t(qBound(0, dev.decimalPlaces, 8)));
        }
    }

    if (r.tables.signalConfigs.size() > maxSignals)
        r.errors.append(QStringLiteral("Configuration needs %1 signals; the device supports %2")
                            .arg(r.tables.signalConfigs.size()).arg(maxSignals));

    // One name per record, empty where none was given: the lists are indexed
    // with the tables, and a record past the last named one still has a slot.
    r.tables.messageLabels.resize(r.tables.messages.size());
    r.tables.signalLabels.resize(r.tables.signalConfigs.size());
    r.tables.relayLabels.resize(r.tables.relays.size());
    r.tables.unitLabels.resize(r.tables.signalConfigs.size());

    // VALUE NAMES (phase 4, step 3b): each user channel's, on the record its
    // name is on, in record then value order, each name clipped to what a slot
    // holds (VALUE_NAME_BYTES). Filled for every target like the names; a Send
    // writes them only to a unit that keeps them, and only there do they take
    // its room for names. A device channel's are built in.
    {
        const QList<Channel> users = catalog.userChannels();
        QVector<QPair<int, int>> named; // (signal, index into users)
        for (int u = 0; u < users.size(); ++u) {
            if (users[u].enumLabels.isEmpty())
                continue;
            const int idx = r.channelToSignal.value(users[u].name.trimmed().toLower(), -1);
            if (idx >= 0 && idx < int(r.tables.signalConfigs.size()))
                named.append({idx, u});
        }
        std::sort(named.begin(), named.end());
        for (const auto &n : named) {
            const QMap<int, QString> &labels = users[n.second].enumLabels;
            for (auto it = labels.constBegin(); it != labels.constEnd(); ++it)
                if (!it.value().trimmed().isEmpty())
                    r.tables.valueNameLabels.append(
                        valueNameSlot(n.first, qint32(it.key()), it.value().trimmed()));
        }
    }

    // CONFIG NOTES: the document's notes, in the label store's slots (cut at
    // 16 KB; Check Channels says so first). For every target, like the names;
    // only a unit that keeps notes is sent them.
    r.tables.noteLabels = noteSlotsOf(config.comments);

    // KEPT ACROSS POWER CYCLES: each channel the document lists, flagged on its
    // record where the target keeps channels (a CAN Triple 2.0 from phase 4).
    // A channel the configuration does not map has nothing to keep. Any other
    // target starts them from their defaults, which is said once.
    if (!config.retainedChannels.isEmpty()) {
        int listed = 0;
        for (const QString &name : config.retainedChannels) {
            const int idx = r.channelToSignal.value(name.trimmed().toLower(), -1);
            if (idx < 0 || idx >= int(r.tables.signalConfigs.size()))
                continue;
            ++listed;
            if (cap.retainsChannels())
                sigSetRetain(r.tables.signalConfigs[idx], true);
        }
        if (listed > 0 && !cap.retainsChannels())
            r.warnings.append(QStringLiteral(
                "%1 channel(s) are set to keep their value across power cycles, which this "
                "target does not do (a CAN Triple 2.0 does): there they start from their "
                "defaults")
                                  .arg(listed));
    }

    // THE BUDGET, on a target that takes a plan: every table is within its
    // ceiling (above), and now the whole is held against the target's
    // configuration storage, working memory and room for names, as its Send's
    // plan and SAVE will hold it. The script is not attached here
    // (mapWithScript does that), and its chunks take configuration storage
    // only, so tables that do not fit without it fit nowhere; the Send's own
    // check (tablesExceeding) runs with it.
    if (cap.plansTables() && r.errors.isEmpty())
        for (const QString &shortfall : countsExceeding(tableCountsOf(r.tables), cap,
                                                         planReferences(r.tables),
                                                         valueNamesOf(r.tables),
                                                         notesSlotsOf(r.tables)))
            r.errors.append(QStringLiteral("This configuration does not fit the device: %1")
                                .arg(shortfall));
    return r;
}

// tableCountsOf is with the plan arithmetic, in plan_budget.cpp.

// Tables mapped for a unit that keeps tables of any shape (a CAN Triple 2.0
// from 2.0.12), for one that does not: each as the 2x16 or the 8x8 it fits, in
// floats, after the ones already in that form, with its channels where they
// were. One that fits neither is left out and named in `refused` (null: left
// out quietly, as tablesForUnit does after tablesExceeding has refused it).
static DeviceTables toFixedTables(const DeviceTables &tables, QStringList *refused)
{
    DeviceTables out = tables;
    out.tableDefs.clear();
    out.tableData.clear();
    for (int i = 0; i < tables.tableDefs.size(); ++i) {
        const TableDef &def = tables.tableDefs[i];
        if (!(def.flags & TABLEFLAG_ACTIVE)
            || int(def.first_chunk) + int(def.chunk_count) > int(tables.tableData.size()))
            continue;
        QByteArray block(int(def.chunk_count) * TABLE_CHUNK_BYTES, '\0');
        for (int c = 0; c < def.chunk_count; ++c)
            std::memcpy(block.data() + c * TABLE_CHUNK_BYTES, tables.tableData[def.first_chunk + c].bytes,
                        TABLE_CHUNK_BYTES);
        LookupTable t;
        if (!unpackTable(def, block, &t))
            continue;
        const int nx = t.xCount(), ny = t.yCount();
        if (t.hasZ()) {
            if (refused)
                refused->append(QStringLiteral("a 3-axis lookup table of %1 x %2 x %3 sites, which "
                                               "this device's firmware does not run (it needs "
                                               "CAN Triple 2.0 firmware 2.0.12)")
                                    .arg(nx)
                                    .arg(ny)
                                    .arg(t.zCount()));
            continue;
        }
        if (!t.hasY()) {
            if (nx > TABLE_2X16_SITES) {
                if (refused)
                    refused->append(QStringLiteral("a 1-axis lookup table of %1 sites, which this "
                                                   "device's firmware does not run (it runs %2; "
                                                   "more needs CAN Triple 2.0 firmware 2.0.12)")
                                        .arg(nx)
                                        .arg(TABLE_2X16_SITES));
                continue;
            }
            Table2x16Def d{};
            Table2x16Out o{};
            d.x_signal_idx = def.x_signal_idx;
            d.dest_signal_idx = def.dest_signal_idx;
            d.flags = quint8(TABLEFLAG_ACTIVE | (def.flags & TABLEFLAG_X_INTERP));
            d.x_count = quint8(nx);
            for (int k = 0; k < nx; ++k) {
                d.x_sites[k] = float(t.x.sites[k]);
                o.outputs[k] = float(t.values.value(k, 0.0));
            }
            out.tables2x16Def.append(d);
            out.tables2x16Out.append(o);
            continue;
        }
        if (nx > TABLE_8X8_SITES || ny > TABLE_8X8_SITES) {
            if (refused)
                refused->append(QStringLiteral("a 2-axis lookup table of %1 x %2 sites, which this "
                                               "device's firmware does not run (it runs %3 x %3; "
                                               "more needs CAN Triple 2.0 firmware 2.0.12)")
                                    .arg(nx)
                                    .arg(ny)
                                    .arg(TABLE_8X8_SITES));
            continue;
        }
        Table8x8Def d{};
        d.x_signal_idx = def.x_signal_idx;
        d.y_signal_idx = def.y_signal_idx;
        d.dest_signal_idx = def.dest_signal_idx;
        d.flags = quint8(TABLEFLAG_ACTIVE | (def.flags & (TABLEFLAG_X_INTERP | TABLEFLAG_Y_INTERP)));
        d.x_count = quint8(nx);
        d.y_count = quint8(ny);
        for (int k = 0; k < nx; ++k)
            d.x_sites[k] = float(t.x.sites[k]);
        for (int k = 0; k < ny; ++k)
            d.y_sites[k] = float(t.y.sites[k]);
        out.tables8x8Def.append(d);
        for (int y = 0; y < TABLE_8X8_SITES; ++y) {
            Table8x8GridRow row{};
            if (y < ny)
                for (int x = 0; x < nx; ++x)
                    row.v[x] = float(t.values.value(y * nx + x, 0.0));
            out.tables8x8Row.append(row);
        }
    }
    return out;
}

QStringList tablesExceeding(const DeviceTables &tables, const DeviceCapacity &device)
{
    // Tables of any shape to a unit that runs only the 2x16 and the 8x8: judged
    // as the tables it would be sent (tablesForUnit), and those it cannot run
    // named first.
    if (!device.flexibleTables() && !tables.tableDefs.isEmpty()) {
        QStringList refused;
        const DeviceTables fixed = toFixedTables(tables, &refused);
        return refused + tablesExceeding(fixed, device);
    }
    // On a unit that takes a plan, the references too: its SAVE counts them,
    // and beside them the UDS buffers and the script's frame buffers.
    QStringList out = countsExceeding(tableCountsOf(tables), device,
                                      device.plansTables() ? planReferences(tables) : -1,
                                      valueNamesFor(tables, device), notesSlotsFor(tables, device),
                                      device.plansTables() ? planBufferBytes(tables) : 0);
    // Maths ops past what the unit runs — an average (MATH_OP_EMA) before a CAN
    // Triple 2.0's 2.0.12 — whose rows it would leave alone, their outputs never
    // written: refused, as a table it cannot run is.
    int averages = 0, memories = 0, others = 0;
    for (const MathConfig &m : tables.math)
        if (m.is_active && !device.runsMathOp(m.op))
            ++(m.op == MATH_OP_EMA                                    ? averages
               : (m.op >= MATH_OP_RATE && m.op <= MATH_OP_MINHOLD) ? memories
                                                                    : others);
    if (averages > 0)
        out.append(averages == 1
                       ? QStringLiteral("an exponential moving average, which this device's "
                                        "firmware does not run (a CAN Triple 2.0 does from "
                                        "firmware 2.0.12)")
                       : QStringLiteral("%1 exponential moving averages, which this device's "
                                        "firmware does not run (a CAN Triple 2.0 does from "
                                        "firmware 2.0.12)")
                             .arg(averages));
    if (memories > 0)
        out.append(QStringLiteral("%1 maths rows of RATE, SLEW, HOLD, MAXHOLD or MINHOLD, which "
                                  "this device's firmware does not run (a CAN Triple 2.0 does "
                                  "from firmware 2.1.0)")
                       .arg(memories));
    if (others > 0)
        out.append(QStringLiteral("%1 maths rows of an operation this device's firmware does not "
                                  "run")
                       .arg(others));
    // Retained values are not a table, but a unit keeps only so many. Past its
    // limit it keeps the first and drops the rest, which then start from their
    // defaults at every power-up: refused here, not found out after a power
    // cut.
    const int preserved = retainedValuesOf(tables);
    bool channels = false;
    if (tables.capacity.retainsChannels()) // on a 1.x the bit is a mask digit
        for (const CanSignalConfig &s : tables.signalConfigs)
            channels = channels || sigRetain(s);
    if (preserved > device.retainedLimit())
        out.append(channels
                       ? QStringLiteral("%1 values kept across power cycles (channels, and counters "
                                        "and integrators set to Preserve), but this device keeps "
                                        "%2")
                             .arg(preserved)
                             .arg(device.retainedLimit())
                       : QStringLiteral("%1 counters and integrators set to Preserve their value, "
                                        "but this device keeps %2")
                             .arg(preserved)
                             .arg(device.retainedLimit()));
    // Compound identifiers of 4 bytes: only a unit that compares them takes
    // them, whichever form the tables carry them in (signalMuxHighOf;
    // tablesForUnit moves them into the unit's). A CAN Triple 2.0 from 2.0.6
    // compares every one; a CAN Triple from 1.0.16 a received one whose mask's
    // bytes 2 and 3 are whole hex digits. A CAN Triple's 1.0.15 and 1.0.16
    // share store v20, so nothing else would stop the older one taking a
    // configuration it reads 2 bytes of.
    if (!device.selector32()) {
        const bool digits = !device.isCanTriple2() && device.selector32Receive();
        bool unread = false;
        for (int i = 0; i < int(tables.signalConfigs.size()) && !unread; ++i) {
            const quint32 high = signalMuxHighOf(tables, i);
            unread = high != 0
                     && !(digits && onReceivedMessage(tables, i)
                          && muxMaskHiByDigits(quint16(high >> 16)));
        }
        if (unread)
            out.append(device.isCanTriple2()
                           ? QStringLiteral("compound identifiers of 4 bytes, which this device's "
                                            "firmware does not compare (a CAN Triple 2.0 does "
                                            "from firmware 2.0.6)")
                       : digits
                           ? QStringLiteral("compound identifiers of 4 bytes that a CAN Triple "
                                            "does not compare: it compares them on received "
                                            "messages only, the mask's bytes 2 and 3 in whole "
                                            "hex digits")
                           : QStringLiteral("compound identifiers of 4 bytes, which this device's "
                                            "firmware does not compare (a CAN Triple compares "
                                            "received ones from firmware 1.0.16)"));
    }
    return out;
}

DeviceTables tablesForUnit(const DeviceTables &tables, const DeviceCapacity &device)
{
    // The form is ConfigTransfer's to apply (sliceFor, settleLabels); all it
    // reads of the capacity is where the names go, whether the unit keeps a
    // project (its CLEAR may then erase one), and whether it takes a plan (the
    // Send then declares one, from these tables, right after its CLEAR). And
    // tables of any shape, to a unit that runs only the 2x16 and the 8x8, as
    // those (tablesExceeding has refused one that fits neither).
    DeviceTables out = (!device.flexibleTables() && !tables.tableDefs.isEmpty())
                           ? toFixedTables(tables, nullptr)
                           : tables;
    out.capacity.labelBytes = device.labelBytes;
    // And what it keeps beside them (phase 4, step 3b): the units and value
    // names the tables carry for every target go to a unit that keeps them.
    out.capacity.labelFlags = device.labelFlags;
    out.capacity.projectBytes = device.projectBytes;
    // A compound identifier's upper halves in the unit's form (Mitch,
    // 2026-10-10): beside the record for a CAN Triple 2.0, in a received
    // channel's spare room for a CAN Triple (1.0.16). Read, and the tables'
    // own form cleared, before the message index moves below: a CAN Triple's
    // mask digits sit where a 2.0 keeps its index's top bits. What the unit
    // cannot compare in its form (a transmitted one on a CAN Triple, a digit
    // not 0 or F) the fit check, tablesExceeding, has refused by now.
    const bool fromBeside = tables.capacity.isCanTriple2();
    const bool toBeside = device.isCanTriple2();
    QVector<quint32> high;
    QVector<bool> received;
    if (fromBeside != toBeside) {
        const int n = int(tables.signalConfigs.size());
        high.resize(n);
        received.resize(n);
        for (int i = 0; i < n; ++i) {
            high[i] = signalMuxHighOf(tables, i);
            received[i] = onReceivedMessage(tables, i);
            if (high[i] != 0 && !fromBeside)
                sigSetRxMuxHigh(out.signalConfigs[i], 0, 0);
        }
        out.signalMuxHigh.clear();
    }
    // The bit that keeps a CAN Triple 2.0's channel, to a unit that keeps
    // none: on a CAN Triple from 1.0.16 it is a digit of a received
    // identifier's mask (SIG_BITS_RX_MUXHI_D7), which would gate the channel.
    if (tables.capacity.retainsChannels() && !device.retainsChannels())
        for (CanSignalConfig &sig : out.signalConfigs)
            sigSetRetain(sig, false);
    // The message index in the unit's form, when the tables were mapped for a
    // unit that reads it the other way: every channel bound to the same
    // message, or to none, as the unit reads it. Only a unit that takes a plan
    // reads twelve bits, and the tables' own target could hold more messages
    // than nine bits name only if it took one too — which the fit check
    // (tablesExceeding) has refused by now.
    const bool wide = device.wideMessageIndex();
    if (tables.capacity.wideMessageIndex() != wide)
        for (CanSignalConfig &sig : out.signalConfigs)
            sigSetMsgIdx(sig, sigMsgIdx(sig, tables.capacity.wideMessageIndex()), wide);
    if (fromBeside != toBeside) {
        bool any = false;
        for (int i = 0; i < int(high.size()); ++i) {
            if (high[i] == 0)
                continue;
            if (toBeside)
                any = true;
            else if (received[i])
                sigSetRxMuxHigh(out.signalConfigs[i], quint16(high[i]), quint16(high[i] >> 16));
        }
        if (any)
            out.signalMuxHigh = high;
    }
    out.capacity.plan = device.plan;
    // The signal record's form (sliceFor): a CAN Triple 2.0 from 2.0.6 ends
    // each with its identifier's upper halves, whatever the tables were mapped
    // against; and what the unit compares. And the bus setup's (2.1.0): the
    // idle time goes to a unit that takes the longer CONTROL_CAN, and only to
    // one, which every other refuses.
    constexpr int kUnitForms =
        CAPACITY_CAN_SELECTOR_32 | CAPACITY_CAN_SELECTOR_32_RX | CAPACITY_CAN_BUS_SLEEP;
    out.capacity.canFeatures = (out.capacity.canFeatures & ~kUnitForms) | (device.canFeatures & kUnitForms);
    // The CRC8 records in the unit's form: one record a rule of up to
    // CRC8_MAX_ELEMENTS, or on a CAN Triple 2.0 whose records hold 8 (store
    // v22, crc8LongRules) the rule's record and its continuations. A rule moves
    // between the two whole; one longer than the unit's form holds was refused
    // before this, by the Send's check of the document against the unit
    // (validation, crc8MaxElements).
    const bool crc8Long = device.crc8LongRules();
    if (tables.capacity.crc8LongRules() != crc8Long) {
        QVector<Crc8Config> reformed;
        for (int i = 0; i < tables.crc8.size(); ++i) {
            if (!(tables.crc8[i].flags & CRC8FLAG_ACTIVE))
                continue; // a continuation goes with its rule
            QVector<quint8> types, values;
            crc8RuleElements(tables.crc8, i, tables.capacity.crc8LongRules(), &types, &values);
            appendCrc8Rule(&reformed, tables.crc8[i], types, values, crc8Long);
        }
        out.crc8 = reformed;
    }
    out.capacity.crc8Features = device.crc8Features;
    return out;
}

namespace {

// What the DOCUMENT knows about a section that the DEVICE cannot tell us, and
// so has to be carried across a Get by hand.
//
// `consumed` is here because the same record is reachable through two indexes —
// its wire identity and its name — and it must be handed to exactly one rebuilt
// section. Without the flag a section matched by identity could have its key
// handed out a second time to an unrelated section that happens to share the
// name.
struct PriorSection {
    AccessKey messageKey = kNoAccessKey;
    QString name;
    bool consumed = false;
};

// The handle a section keeps across a Get: which bus it sits on, which CAN ID it
// carries, and whether it receives, transmits or relays. Everything in it comes
// off the wire, which is the point — the NAME cannot be the handle, because
// mapFromDevice regenerates names from the ID and a name-keyed lookup would
// therefore match nothing and preserve nothing.
QString sectionWireIdentity(int busIndex, const CommsSection &s)
{
    // All four kinds are distinguished, including Off. An Off section is never
    // sent, so it can share a CAN ID with a live receive section without the
    // document being wrong — and folding the two together would let the rebuilt
    // receive section consume the Off one's name and password.
    return QStringLiteral("%1/%2/%3")
        .arg(busIndex)
        .arg(s.baseAddress, 0, 16)
        .arg(int(s.device));
}

// The FALLBACK handle: the bus and the user's own name for the section, lower
// cased like every other name comparison in this application.
//
// Needed because the wire identity above is exactly the part of a section a user
// is most likely to have just edited. Retype a message's base address, Get, and
// the rebuilt section carries the new ID — so it matches no snapshot, and its
// password and name were silently discarded. That is a plain bug before it is a
// security one: renumbering a message must not cost its password.
//
// Scoped to the BUS, and that is not incidental. A name is a value someone else
// may choose; a cross-bus name match would let a section created on another bus
// donate ITS key to this one, which is the same shape as the session-grant hole
// keyed on a bare name. Moving a section to a different bus therefore does lose
// its key, and that is the right trade: it is rare, it is visible, and the
// alternative is a lookup an attacker can aim.
QString sectionNameIdentity(int busIndex, const QString &name)
{
    return QStringLiteral("%1/%2").arg(busIndex).arg(name.toLower());
}

QString sectionNameIdentity(int busIndex, const CommsSection &s)
{
    return sectionNameIdentity(busIndex, s.name);
}

// The LAST-RESORT handle: the bus, the direction, and the PAYLOAD — every channel
// the section carries, lower cased, in the order it carries them.
//
// It exists because the two handles above are both fields the user EDITS, and
// editing both in one sitting is not exotic. Rename a message to something a
// person would actually type, renumber it, then Get: the rebuilt section answers
// to neither handle, so before this it matched nothing at all. That cost more
// than the password. A concealing section that matches nothing is also given a
// generated name, so "Turbo pressure" came back as "Hidden message 1" with no
// key — which is a message that can no longer be opened, no longer be unmarked,
// and can no longer even be recognised, out of an edit nobody thinks of as
// destructive. The payload is the one part of a section that neither renaming nor
// renumbering touches, and the device stores the signal labels, so it is a thing
// both sides actually have to compare.
//
// Scoped to the BUS and to the DEVICE KIND, for the reason sectionNameIdentity is
// scoped to the bus: this is a fallback that hands a document secret to a section
// rebuilt from the wire, so it must not reach across a boundary the user can see.
// A section with NO channels gets an EMPTY handle and is neither indexed nor
// looked up — every relay and every signal-less message would otherwise share one
// handle and pair at random, which is worse than not pairing at all.
//
// WHAT THIS COSTS, stated rather than left to be discovered: a Get from somebody
// else's hardware whose message happens to carry the same channel names, on the
// same bus, in the same direction, will be handed the key of the document section
// it collided with. That is the same trade the name handle already makes — a
// foreign message named "Engine Data" collides the same way — and it is bounded
// the same way: the key stays inside this document, so the collision costs its
// owner a mis-paired section rather than costing anybody a secret. A document
// with no sections in it, which is what a Get into a fresh window has, still gets
// every section back keyless.
//
// Each channel name is written LENGTH-FIRST, and that is not decoration. Channel
// names are user text and may contain whatever separator this function picks; a
// plain join lets one name forge the boundary between two and pair a section with
// a record that is not its own. See sectionPairingKey in configuration.cpp, the
// same trap answered the same way.
QString sectionPayloadIdentity(int busIndex, const CommsSection &s)
{
    const QStringList names = s.channelNames();
    if (names.isEmpty())
        return {};
    QString key = QStringLiteral("%1/%2").arg(busIndex).arg(int(s.device));
    for (const QString &n : names) {
        const QString lower = n.toLower();
        key += QStringLiteral("/%1:%2").arg(lower.size()).arg(lower);
    }
    return key;
}

// A name for a rebuilt concealing section that the document has never seen. It
// must NOT contain the CAN ID: "Receive 0x640  (hidden)" in the sections list
// discloses the exact thing Hidden and Protected withhold, in the one place the
// user is guaranteed to look, and it is the disclosure the section editor warns
// about when the box is ticked. Unique within the bus so two rebuilt sections
// cannot share a name — applyBusSections and the session grants both key on it.
QString neutralSectionName(const BusConfig &bus, CommsProtection protection)
{
    const QString stem = protection == CommsProtection::Protected
                             ? QStringLiteral("Protected message")
                             : QStringLiteral("Hidden message");
    for (int n = 1;; ++n) {
        const QString candidate = QStringLiteral("%1 %2").arg(stem).arg(n);
        bool taken = false;
        for (const CommsSection &s : bus.sections)
            taken = taken || s.name.compare(candidate, Qt::CaseInsensitive) == 0;
        if (!taken)
            return candidate;
    }
}

} // namespace

QVector<ControlCanPayload> busSetupsOf(const BusConfig bus[3])
{
    QVector<ControlCanPayload> setups;
    for (int i = 0; i < 3; ++i) {
        ControlCanPayload setup{};
        setup.bus_idx = quint8(i + 1);
        setup.mode = bus[i].enabled ? 1 : 0;
        setup.baud_rate = busRateHz(bus[i].rateKbps);
        setup.data_baud_rate = busRateHz(bus[i].dataRateKbps);
        setup.termination = bus[i].termination ? 1 : 0;
        setup.idle_ms = quint16(qBound(0, bus[i].sleepIdleMs, 65535));
        setups.append(setup);
    }
    return setups;
}

// Rebuilds a document Configuration from the device tables. Comms rows come
// back verbatim (start bit / bit length / DBC type / factor / offset map 1:1
// onto the signal record); only unreadable bus rates are inferred.
void mapFromDevice(const DeviceTables &tables, Configuration &config, QStringList *notes,
                   const QVector<ControlCanPayload> &busSetup)
{
    // The channel table these records index: the unit's, as the Get that read
    // them reported it. A slot at or past this is "unused", exactly as the
    // device treats it. On a unit that takes a plan the report's capacity is
    // only its default plan, and the Get read the running plan's records
    // (CMD_GET_USAGE): those are the table.
    const int maxSignals = tables.capacity.plansTables()
                               ? int(tables.signalConfigs.size())
                               : tables.capacity.capacityOf(DeviceTable::Signals);
    // How the unit wrote each channel's message: twelve bits on one that takes
    // a plan (wire_structs.h, SIG_MSG_HI_*).
    const bool wide = tables.capacity.wideMessageIndex();
    // (bus, row) of every section whose name came off the DEVICE (store v18).
    // The prior-name pass at the end skips these: the unit carries the name
    // now, so the document snapshot below is a fallback rather than an
    // override. Rows are stable because nothing removes a section between the
    // append that records one and that pass.
    QSet<QPair<int, int>> deviceNamed;
    // Snapshot the two per-section facts the device does not carry, BEFORE
    // clearContent() throws the sections away: the section's own password and
    // the name the user gave it.
    //
    // Neither survives on its own. The wire field that used to hold the key is
    // `reserved[4]` as of 2.3.0 and reads back zero, and clearContent() resets
    // every BusConfig outright (b = BusConfig{}), so there is nothing left to
    // "merge over" — mapFromDevice rebuilds the sections from nothing. Without
    // this snapshot every messageKey came back kNoAccessKey, which means "no
    // password on this section", which means the comms dialog and the section
    // editor both open a Hidden section with no prompt at all and the untick
    // goes through. A Get was the shortest way past every per-section password
    // in the document.
    //
    // A LIST per identity, consumed in document order, because two sections on
    // one bus may legitimately share a CAN ID and direction (two receive rules
    // for 0x123). Pairing them in order is the only ordering information there
    // is, and it is the one that matches how the device enumerated them.
    //
    // THREE indexes over ONE list of records. The wire identity is tried first,
    // the bus-scoped NAME next and the bus-scoped PAYLOAD last; all three hold
    // positions into `priors`, and the records themselves carry the consumed flag
    // so a record reached through one index cannot be handed out again through
    // another. See sectionNameIdentity and sectionPayloadIdentity for why each
    // fallback exists and why both are scoped to the bus.
    QList<PriorSection> priors;
    QHash<QString, QList<int>> byIdentity;
    QHash<QString, QList<int>> byName;
    QHash<QString, QList<int>> byPayload;
    for (int b = 0; b < 3; ++b)
        for (const CommsSection &s : config.bus[b].sections) {
            priors.append(PriorSection{s.messageKey, s.name, false});
            const int at = priors.size() - 1;
            byIdentity[sectionWireIdentity(b, s)].append(at);
            if (!s.name.isEmpty())
                byName[sectionNameIdentity(b, s)].append(at);
            const QString payload = sectionPayloadIdentity(b, s);
            if (!payload.isEmpty())
                byPayload[payload].append(at);
        }
    // The first record for `key` that nothing has taken yet, or -1. Consumed
    // entries are dropped off the front as they are found rather than searched
    // past every time, so the pairing stays in document order.
    const auto takeFirstUnconsumed = [&priors](QHash<QString, QList<int>> &index,
                                               const QString &key) -> int {
        const auto it = index.find(key);
        if (it == index.end())
            return -1;
        while (!it->isEmpty()) {
            const int at = it->takeFirst();
            if (!priors[at].consumed) {
                priors[at].consumed = true;
                return at;
            }
        }
        return -1;
    };
    // clearContent(), NOT clear(): this replaces what the DEVICE knows and must
    // leave what the DOCUMENT knows alone. clear() wipes the access verifiers,
    // and a Get that did that left hasCommsPassword() false, commsRevealed()
    // true, and every protection tier in the document freely lowerable — a round
    // trip through the hardware was the shortest way past the untick rule. It
    // also kept the session's Protected Comms grant, so the sections the
    // device just handed back stay concealed from a viewer who has not proved
    // anything.
    config.clearContent();
    // The document is now sized like the unit it was read from: the dialogs
    // allow what that firmware holds, and the next Send to it maps against
    // the same numbers the Get read over.
    config.setCapacity(tables.capacity);
    // Bus modes and rates. The message and signal tables carry none of this, so
    // it comes from CMD_READ_CAN_SETUP — a separate read that older firmware
    // does not answer. Both outcomes are handled here rather than left to the
    // caller, because a Get that quietly invented a bus rate and a Get that
    // truthfully read one must not look the same to whatever comes next.
    if (busSetup.size() == 3) {
        for (int i = 0; i < 3; ++i) {
            const ControlCanPayload &s = busSetup[i];
            // mode: 0 = off, 1 = active, 2 = listen-only. The document models
            // only enabled/disabled, so listen-only reads back as enabled —
            // recording it as OFF would be worse, because a Send would then
            // silently stop a bus that is running.
            config.bus[i].enabled = s.mode != 0;
            // busRateKbpsFromHz, not /1000: 83,333 Hz is stored as 83 (GMLAN's
            // 83.333k — see busRateHz), and plain division happens to agree
            // today but would silently drift if the special case ever moved.
            config.bus[i].rateKbps = busRateKbpsFromHz(s.baud_rate);
            // A data rate at or below the nominal rate is not CAN FD; the
            // firmware writes 0 for classic, but be tolerant of either.
            config.bus[i].dataRateKbps =
                s.data_baud_rate > s.baud_rate ? busRateKbpsFromHz(s.data_baud_rate) : 0;
            config.bus[i].termination = s.termination != 0;
            // Vehicle sleep (2.1.0); 0 from every unit whose record ends before it.
            config.bus[i].sleepIdleMs = s.idle_ms;
        }
        if (notes) {
            // Worth saying even on success: this is what the buses are running
            // NOW, which after an unsaved Send is not what the stored image
            // holds. A user comparing this against a file needs to know which
            // of the two they are looking at.
            bool anyListenOnly = false;
            for (const ControlCanPayload &s : busSetup)
                anyListenOnly = anyListenOnly || s.mode == 2;
            if (anyListenOnly)
                notes->append(QStringLiteral(
                    "One or more buses are running listen-only. This document records them "
                    "as enabled, because that is the closest it can express — sending it back "
                    "will put those buses into normal mode."));
        }
    } else {
        // Assume the firmware bring-up rates (CAN1 1M, CAN2 500k + FD 2M, CAN3
        // 500k) rather than the new-document 1M/off defaults, so a Send straight
        // after this Get does not silently re-rate a running bus.
        config.bus[0].rateKbps = 1000; config.bus[0].dataRateKbps = 0;
        config.bus[1].rateKbps = 500;  config.bus[1].dataRateKbps = 2000;
        config.bus[2].rateKbps = 500;  config.bus[2].dataRateKbps = 0;
        if (notes)
            notes->append(QStringLiteral(
                "This firmware cannot report its bus modes and rates, so the bring-up rates "
                "were assumed — check Connections > Communications before sending."));
    }
    // A device script comes back as BYTECODE, and bytecode does not decompile
    // into the Lua that produced it — names, structure and comments are gone by
    // the time it is 8-byte instructions. So a Get still cannot fill in a
    // scriptSource. What it CAN do is keep the compiled image, so that sending
    // this document back puts the same script on the unit byte for byte.
    //
    // That replaces the note this used to raise, which said the script could not
    // be retrieved and that a Send would remove it. Both halves of that sentence
    // are now false, and the behaviour it described — a Get producing a
    // scriptless document that silently stripped a running script on the next
    // Send — is the footgun this retention exists to remove.
    //
    // The image is VALIDATED here, and nothing is kept unless it passes. A
    // device that answered with a short or garbled image must leave this
    // document with no bytecode at all rather than with an image that fails at
    // the next Send, when CLEAR_CONFIG has already erased the unit.
    const RetainedScript retained = scriptImageFromChunks(tables.scriptChunks, maxSignals);
    config.setScriptBytecode(retained.image);
    if (notes && retained.present) {
        if (!retained.image.isEmpty()) {
            // Four things, because each of them is a decision the user is about
            // to make: the script came back, it goes back unchanged, there is no
            // Lua to edit, and there IS somewhere to look at it. The last one is
            // the difference between "you have a script you cannot see" and a
            // listing one menu away — Calculations > Device Script opens on the
            // instructions when the document holds an image.
            notes->append(QStringLiteral(
                "This device is running a script, and its compiled bytecode has been kept in "
                "this document — sending this configuration back restores the same script "
                "byte for byte. There is no Lua source for it, and bytecode does not turn "
                "back into source, so this document and the unit are now the only copies. "
                "Calculations > Device Script lists the instructions; writing a script there "
                "REPLACES the compiled one, and asks first."));
        } else {
            notes->append(
                QStringLiteral(
                    "This device holds a script, but the bytecode it returned is not a valid "
                    "script image (%1), so none has been kept. Sending this configuration back "
                    "would REMOVE the script from the device — open the file the script was "
                    "written in instead, and re-read the device before trusting this document.")
                    .arg(retained.error));
        }
    }

    QList<Channel> userChannels;
    QSet<QString> channelNamesSeen;
    QHash<QString, int> channelIndexByName; // lower-case name -> userChannels index

    // Unified message table: direction comes from the MSGFLAG_TRANSMIT flag.
    QHash<int, int> msgSection; // message idx -> section index within its bus
    for (int m = 0; m < tables.messages.size(); ++m) {
        const CanMessageConfig &msg = tables.messages[m];
        // Get reads the table at its full capacity and the firmware zero-fills
        // past the used prefix, so the empties must be dropped — but ACTIVE is
        // not the emptiness test. mapToDevice deliberately uploads a disabled
        // bus's messages WITHOUT the flag, and skipping on it here destroyed
        // exactly those sections on the next Get. src_bus is 1..3 in every
        // record either side ever writes and 0 only in the zero-fill, so it is
        // what tells a deactivated record from no record at all.
        if (msg.src_bus < 1 || msg.src_bus > 3)
            continue;
        const bool active = msg.flags & MSGFLAG_ACTIVE;
        const bool transmit = msg.flags & MSGFLAG_TRANSMIT;
        // A diagnostic request address (2.1.0) is a part of the answers that
        // name it, not a section: the responder pass below reads it.
        if (!transmit && (msg.tx_trigger_flags & MSGRX_DIAG_REQUEST))
            continue;
        const int busIdx = qBound(1, int(msg.src_bus), 3) - 1;
        CommsSection s;
        s.device = transmit ? SectionDevice::TransmitMessage : SectionDevice::ReceiveMessage;
        s.extended = msg.flags & MSGFLAG_EXTENDED;
        s.fd = msg.flags & MSGFLAG_FD;
        // Restore the tier rather than letting it fall to the CommsSection
        // default. A Get that dropped it would launder the message: a Hidden
        // message would land in the document as ordinary, with its full detail
        // on display, and the next Send would write it back to the hardware
        // unmarked. This is the entire reason the bits are on the wire — the
        // device enforces nothing with them.
        //
        // A 2.2.x image decodes correctly without a translation table: 0x80 was
        // its "Read-only", which CONCEALED, and lands on Hidden; 0xC0 was
        // "Protect Communication" and lands on Protected. See the encoding table
        // in wire_structs.h for why that fixed the values.
        s.protection = commsProtectionFromWire(msg.flags);
        // messageKey is deliberately NOT taken from the record, and there is no
        // longer anything there to take: 2.3.0 retired the device's per-message
        // key and the field is `reserved[4]`, written and read back as zero in
        // both directions. The section's password is a DOCUMENT secret now, and
        // it is restored — together with the user's own name for this section —
        // by the reconciliation pass at the end of this function, from the
        // snapshot taken before clearContent(). It is NOT restored by anything
        // clearContent() does: that function empties the buses, so a section
        // reaching this line always starts at kNoAccessKey.
        s.baseAddress = msg.can_id;
        // dlc 0 is a first-class length (DLC-0 heartbeats) — no ":8" fallback.
        s.messageLengthBytes = qMin(int(msg.dlc), 64);
        // Signal-less messages keep the Normal default; the first signal's
        // byte_order overrides this below for messages that have channels.
        s.alignment = SectionAlignment::Normal;
        if (transmit) {
            // Triggered survives a Get now. It used to be forced true here
            // because the flag reached the device nowhere and a read-back had
            // nothing to consult; the message record carries it, so the section
            // comes home the way it went out. The condition itself is resolved
            // from an index to a channel name at the end of this function, once
            // the condition rows exist.
            s.cyclic = !(msg.tx_trigger_flags & TXTRIG_ENABLED);
            s.scriptSent = (msg.tx_trigger_flags & MSGTX_SCRIPT_ONLY) != 0;
            s.brs = !(msg.tx_trigger_flags & MSGTX_NO_BRS); // the bit rate switch
            s.transmitPeriodMs = msg.period_ms; // authoritative — exact re-send
            s.transmitRateHz = qBound(1, msg.period_ms ? 1000 / msg.period_ms : 50, 200);
            s.compoundTxMode = (msg.flags & MSGFLAG_TX_SEQUENTIAL) ? CompoundTxMode::Sequential
                                                                   : CompoundTxMode::Batch;
            s.name = QStringLiteral("Transmit 0x%1").arg(QString::number(msg.can_id, 16).toUpper());
        } else {
            s.routeEnable = msg.flags & MSGFLAG_ROUTING;
            s.routeBusMask = msg.route_bus_mask & 0x7;
            s.name = QStringLiteral("Receive 0x%1").arg(QString::number(msg.can_id, 16).toUpper());
            // period_ms carries the receive timeout for receive messages; a
            // non-zero value means "Default value on timeout" was enabled.
            s.defaultValueOnTimeout = msg.period_ms > 0;
            if (msg.period_ms > 0)
                s.receiveTimeoutMs = msg.period_ms;
            // Gateway destinations are evidently running too — keep them on so
            // the next Send doesn't stop the bus the routed frames go to. A
            // deactivated message routes nothing, so it is no such evidence.
            if (active && s.routeEnable)
                for (int t = 0; t < 3; ++t)
                    if (s.routeBusMask & (1 << t))
                        config.bus[t].enabled = true;
        }
        // The wire tables don't carry bus modes; a bus with active messages is
        // evidently running, so don't leave it at the Off document default
        // (a Send straight after this Get would shut the device's bus down).
        // A deactivated message says the opposite — its bus was Off when it
        // went up — so it keeps its section but casts no vote on the mode.
        if (active)
            config.bus[busIdx].enabled = true;
        // store v18: the name the author gave this message, if the device has
        // one. THE DEVICE WINS over the open document's copy, which is what a
        // Get means — it reads what is on the unit. The prior-name pass below
        // is what covers everything this does not: a section whose name was
        // never stored (an older store version, or a message nobody named),
        // where the document's memory is the only record there is.
        const QString storedMsgName =
            storedName(tables.messageLabels, m, msg.label, int(sizeof(msg.label)));
        if (!storedMsgName.isEmpty()) {
            s.name = storedMsgName;
            deviceNamed.insert({busIdx, config.bus[busIdx].sections.size()});
        }
        config.bus[busIdx].sections.append(s);
        msgSection.insert(m, config.bus[busIdx].sections.size() - 1);
    }

    // Every slot the device says it publishes one of its own values into. Built
    // once rather than re-scanned per signal, and from the DEVICE's answer
    // rather than from the catalogue, so a slot the firmware publishes into is
    // recognised even if this build has no catalogue entry for that id — which
    // is what a Get from newer firmware looks like.
    QSet<int> devicePublishedSlots;
    for (int id = 0; id < DEVCH_COUNT; ++id) {
        const quint16 slot = tables.deviceChannels.signal_idx[id];
        if (slot < maxSignals)
            devicePublishedSlots.insert(int(slot));
    }
    for (int i = 0; i < DEVCH_EXT_COUNT; ++i) {
        const quint16 slot = tables.deviceChannelsExt.signal_idx[i];
        if (slot < maxSignals)
            devicePublishedSlots.insert(int(slot));
    }

    QHash<int, QString> signalNames;
    QHash<int, quint8> messageByteOrder; // msg idx -> byte_order of its first signal
    for (int i = 0; i < tables.signalConfigs.size(); ++i) {
        const CanSignalConfig &sig = tables.signalConfigs[i];
        if (!sigIsActive(sig))
            continue;
        // Declares an identifier and carries no value (SIG_FLAG_SELECTOR_ONLY).
        // It must still reach the section rebuild at the bottom of this loop —
        // that is the whole point of it — but it names no channel, so it takes
        // no catalogue entry and no signalNames slot. Its blank label would
        // otherwise become "Signal 12" and manufacture a channel for something
        // that is not one.
        const bool selectorOnly = sigSelectorOnly(sig);
        QString name;
        if (!selectorOnly) {
            name = storedName(tables.signalLabels, i, sig.label, int(sizeof(sig.label)));
            if (name.isEmpty())
                name = QStringLiteral("Signal %1").arg(i);
            signalNames.insert(i, name);
            // A channel the unit keeps across power cycles: kept in the
            // rebuilt document too. Asked only of a unit that keeps channels:
            // on a CAN Triple the bit is a digit of a received identifier's
            // mask (SIG_BITS_RX_MUXHI_D7).
            if (tables.capacity.retainsChannels() && sigRetain(sig))
                config.setRetainedChannel(name, true);
        }

        // Infer the storage data type from the field width + signedness so
        // reconstructed channels open cleanly in Edit Custom Channel.
        // Virtual value slots (math/counter/timer/integrator outputs, transmit sources)
        // have value_type 0 — an unset marker, not a real type — so they get
        // no inference; a later typed duplicate (the transmit field signal)
        // backfills the type.
        // Size the reconstructed channel from the value RANGE the device holds
        // for the slot, exactly as DBC import does — never from the raw field
        // width. A width guess contradicts the range it is paired with (an
        // 8-bit field with offset -40 reads back min_val -40, which no u8 can
        // hold), and since Get replaces the whole user catalog that guess would
        // overwrite a correctly-sized imported channel and re-introduce the
        // truncation on the next edit.
        const auto inferDataType = [](const CanSignalConfig &sig) -> QString {
            if (sigValueType(sig) == 0)
                return {};
            if (sigValueType(sig) & 0x20)
                return QStringLiteral("float");
            // Receive signals carry their scaling in factor/offset and store
            // decimal_places 0; a generated slot carries its own precision.
            const int decimals = qBound(0, int(sigDecimalPlaces(sig)), 8);
            return storageTypeForRange(sig.min_val, sig.max_val, decimals);
        };
        // And the decimal places that type was inferred at, so the two agree: a
        // u8 read back over 0..25.5 is the u8 of one decimal place it was sent
        // as, not a u8 that cannot hold its own range. A lookup table's axis on
        // Default needs both to come back on Default (adoptMatchingTypes). A
        // receive signal's are 0, as its scaling is in its factor and offset.
        const auto inferDecimals = [](const CanSignalConfig &sig) {
            return sigValueType(sig) == 0 ? 0 : qBound(0, int(sigDecimalPlaces(sig)), 8);
        };
        const QString nameKey = name.toLower();
        // A device channel is built into the catalogue, so reconstructing one as
        // a user channel would produce a duplicate the user can edit and delete
        // — and whose definition would then quietly diverge from the firmware's.
        // References to it by name keep working either way; the slot is still in
        // signalNames above. Recognised by the slot the device reports, not by
        // the label, so a user channel that merely shares the name is unaffected.
        //
        // Only the CATALOGUE entry is withheld, though — the signal itself must
        // keep walking. This used to `continue`, which also skipped the
        // section-row rebuild below, and a transmit row sending "Device CAN1
        // Bus Off" simply vanished on Get: its section came back with no rows
        // and the next Send transmitted zeros where the diagnostic had been.
        // The published slots themselves carry no message binding, so the
        // SIG_MSG_NONE test below still retires them exactly as the continue
        // did.
        if (selectorOnly) {
            // Names no channel, so it takes no catalogue entry — but it keeps
            // walking to the section rebuild below, which is what it is for.
        } else if (devicePublishedSlots.contains(i) || ChannelCatalog::isDeviceChannel(name)) {
            channelNamesSeen.insert(nameKey);
        } else if (!channelNamesSeen.contains(nameKey)) {
            channelNamesSeen.insert(nameKey);
            Channel ch;
            ch.name = name;
            ch.baseResolution = 1.0;
            ch.minValue = sig.min_val;
            ch.maxValue = sig.max_val;
            ch.dataType = inferDataType(sig);
            ch.decimalPlaces = inferDecimals(sig);
            ch.userDefined = true;
            // Its unit, from a unit that keeps it beside the name (phase 4,
            // step 3b), with the quantity the catalogue lists it under.
            ch.unit = QString::fromUtf8(tables.unitLabels.value(i));
            if (!ch.unit.isEmpty())
                ch.quantity = ChannelCatalog::quantityOfUnit(ch.unit);
            userChannels.append(ch);
            channelIndexByName.insert(nameKey, userChannels.size() - 1);
        } else if (channelIndexByName.contains(nameKey)) {
            Channel &existing = userChannels[channelIndexByName.value(nameKey)];
            if (existing.dataType.isEmpty()) {
                existing.dataType = inferDataType(sig);
                existing.decimalPlaces = inferDecimals(sig);
            }
            if (existing.unit.isEmpty() && !tables.unitLabels.value(i).isEmpty()) {
                existing.unit = QString::fromUtf8(tables.unitLabels.value(i));
                existing.quantity = ChannelCatalog::quantityOfUnit(existing.unit);
            }
        }

        // Locate the section this signal belongs to (receive or transmit).
        // A message past the table (a nine-bit "none" read by a twelve-bit unit
        // is message 511) is no message, as the unit treats it.
        const quint16 msgIdx = sigMsgIdx(sig, wide);
        if (msgIdx == SIG_MSG_NONE || !msgSection.contains(msgIdx))
            continue; // virtual signal (math/counter/timer/integrator output, condition target)
        const CanMessageConfig &parentMsg = tables.messages[msgIdx];
        const int busIdx = qBound(1, int(parentMsg.src_bus), 3) - 1;
        CommsSection *section = &config.bus[busIdx].sections[msgSection.value(msgIdx)];
        const int alignmentKey = msgIdx;

        // One section holds one alignment; if the device mixes byte orders in
        // a single message we keep the first and skip conflicting signals.
        if (!messageByteOrder.contains(alignmentKey)) {
            messageByteOrder.insert(alignmentKey, sigByteOrder(sig));
            section->alignment = sigByteOrder(sig) == 0 ? SectionAlignment::WordSwap
                                                     : SectionAlignment::Normal;
        } else if (messageByteOrder.value(alignmentKey) != sigByteOrder(sig)) {
            if (notes)
                notes->append(QStringLiteral(
                    "%1: mixes byte orders within one message — signal skipped").arg(name));
            continue;
        }

        // Start bit / length / factor / offset are stored verbatim on the
        // device, so the DBC row comes back exactly as it was sent.
        CommsChannelRow row;
        row.channelName = name;
        row.startBit = sigStartBit(sig);
        row.bitLength = sigBitLength(sig);
        row.defaultValue = sig.default_value;
        if (sigValueType(sig) & 0x20) {
            // Any IEEE-754 type (0x34 FLOAT, and 0x38 DOUBLE from a foreign
            // config) collapses to the model's single 32-bit float form so the
            // dialog and re-send stay self-consistent.
            row.dbcType = int(DbcType::IEEE754);
            row.bitLength = 32;
        } else if (sigValueType(sig) & 0x10) {
            row.dbcType = int(DbcType::Signed);
        } else {
            row.dbcType = int(DbcType::Unsigned);
        }
        row.dbcFactor = sig.factor;
        row.dbcOffset = sig.offset;
        // Inverted back out of the wire's polarity. A receive row's bit is
        // always clear, so this reads true for it, which is what receive does.
        row.clampToRange = !sigTxWrap(sig);

        // The identifier and mask whole: their upper halves beside the record
        // from a CAN Triple 2.0 (store v24), in a received signal's spare room
        // from a CAN Triple (1.0.16).
        quint32 muxId = sig.mux_id, muxMask = sig.mux_mask;
        if (const quint32 high = signalMuxHighOf(tables, i); high != 0) {
            muxId |= (high & 0xFFFFu) << 16;
            muxMask |= (high >> 16) << 16;
        }

        // v8/v10: a signal with a non-zero mux mask is a gated compound
        // sub-message channel (receive OR transmit); group it under an identifier
        // keyed by (offset, id, mask). Ungated signals (mask 0) are the section's
        // always-present rows.
        if (muxMask == 0) {
            // A selector-only signal with no mask declares nothing — it cannot
            // name a variant — and appending it here would put a channel-less
            // row in the section. Only a foreign or hand-built table can
            // produce one; drop it rather than reconstruct a row from it.
            if (selectorOnly)
                continue;
            section->rows.append(row);
        } else {
            section->compound = true;
            CompoundIdentifier *ident = nullptr;
            for (CompoundIdentifier &ci : section->identifiers)
                if (ci.byteOffset == int(sigMuxByteOffset(sig)) && ci.id == muxId
                    && ci.idMask == muxMask) {
                    ident = &ci;
                    break;
                }
            if (!ident) {
                CompoundIdentifier ci;
                ci.byteOffset = int(sigMuxByteOffset(sig));
                ci.id = muxId;
                ci.idMask = muxMask;
                ci.configured = true;
                section->identifiers.append(ci);
                ident = &section->identifiers.last();
            }
            // A selector-only signal has just done its whole job: the identifier
            // above exists again. It carries no channel, so appending a row for
            // it would invent one — and the next Send would emit a real signal
            // where the author put nothing.
            if (!selectorOnly)
                ident->rows.append(row);
        }
    }

    // A device/foreign table may mix ungated (mux_mask 0) and gated signals in
    // one compound message; the ungated ones land in section.rows above. Fold
    // them into the identifiers so they stay visible and survive a re-Send.
    for (int b = 0; b < 3; ++b)
        for (CommsSection &s : config.bus[b].sections)
            s.normalizeCompound();

    // Transmit CRC8 rules: each ACTIVE record flips the section rebuilt for its
    // message into a TransmitCrc8 and restores the recipe. Runs after the
    // signal walk because the CRC channel's name lives in the signal table
    // (signalNames), and before the reconciliation pass because the wire
    // identity there includes the device kind — a document TransmitCrc8 section
    // must be matched as one, not as the plain transmit it briefly was above.
    for (int ri = 0; ri < tables.crc8.size(); ++ri) {
        const Crc8Config &cc = tables.crc8[ri];
        // ACTIVE is the emptiness test here, and unlike the message and relay
        // walks that is honest rather than lossy: a zero-filled slot has flags 0
        // and msg_idx 0 — a VALID message index — and this table has no src_bus
        // to consult instead. There is no inactive-but-real record to lose,
        // because the mapper above always writes ACTIVE (the stamped message's
        // own ACTIVE flag carries the Off-bus state), so !ACTIVE can only be
        // the zero-fill past the used prefix.
        if (!(cc.flags & CRC8FLAG_ACTIVE))
            continue;
        // A rule whose message record does not exist binds to nothing — a
        // foreign or torn table. Nothing to restore it onto.
        if (!msgSection.contains(cc.msg_idx))
            continue;
        const CanMessageConfig &parentMsg = tables.messages[cc.msg_idx];
        const int busIdx = qBound(1, int(parentMsg.src_bus), 3) - 1;
        CommsSection &s = config.bus[busIdx].sections[msgSection.value(cc.msg_idx)];
        // Only a transmit message can carry a stamp — the composer is the thing
        // that runs the rule. A rule aimed at a receive record is a foreign
        // table's inconsistency, and flipping the section would turn a listener
        // into a transmitter; say so and leave it alone.
        if (!s.isTransmit()) {
            if (notes)
                notes->append(QStringLiteral(
                    "%1: a CRC8 rule points at this receive message — ignored "
                    "(only transmit messages are stamped)").arg(s.name));
            continue;
        }
        s.device = SectionDevice::TransmitCrc8;
        s.crcByteLocation = qBound(0, int(cc.byte_location), 63);
        s.crcPolynomial = cc.polynomial;
        s.crcInitValue = cc.init_value;
        s.crcFinalXor = cc.final_xor;
        s.crcRefIn = cc.flags & CRC8FLAG_REF_IN;
        s.crcRefOut = cc.flags & CRC8FLAG_REF_OUT;
        s.crcElements.clear();
        // 0 restores as an empty element list — the same spelling mapToDevice
        // gives it, so an element-less recipe survives a Get unchanged. A rule
        // of more elements than its record holds gathers the rest from the
        // continuation records after it (long rules, which the ACTIVE test
        // above passes over); one whose records do not add up comes back as
        // the elements they do hold, and says so.
        QVector<quint8> types, values;
        if (!crc8RuleElements(tables.crc8, ri, tables.capacity.crc8LongRules(), &types, &values)
            && notes)
            notes->append(QStringLiteral("%1: its CRC8 rule says more elements than its records "
                                         "hold — read as the %2 they do")
                              .arg(s.name)
                              .arg(types.size()));
        for (int e = 0; e < types.size(); ++e)
            s.crcElements.append(crc8Decode(types[e], values[e]));
        // The checksum rule (store v26): its six bytes from a unit that has
        // them, the CRC-8 at byte_location from every other.
        s.crcAlgorithm = CHKALGO_CRC;
        s.crcWidth = 8;
        s.crcBitOffset = 0;
        s.crcNegate = s.crcNibbles = false;
        s.crcDataIds.clear();
        if (tables.capacity.crc8Algorithms()) {
            s.crcAlgorithm = qMin(int(chkAlgo(cc.algo_width)), int(CHKALGO_XOR));
            const int w = chkWidth(cc.algo_width);
            s.crcWidth = s.crcAlgorithm == CHKALGO_CRC ? (w > 8 ? 16 : 8) : qBound(4, w, 16);
            s.crcPolynomial = cc.polynomial | (int(cc.poly_hi) << 8);
            s.crcInitValue = cc.init_value | (int(cc.init_hi) << 8);
            s.crcFinalXor = cc.final_xor | (int(cc.xor_hi) << 8);
            // The firmware's own reading of where it goes (crc8_rule_start_bit):
            // start_bit where its byte is byte_location, the byte otherwise.
            if ((cc.start_bit >> 3) == cc.byte_location)
                s.crcBitOffset = cc.start_bit & 7;
            s.crcNegate = (cc.flags & CHKFLAG_NEGATE) != 0;
            s.crcNibbles = (cc.flags & CHKFLAG_NIBBLES) != 0;
            if (s.allRows().isEmpty())
                s.alignment = (cc.flags & CHKFLAG_MOTOROLA) ? SectionAlignment::Normal
                                                             : SectionAlignment::WordSwap;
            // The Data ID list, the rule's last record.
            if (cc.flags & CHKFLAG_DATAID) {
                const int at = ri + crc8RecordsFor(int(types.size()), tables.capacity, true) - 1;
                const Crc8Config *ids = at < tables.crc8.size() ? &tables.crc8[at] : nullptr;
                if (ids && ids->flags == (CRC8FLAG_CONTINUATION | CHKFLAG_DATAID)
                    && ids->msg_idx == cc.msg_idx) {
                    for (int k = 0; k < CRC8_DATAID_COUNT; ++k)
                        s.crcDataIds.append(k < CRC8_V2_RECORD_ELEMENTS
                                                ? ids->elem_type[k]
                                                : ids->elem_value[k - CRC8_V2_RECORD_ELEMENTS]);
                } else if (notes) {
                    notes->append(QStringLiteral("%1: its CRC8 rule's Data ID list is missing — "
                                                 "read without one")
                                      .arg(s.name));
                }
            }
        }
        // SIG_MSG_NONE means "stamp only, publish nowhere". The mapper refuses
        // to WRITE that (an empty CRC channel is a mapping error), but the
        // firmware accepts it, so a foreign table can hold it — read it back as
        // the empty channel it is rather than inventing a name.
        s.crcChannel = cc.dest_signal_idx == SIG_MSG_NONE
                           ? QString()
                           : signalNames.value(cc.dest_signal_idx);
    }

    // UDS requests (store v23): each ACTIVE record folds the sections rebuilt
    // for its request and response messages into one UdsRequest section — the
    // request's, which keeps its name, timing and identifier, taking the
    // response's identifier, rows, alignment and timeout, the record's bytes
    // and parameters, and the status channel's name. The response's section
    // goes, so the rows below it move, and msgSection is kept in step: the
    // response's message then names the merged section, which is what a
    // condition's message term on it should read.
    {
        QList<QPair<int, int>> drop; // (bus, row) of the response sections folded in
        for (const UdsConfig &uc : tables.uds) {
            if (!(uc.flags & UDSFLAG_ACTIVE) || (uc.flags & UDSFLAG_RESPONDER)
                || !msgSection.contains(uc.request_msg) || uc.request_msg >= tables.messages.size())
                continue;
            const int busIdx = qBound(1, int(tables.messages[uc.request_msg].src_bus), 3) - 1;
            CommsSection &s = config.bus[busIdx].sections[msgSection.value(uc.request_msg)];
            if (!s.isTransmit())
                continue; // a foreign table's inconsistency: left as it was read
            s.device = SectionDevice::UdsRequest;
            s.udsRequest = QByteArray(reinterpret_cast<const char *>(uc.request),
                                      qBound(0, int(uc.request_len), UDS_REQUEST_MAX));
            s.udsTimeoutMs = uc.timeout_ms;
            s.udsPendingMs = uc.pending_ms;
            s.udsPadByte = (uc.flags & UDSFLAG_PAD) ? int(uc.pad_byte) : -1;
            s.udsBlockSize = uc.block_size;
            s.udsStMin = uc.st_min;
            s.messageLengthBytes = qBound(1, int(uc.response_max), UDS_RESPONSE_MAX);
            s.udsResultChannel = uc.status_signal_idx == SIG_MSG_NONE
                                     ? QString()
                                     : signalNames.value(uc.status_signal_idx);
            s.udsAwaitResponse = uc.response_msg != SIG_MSG_NONE && !(uc.flags & UDSFLAG_NO_RESPONSE);
            // The rows rebuilt on the request message are its channels over the
            // request's bytes (2.1.0); the response's take `rows` below.
            s.udsRequestRows = s.rows;
            s.rows.clear();
            s.compound = false;
            s.identifiers.clear();
            if (uc.response_msg != SIG_MSG_NONE && uc.response_msg < tables.messages.size()
                && msgSection.contains(uc.response_msg)) {
                const int rbus = qBound(1, int(tables.messages[uc.response_msg].src_bus), 3) - 1;
                const int rrow = msgSection.value(uc.response_msg);
                const CommsSection &resp = config.bus[rbus].sections[rrow];
                s.udsResponseAddress = resp.baseAddress;
                s.rows = resp.rows;
                s.alignment = resp.alignment;
                s.receiveTimeoutMs = resp.receiveTimeoutMs;
                s.defaultValueOnTimeout = resp.defaultValueOnTimeout;
                if (!drop.contains({rbus, rrow}))
                    drop.append({rbus, rrow});
                msgSection.insert(uc.response_msg, msgSection.value(uc.request_msg));
            } else {
                // No response message named (this Manager always writes one; a
                // foreign record): the identifier a reply would have by the usual
                // convention (0x7E0 -> 0x7E8; a 29-bit address with its source and
                // target bytes swapped), so the box holds one.
                s.udsResponseAddress = s.extended ? ((s.baseAddress & 0xFFFF0000u)
                                                     | ((s.baseAddress & 0xFFu) << 8)
                                                     | ((s.baseAddress >> 8) & 0xFFu))
                                                  : ((s.baseAddress + 8) & 0x7FFu);
            }
        }
        // Highest row first on each bus, so the rows above are the ones that
        // move, and every index of a moved row follows it.
        std::sort(drop.begin(), drop.end(), [](const QPair<int, int> &a, const QPair<int, int> &b) {
            return a.first != b.first ? a.first < b.first : a.second > b.second;
        });
        for (const QPair<int, int> &d : drop) {
            config.bus[d.first].sections.removeAt(d.second);
            for (auto it = msgSection.begin(); it != msgSection.end(); ++it) {
                if (it.key() < tables.messages.size()
                    && qBound(1, int(tables.messages[it.key()].src_bus), 3) - 1 == d.first
                    && it.value() > d.second)
                    --it.value();
            }
        }
    }

    // Diagnostic answers (store v26, firmware 2.1.0): each ACTIVE responder
    // record makes the section rebuilt for its answer message an On Request
    // one — the request it answers, its addresses (the request messages, which
    // are no sections of their own), the fixed bytes, the padding and the
    // counting channel's name.
    for (const UdsConfig &uc : tables.uds) {
        if ((uc.flags & (UDSFLAG_ACTIVE | UDSFLAG_RESPONDER)) != (UDSFLAG_ACTIVE | UDSFLAG_RESPONDER)
            || uc.response_msg >= tables.messages.size() || !msgSection.contains(uc.response_msg))
            continue;
        const int busIdx = qBound(1, int(tables.messages[uc.response_msg].src_bus), 3) - 1;
        CommsSection &s = config.bus[busIdx].sections[msgSection.value(uc.response_msg)];
        if (!s.isTransmit())
            continue; // a foreign table's inconsistency: left as it was read
        s.txMode = CommsSection::TxMode::OnRequest;
        s.cyclic = true;
        s.transmitCondition.clear();
        const int rlen = qBound(0, int(uc.request_len), DIAG_REQUEST_MAX);
        const int fixed = qBound(0, int(uc.reserved), UDS_REQUEST_MAX - rlen);
        s.diagRequest = QByteArray(reinterpret_cast<const char *>(uc.request), rlen);
        s.diagFixed = QByteArray(reinterpret_cast<const char *>(uc.request) + rlen, fixed);
        if (uc.request_msg < tables.messages.size())
            s.diagRequestAddress = tables.messages[uc.request_msg].can_id;
        s.diagFunctional = uc.functional_msg < tables.messages.size();
        if (s.diagFunctional)
            s.diagFunctionalAddress = tables.messages[uc.functional_msg].can_id;
        s.diagPadByte = (uc.flags & UDSFLAG_PAD) ? int(uc.pad_byte) : -1;
        s.diagCountChannel = uc.status_signal_idx == SIG_MSG_NONE
                                 ? QString()
                                 : signalNames.value(uc.status_signal_idx);
    }

    for (const MathConfig &mc : tables.math) {
        if (!mc.is_active)
            continue;
        MathRow m;
        m.op = mc.op;
        m.aIsChannel = mc.input_a_type == 1;
        m.aChannel = signalNames.value(mc.input_a_idx);
        m.aConst = mc.input_a_const;
        m.bIsChannel = mc.input_b_type == 1;
        m.bChannel = signalNames.value(mc.input_b_idx);
        m.bConst = mc.input_b_const;
        // C is only meaningful on arity-3 ops. For anything else the bytes are
        // whatever the slot carried — a record written before the 24-byte
        // format has 0xFF flash pad there — so normalise to an unused const 0
        // instead of decoding garbage.
        if (mathOpArity(mc.op) == 3) {
            m.cIsChannel = mc.input_c_type == 1;
            if (m.cIsChannel)
                m.cChannel = signalNames.value(mathInputCIdx(mc));
            else
                m.cConst = mathInputCConst(mc);
        }
        m.destChannel = signalNames.value(mc.dest_signal_idx);
        config.mathRows.append(m);
    }

    // Wire index -> the condition's output channel, for the Triggered-transmit
    // resolve below. Keyed on the position in the DEVICE's table, not on the
    // position in conditionRows, because the two can differ: an inactive record
    // is skipped here but still occupies its index on the device.
    QHash<int, QString> conditionOutputByIndex;
    for (int ci = 0; ci < tables.conditions.size(); ++ci) {
        const ConditionConfig &cc = tables.conditions[ci];
        if (!(cc.flags & CONDFLAG_ACTIVE))
            continue;
        ConditionRow c;
        c.mode = (cc.flags & CONDFLAG_SETRESET) ? ConditionMode::SetReset
                                                : ConditionMode::Momentary;
        c.latchHz = qBound(1, int(cc.latch_hz), int(COND_LATCH_MAX_HZ));
        c.qualifySetMs = int(cc.set_qualify_cs) * 10;
        c.qualifyResetMs = int(cc.reset_qualify_cs) * 10;
        c.qualifySetTerms = int(cc.set_qualify_terms);
        c.qualifyResetTerms = int(cc.reset_qualify_terms);

        // One expression back out of its three wire slots. A device record
        // always carries COND_MAX_TERMS of them; only the first `count` are
        // meaningful, and the rest are whatever the writer left there.
        const auto readExpr = [&](const ConditionTerm *src, int count, quint8 joinerBits,
                                  QList<ConditionTermRow> *terms, QList<int> *joiners) {
            terms->clear();
            joiners->clear();
            const int n = qBound(0, count, COND_MAX_TERMS);
            for (int t = 0; t < n; ++t) {
                const ConditionTerm &wt = src[t];
                ConditionTermRow tr;
                tr.op = wt.op;
                if (condOpIsMessage(wt.op)) {
                    // input_a is a message index. Turn it back into the (bus,
                    // name) pair the document holds, through the same section
                    // map the CRC8 and trigger paths use. An index naming
                    // nothing leaves the term blank rather than carrying a
                    // number no editor could show.
                    const int mi = int(wt.input_a_signal_idx);
                    if (msgSection.contains(mi) && mi < tables.messages.size()) {
                        const int busIdx = int(tables.messages[mi].src_bus) - 1;
                        if (busIdx >= 0 && busIdx <= 2) {
                            const CommsSection &ms =
                                config.bus[busIdx].sections[msgSection.value(mi)];
                            tr.aMessageBus = busIdx + 1;
                            tr.aMessage = ms.name;
                        }
                    }
                } else {
                    tr.aChannel = signalNames.value(wt.input_a_signal_idx);
                    tr.bIsChannel = wt.input_b_type == 1;
                    tr.bChannel = signalNames.value(wt.b.input_b_idx);
                    tr.bConst = wt.b.input_b_const;
                }
                terms->append(tr);
                if (t + 1 < n)
                    joiners->append(((joinerBits >> t) & 1u) ? int(COND_JOIN_OR)
                                                             : int(COND_JOIN_AND));
            }
            if (terms->isEmpty())
                terms->append(ConditionTermRow{});
        };

        readExpr(cc.set_terms, cc.set_count, cc.set_joiners, &c.setTerms, &c.setJoiners);
        // A Momentary sends reset_count 0, so this reads back as one empty
        // comparison — which is what a Momentary's Reset half looks like in a
        // freshly created row too. Nothing is lost that the device ever held.
        readExpr(cc.reset_terms, cc.reset_count, cc.reset_joiners, &c.resetTerms,
                 &c.resetJoiners);

        c.outputChannel = signalNames.value(cc.dest_signal_idx);
        conditionOutputByIndex.insert(ci, c.outputChannel);
        config.conditionRows.append(c);
    }

    // Triggered transmit, the other direction: turn each message's condition
    // INDEX back into the output-channel name the document holds.
    //
    // A message whose index names nothing — a device configured by some other
    // tool, or a condition record that came back inactive — keeps cyclic rather
    // than acquiring a dangling reference. The Get is describing a device, and a
    // trigger this build cannot name is one it cannot honestly show.
    for (const CanMessageConfig &msg : tables.messages) {
        if (!(msg.flags & MSGFLAG_TRANSMIT) || !(msg.tx_trigger_flags & TXTRIG_ENABLED))
            continue;
        const int m = int(&msg - tables.messages.constData());
        if (!msgSection.contains(m))
            continue;
        const int busIdx = int(msg.src_bus) - 1;
        if (busIdx < 0 || busIdx > 2)
            continue;
        const QString outputChannel = conditionOutputByIndex.value(int(msg.tx_trigger_cond));
        CommsSection &s = config.bus[busIdx].sections[msgSection.value(m)];
        if (outputChannel.isEmpty()) {
            s.cyclic = true;
            continue;
        }
        s.transmitCondition = outputChannel;
    }

    // MESSAGE OPTIONS (store v26), the other direction: each ACTIVE record onto
    // the section rebuilt for its message — how a transmit message is sent, its
    // alive counter, a receive message's identifier mask — with its sources
    // named as the document names them: an On Event message's condition by its
    // output channel, an On Receipt message's received message by bus and name.
    // A source that names nothing this Get rebuilt leaves the message Cyclic,
    // as an unnamed trigger does, and says so.
    for (const MessageOptionConfig &o : tables.msgOptions) {
        if (!(o.flags & MSGOPT_ACTIVE) || o.msg_idx >= tables.messages.size()
            || !msgSection.contains(int(o.msg_idx)))
            continue;
        const CanMessageConfig &msg = tables.messages[o.msg_idx];
        const int busIdx = int(msg.src_bus) - 1;
        if (busIdx < 0 || busIdx > 2)
            continue;
        CommsSection &s = config.bus[busIdx].sections[msgSection.value(int(o.msg_idx))];
        const QString dest = o.dest_signal_idx == SIG_MSG_NONE ? QString()
                                                               : signalNames.value(o.dest_signal_idx);
        if (s.isReceive()) {
            if (o.flags & MSGOPT_ID_MASK) {
                s.rxMasked = true;
                s.rxIdMask = o.id_mask & 0x1FFFFFFFu;
                s.rxIdChannel = dest;
            }
            continue;
        }
        if (!s.isTransmit())
            continue;
        if (o.flags & MSGOPT_COUNTER) {
            s.counterEnabled = true;
            s.counterStartBit = o.counter_start;
            s.counterBits = o.counter_bits == 0 ? 8 : qMin(int(o.counter_bits), MSGOPT_COUNTER_BITS_MAX);
            s.counterMin = o.counter_min;
            s.counterMax = o.counter_max;
            s.counterStep = o.counter_step == 0 ? 1 : o.counter_step;
            s.counterChannel = dest;
            // A message whose only field is its counter says its byte order
            // with the counter's.
            if (s.allRows().isEmpty())
                s.alignment = (o.flags & MSGOPT_COUNTER_MOTOROLA) ? SectionAlignment::Normal
                                                                  : SectionAlignment::WordSwap;
        }
        s.txGapMs = o.gap_ms;
        s.txRepeats = qMax(1, int(o.repeats));
        switch (o.tx_mode) {
        case TXMODE_ON_CHANGE:
            s.txMode = CommsSection::TxMode::OnChange;
            s.txHeartbeat = msg.period_ms != 0;
            if (msg.period_ms == 0)
                s.transmitPeriodMs = 0; // no heartbeat: the rate field keeps its default
            break;
        case TXMODE_ON_EVENT: {
            const QString cond = conditionOutputByIndex.value(int(o.source));
            if (cond.isEmpty()) {
                if (notes)
                    notes->append(QStringLiteral("%1: sent on an event of a User Condition this Get "
                                                 "could not name — read as Cyclic")
                                      .arg(s.name));
                break;
            }
            s.txMode = CommsSection::TxMode::OnEvent;
            s.transmitCondition = cond;
            break;
        }
        case TXMODE_ON_RECEIPT: {
            const int src = int(o.source);
            const int srcBus = src < tables.messages.size() ? int(tables.messages[src].src_bus) - 1 : -1;
            if (!msgSection.contains(src) || srcBus < 0 || srcBus > 2) {
                if (notes)
                    notes->append(QStringLiteral("%1: forwarded on receipt of a message this Get "
                                                 "could not name — read as Cyclic")
                                      .arg(s.name));
                break;
            }
            s.txMode = CommsSection::TxMode::OnReceipt;
            s.txSourceBus = srcBus + 1;
            s.txSourceMessage = config.bus[srcBus].sections[msgSection.value(src)].name;
            s.txKeepLength = (o.flags & MSGOPT_KEEP_LENGTH) != 0;
            break;
        }
        default:
            break;
        }
    }

    auto boolName = [&](quint16 idx) {
        return (idx == SIG_MSG_NONE) ? QString() : signalNames.value(idx);
    };

    for (const CounterConfig &cfg : tables.counters) {
        if (!(cfg.flags & COUNTERFLAG_ACTIVE))
            continue;
        CounterRow c;
        const bool isRate = (cfg.mode == COUNTER_MODE_RATE);
        c.outputChannel = signalNames.value(cfg.dest_signal_idx);
        c.mode = isRate ? COUNTER_MODE_RATE
                        : (cfg.mode == COUNTER_MODE_FOLLOW) ? COUNTER_MODE_FOLLOW
                                                            : COUNTER_MODE_UPDOWN;
        // The mirror of resolveInput(). A MESSAGE input's index names a message,
        // so turning it back into a channel name would invent one from a number
        // that means something else entirely.
        const auto readInput = [&](quint16 idx, int shift, CounterSource *src) -> QString {
            const int kind = (cfg.input_kinds >> shift) & 0x3;
            *src = CounterSource{};
            if (kind == COUNTER_SRC_SIGNAL)
                return boolName(idx);
            const int mi = int(idx);
            if (msgSection.contains(mi) && mi < tables.messages.size()) {
                const int busIdx = int(tables.messages[mi].src_bus) - 1;
                if (busIdx >= 0 && busIdx <= 2) {
                    src->kind = kind;
                    src->messageBus = busIdx + 1;
                    src->message = config.bus[busIdx].sections[msgSection.value(mi)].name;
                }
            }
            return QString();
        };
        c.upChannel = readInput(cfg.up_signal_idx, kCounterSrcShiftUp, &c.upSource);
        c.downChannel = readInput(cfg.down_signal_idx, kCounterSrcShiftDown, &c.downSource);
        c.followChannel = boolName(cfg.follow_signal_idx);
        c.resetChannel = readInput(cfg.reset_signal_idx, kCounterSrcShiftReset, &c.resetSource);
        c.enableChannel =
            readInput(cfg.enable_signal_idx, kCounterSrcShiftEnable, &c.enableSource);
        c.minValue = cfg.min_value;
        c.maxValue = cfg.max_value;
        c.resetValue = cfg.reset_value;
        c.step = cfg.step;
        c.rollAtLimits = cfg.flags & COUNTERFLAG_ROLL;
        c.preserveValue = cfg.flags & COUNTERFLAG_PRESERVE;
        // Only trust the rate fields in rate mode. Outside it the mapper writes
        // rate_hz 0, which is not a rate the editor can show — fall back to the
        // row default rather than putting a 0 Hz counter in front of the user.
        c.rateHz = isRate ? qBound(1, int(cfg.rate_hz), COUNTER_MAX_HZ) : 1;
        c.rateCountDown = isRate && (cfg.flags & COUNTERFLAG_RATE_DOWN);
        config.counterRows.append(c);
    }

    for (const TimerConfig &cfg : tables.timers) {
        if (!(cfg.flags & TIMERFLAG_ACTIVE))
            continue;
        // The mirror of mapTimerTerm(). An out-of-range operand is the unused
        // half and comes back as a blank term rather than as a channel name
        // invented from an index that names nothing.
        const auto readTimerTerm = [&](const ConditionTerm &wt) {
            ConditionTermRow tr;
            if (condOpIsMessage(wt.op)) {
                const int mi = int(wt.input_a_signal_idx);
                if (msgSection.contains(mi) && mi < tables.messages.size()) {
                    const int busIdx = int(tables.messages[mi].src_bus) - 1;
                    if (busIdx >= 0 && busIdx <= 2) {
                        tr.op = wt.op;
                        tr.aMessageBus = busIdx + 1;
                        tr.aMessage = config.bus[busIdx].sections[msgSection.value(mi)].name;
                    }
                }
                return tr;
            }
            if (wt.input_a_signal_idx >= maxSignals)
                return tr; // unused half
            tr.op = wt.op;
            tr.aChannel = signalNames.value(wt.input_a_signal_idx);
            tr.bIsChannel = wt.input_b_type == 1;
            tr.bChannel = signalNames.value(wt.b.input_b_idx);
            tr.bConst = wt.b.input_b_const;
            return tr;
        };

        TimerRow t;
        t.outputChannel = signalNames.value(cfg.dest_signal_idx);
        t.startTerm = readTimerTerm(cfg.start_term);
        t.stopTerm = readTimerTerm(cfg.stop_term);
        t.countDown = cfg.flags & TIMERFLAG_COUNTDOWN;
        t.rollover = cfg.flags & TIMERFLAG_ROLLOVER;
        t.limitValue = cfg.limit_value;
        t.setOnStart = cfg.flags & TIMERFLAG_SET_ON_START;
        t.startValue = cfg.start_value;
        t.setOnStop = cfg.flags & TIMERFLAG_SET_ON_STOP;
        t.stopValue = cfg.stop_value;
        config.timerRows.append(t);
    }

    for (const IntegratorConfig &cfg : tables.integrators) {
        if (!(cfg.flags & INTEGFLAG_ACTIVE))
            continue;
        IntegratorRow g;
        g.outputChannel = signalNames.value(cfg.dest_signal_idx);
        g.inputIsChannel = !(cfg.flags & INTEGFLAG_CONST_INPUT);
        if (g.inputIsChannel)
            g.inputChannel = signalNames.value(cfg.input_signal_idx);
        else
            g.inputValue = cfg.input_const;
        g.rateHz = qBound(1, int(cfg.rate_hz), INTEGRATOR_MAX_HZ);
        g.countDown = cfg.flags & INTEGFLAG_COUNT_DOWN;
        g.startValue = cfg.start_value;
        g.enableChannel = boolName(cfg.enable_signal_idx);
        g.resetChannel = boolName(cfg.reset_signal_idx);
        g.resetValue = cfg.reset_value;
        g.minValue = cfg.min_value;
        g.maxValue = cfg.max_value;
        g.preserveValue = cfg.flags & INTEGFLAG_PRESERVE;
        g.rollover = cfg.flags & INTEGFLAG_ROLL;
        config.integratorRows.append(g);
    }

    // PID controllers (2.1.0): a setpoint or gain with a channel came from one,
    // and its fixed value rides along either way.
    for (const PidConfig &cfg : tables.pid) {
        if (!(cfg.flags & PIDFLAG_ACTIVE))
            continue;
        PidRow p;
        p.outputChannel = signalNames.value(cfg.dest_signal_idx);
        p.measureChannel = boolName(cfg.measure_idx);
        p.setpointChannel = boolName(cfg.setpoint_idx);
        p.setpointIsChannel = !p.setpointChannel.isEmpty();
        p.setpointValue = cfg.setpoint;
        p.kpChannel = boolName(cfg.kp_idx);
        p.kpIsChannel = !p.kpChannel.isEmpty();
        p.kp = cfg.kp;
        p.kiChannel = boolName(cfg.ki_idx);
        p.kiIsChannel = !p.kiChannel.isEmpty();
        p.ki = cfg.ki;
        p.kdChannel = boolName(cfg.kd_idx);
        p.kdIsChannel = !p.kdChannel.isEmpty();
        p.kd = cfg.kd;
        p.feedForwardChannel = boolName(cfg.ff_idx);
        p.enableChannel = boolName(cfg.enable_idx);
        p.trackChannel = boolName(cfg.track_idx);
        p.resetChannel = boolName(cfg.reset_idx);
        p.outMin = cfg.out_min;
        p.outMax = cfg.out_max;
        p.iMin = cfg.i_min;
        p.iMax = cfg.i_max;
        p.derivativeFilter = cfg.d_filter_s;
        p.derivativeOnError = (cfg.flags & PIDFLAG_D_ON_ERROR) != 0;
        p.deadband = cfg.deadband;
        config.pidRows.append(p);
    }

    for (const ConstantConfig &cc : tables.constants) {
        if (!cc.is_active)
            continue;
        ConstantRow k;
        k.name = signalNames.value(cc.dest_signal_idx);
        k.value = cc.value;
        if (cc.dest_signal_idx < tables.signalConfigs.size()) {
            const CanSignalConfig &sig = tables.signalConfigs[cc.dest_signal_idx];
            k.dataType = dataTypeForValueType(sigValueType(sig));
            k.decimalPlaces = qBound(0, int(sigDecimalPlaces(sig)), 8);
        }
        config.constantRows.append(k);
    }

    // Lookup tables. Axis + output signal indices map back to channel names
    // via signalNames; the output's data type / decimals come from its signal
    // slot (typed when the table was emitted).
    const auto typeFromSlot = [&](quint16 idx, QString *dataType, int *decimals) {
        if (idx < tables.signalConfigs.size()) {
            const CanSignalConfig &sig = tables.signalConfigs[idx];
            *dataType = dataTypeForValueType(sigValueType(sig));
            *decimals = qBound(0, int(sigDecimalPlaces(sig)), 8);
        }
    };
    // An older unit's 2x16 and 8x8 come back as the one kind of table, their
    // axes floats until adoptChannelTypes (after the catalogue is in, below)
    // puts each on Default whose sites fit its channel. A unit that keeps
    // tables of any shape runs the 2x16 and 8x8 too, so a configuration sent
    // before it did comes back the same way.
    const int firstFixed = int(config.tables.size());
    // A 2x16 table is only reconstructed where BOTH records are present — the
    // device likewise ignores an index missing from either table.
    const int tables2x16 = qMin(tables.tables2x16Def.size(), tables.tables2x16Out.size());
    for (int i = 0; i < tables2x16; ++i) {
        const Table2x16Def &def = tables.tables2x16Def[i];
        const Table2x16Out &out = tables.tables2x16Out[i];
        if (!(def.flags & TABLEFLAG_ACTIVE))
            continue;
        Table2x16Row t;
        t.outputChannel = signalNames.value(def.dest_signal_idx);
        t.xChannel = signalNames.value(def.x_signal_idx);
        t.xInterp = def.flags & TABLEFLAG_X_INTERP;
        typeFromSlot(def.dest_signal_idx, &t.dataType, &t.decimalPlaces);
        const int n = qBound(0, int(def.x_count), TABLE_2X16_SITES);
        for (int k = 0; k < n; ++k) {
            t.xSites.append(def.x_sites[k]);
            t.outputs.append(out.outputs[k]);
        }
        config.tables.append(LookupTable::fromTable2x16(t));
    }
    // An 8x8 table is only reconstructed where its Def AND all eight of its rows
    // came back — the device likewise refuses to evaluate table t until it holds
    // a Def at t and at least (t+1)*8 rows, so this mirrors the guard rather
    // than inventing one. Integer division is what expresses it: 20 rows read
    // back means two complete tables and half of a third, and the half is
    // dropped.
    const int tables8x8 =
        qMin(int(tables.tables8x8Def.size()), int(tables.tables8x8Row.size()) / TABLE_8X8_SITES);
    for (int i = 0; i < tables8x8; ++i) {
        const Table8x8Def &def = tables.tables8x8Def[i];
        if (!(def.flags & TABLEFLAG_ACTIVE))
            continue;
        Table8x8Row t;
        t.outputChannel = signalNames.value(def.dest_signal_idx);
        t.xChannel = signalNames.value(def.x_signal_idx);
        t.yChannel = signalNames.value(def.y_signal_idx);
        t.xInterp = def.flags & TABLEFLAG_X_INTERP;
        t.yInterp = def.flags & TABLEFLAG_Y_INTERP;
        typeFromSlot(def.dest_signal_idx, &t.dataType, &t.decimalPlaces);
        const int nx = qBound(0, int(def.x_count), TABLE_8X8_SITES);
        const int ny = qBound(0, int(def.y_count), TABLE_8X8_SITES);
        for (int k = 0; k < nx; ++k)
            t.xSites.append(def.x_sites[k]);
        for (int k = 0; k < ny; ++k)
            t.ySites.append(def.y_sites[k]);
        // Grid row y is its own record at i*TABLE_8X8_SITES + y; the model packs
        // the used cells row-major over nx.
        for (int y = 0; y < ny; ++y) {
            const Table8x8GridRow &row = tables.tables8x8Row[i * TABLE_8X8_SITES + y];
            for (int x = 0; x < nx; ++x)
                t.outputs.append(row.v[x]);
        }
        config.tables.append(LookupTable::fromTable8x8(t));
    }
    const int firstTyped = int(config.tables.size());
    // Tables of any shape (a CAN Triple 2.0 from 2.0.12): a table is rebuilt
    // where its Def is active and its chunks all came back — the device's own
    // guard — with every axis in the type it was kept in, and adoptMatchingTypes
    // (below) putting one on Default that is exactly its channel's.
    for (const TableDef &def : tables.tableDefs) {
        if (!(def.flags & TABLEFLAG_ACTIVE)
            || int(def.first_chunk) + int(def.chunk_count) > int(tables.tableData.size()))
            continue;
        QByteArray block(int(def.chunk_count) * TABLE_CHUNK_BYTES, '\0');
        for (int c = 0; c < def.chunk_count; ++c)
            std::memcpy(block.data() + c * TABLE_CHUNK_BYTES, tables.tableData[def.first_chunk + c].bytes,
                        TABLE_CHUNK_BYTES);
        LookupTable t;
        if (!unpackTable(def, block, &t))
            continue;
        t.outputChannel = signalNames.value(def.dest_signal_idx);
        t.x.channel = signalNames.value(def.x_signal_idx);
        if (t.hasY())
            t.y.channel = signalNames.value(def.y_signal_idx);
        if (t.hasZ())
            t.z.channel = signalNames.value(def.z_signal_idx);
        // The output's type is its channel's (the values may have gone as
        // floats, unpackTable's type); a slot that says nothing leaves theirs.
        typeFromSlot(def.dest_signal_idx, &t.dataType, &t.decimalPlaces);
        config.tables.append(t);
    }

    // v11: message relays reconstruct as MessageRelay sections on their src bus.
    for (const RelayConfig &rl : tables.relays) {
        // The same emptiness test as the message walk, for the same reason: a
        // relay uploaded while its bus was Off carries no ACTIVE flag yet is a
        // real record, and only the zero-fill past the used prefix has
        // src_bus 0.
        if (rl.src_bus < 1 || rl.src_bus > 3)
            continue;
        const bool active = rl.flags & RELAYFLAG_ACTIVE;
        const int busIdx = qBound(1, int(rl.src_bus), 3) - 1;
        CommsSection s;
        s.device = SectionDevice::MessageRelay;
        s.extended = rl.flags & RELAYFLAG_EXTENDED;
        s.relayInvert = rl.flags & RELAYFLAG_INVERT;
        // Same top two bits, same decode as a message. Dropping it here would
        // reopen the relay gap from the other end.
        s.protection = commsProtectionFromWire(rl.flags);
        s.baseAddress = rl.address;
        s.relayBitmask = rl.bitmask;
        s.routeBusMask = rl.forward_bus_mask & 0x7;
        s.name = QStringLiteral("Relay 0x%1").arg(QString::number(rl.address, 16).toUpper());
        // store v18, same rule as a message's.
        const QString storedRelayName =
            storedName(tables.relayLabels, int(&rl - tables.relays.constData()), rl.label,
                       int(sizeof(rl.label)));
        if (!storedRelayName.isEmpty()) {
            s.name = storedRelayName;
            deviceNamed.insert({busIdx, config.bus[busIdx].sections.size()});
        }
        // An active relay means its bus is running; keep it (and its forward
        // targets) on so the next Send doesn't stop them. A deactivated one
        // says its bus was Off, and must not switch on the very buses whose
        // mode its missing flag records.
        if (active) {
            config.bus[busIdx].enabled = true;
            for (int t = 0; t < 3; ++t)
                if (s.routeBusMask & (1 << t))
                    config.bus[t].enabled = true;
        }
        config.bus[busIdx].sections.append(s);
    }

    // ---- reconcile the rebuilt sections with what the document already knew ----
    //
    // Runs last, after messages AND relays are appended, so both kinds get the
    // same treatment. Two things happen here, and the second only because the
    // first can come up empty:
    //
    //   1. A section the document already had, matched by its identity ON THE
    //      WIRE, gets its messageKey and its user-given name back. A section the
    //      device no longer has simply drops, exactly as before — a Get still
    //      says what the hardware holds.
    //   2. A section the document has never seen keeps the generated name, EXCEPT
    //      at the tiers that conceal. "Receive 0x640" spells out the CAN ID that
    //      Hidden and Protected exist to withhold, and the sections list would
    //      print it beside "(hidden)".
    //
    // The identity match runs FIRST and the weaker handles only where it comes up
    // empty, and that order is not a preference. mapFromDevice REGENERATES names
    // ("Receive 0x640") before this loop, so a name-first pass would pair a
    // rebuilt section against a generated name that has nothing to do with the
    // user's — and would mis-pair two sections whose names the user swapped.
    // Identity first is: "the same message, moved" is recognised only after "the
    // same message, where it was" has failed.
    //
    // TWO PASSES over the sections, not one, and this is the trap. Run as a
    // single pass, a section whose ID had NOT moved could reach the name index
    // ahead of the section that owned that name and take its record — the very
    // mis-pairing the identity-first rule exists to prevent. Every identity match
    // in the whole document has to be settled before any name match is offered
    // one. The second pass then tries its three weaker handles IN TURN PER
    // SECTION rather than as three more passes, because they are ranked by how
    // much the user chose them, not by how much they cost: a section that answers
    // to its own name has said more about itself than one that merely shares a
    // payload, so there is nothing a later section could learn that would make an
    // earlier one's own-name match wrong.
    // (bus, row) rather than pointers: the second pass renames sections through
    // these, and a pointer into a QList is one detach away from being the wrong
    // section's.
    QList<QPair<int, int>> unmatched;
    for (int b = 0; b < 3; ++b)
        for (int row = 0; row < config.bus[b].sections.size(); ++row) {
            CommsSection &s = config.bus[b].sections[row];
            const int at = takeFirstUnconsumed(byIdentity, sectionWireIdentity(b, s));
            if (at < 0) {
                unmatched.append({b, row});
                continue;
            }
            s.messageKey = priors[at].messageKey;
            // NEITHER RULE RUNS ON A SECTION THE DEVICE NAMED (store v18). Both
            // exist because the name had nowhere to live on the unit, so the
            // document's memory was the only record; a device that carries the
            // name has a better one, and letting a stale prior overwrite it
            // would make a Get show something the unit does not hold.
            if (deviceNamed.contains({b, row}))
                continue;
            // An empty prior name would be a section the user never named; the
            // generated one is better than nothing, and falls through to the
            // concealing-name rule below.
            if (!priors[at].name.isEmpty())
                s.name = priors[at].name;
            else if (s.protection >= CommsProtection::Hidden)
                s.name = neutralSectionName(config.bus[b], s.protection);
        }
    for (const auto &pending : unmatched) {
        const int b = pending.first;
        CommsSection &s = config.bus[b].sections[pending.second];
        // NOTHING IS ASSIGNED UNTIL EVERY LOOKUP HAS FAILED, and that ordering is
        // the fix for a bug this loop used to create rather than solve. It named
        // a concealing section FIRST — s.name = "Hidden message 1" — and then
        // asked the name index about the name it had just invented. The comment
        // that justified it claimed the document's copy "is under Hidden message
        // 1 too", which is true only of a section the user never named. Name one
        // "Turbo pressure", renumber it, Get: the lookup compared the generated
        // name against the typed one, found nothing, and the section came back
        // with no key, no user name and no way to open or unmark it ever again.
        //
        // The neutral name is computed here only because lookup (c) needs it as a
        // key. Computing it is free of side effects; s.name is written once, at
        // the bottom, after the answer is known.
        const QString neutral = s.protection >= CommsProtection::Hidden
                                    ? neutralSectionName(config.bus[b], s.protection)
                                    : QString();
        // (a) THE NAME THIS SECTION IS ACTUALLY CARRYING. mapFromDevice
        // regenerated it from the CAN ID ("Receive 0x640"), so this is the case of
        // a section the document knows under the name a previous Get gave it and
        // has since renumbered: the document still holds "Receive 0x640" while the
        // device still holds 0x640.
        int at = takeFirstUnconsumed(byName, sectionNameIdentity(b, s));
        // (b) THE PAYLOAD, which is what survives when the user has edited both
        // handles — renamed the message AND renumbered it. Neither name means
        // anything to the other side by then; the channels the message carries
        // still do. See sectionPayloadIdentity for why this is scoped the way it
        // is and why a channel-less section is excluded from it.
        if (at < 0) {
            const QString payload = sectionPayloadIdentity(b, s);
            if (!payload.isEmpty())
                at = takeFirstUnconsumed(byPayload, payload);
        }
        // (c) THE NEUTRAL NAME IT IS ABOUT TO BE GIVEN. This is the case (a) used
        // to be written as, and it is real: a concealing section the user never
        // renamed is under "Hidden message 1" on BOTH sides, because this function
        // generated that name last time too. It is tried LAST because it is the
        // weakest evidence — the generated names are a small shared vocabulary, so
        // matching on one says only "some concealing section on this bus" —
        // whereas (a) and (b) match something the user or the wire chose. It
        // cannot be dropped: a relay or a signal-less message has no payload to
        // match on, so for those it is the only fallback there is.
        if (at < 0 && !neutral.isEmpty())
            at = takeFirstUnconsumed(byName, sectionNameIdentity(b, neutral));
        // A section the document has NEVER seen matches nothing here and keeps
        // what it has, which is the same answer it always got — except that a
        // concealing one is renamed now rather than before, so it is never left
        // holding "Receive 0x640": that name spells out the exact CAN ID Hidden
        // and Protected exist to withhold, printed beside "(hidden)" in the one
        // list the user is guaranteed to look at.
        if (at < 0) {
            if (!neutral.isEmpty())
                s.name = neutral;
            continue;
        }
        s.messageKey = priors[at].messageKey;
        // The user's own name and capitalisation, which the match itself is blind
        // to. The payload index is the one that can hold an UNNAMED prior, so the
        // concealing fallback below is not dead code: a section matched through it
        // must still not be left carrying its CAN ID.
        if (!priors[at].name.isEmpty())
            s.name = priors[at].name;
        else if (!neutral.isEmpty())
            s.name = neutral;
    }

    // v16: THE FOUR PASSWORDS COME HOME, and every marked message's key is
    // rebuilt from the slot it points at.
    //
    // The document wins where it already has an answer: the reconciliation pass
    // above has restored messageKey for every section this document recognised,
    // and its copy may be NEWER than the unit's — somebody changed a password
    // and has not sent yet. This fills only what that pass could not, which is
    // the case the whole feature exists for: a Get into a fresh document, where
    // before the marking came back and the password did not.
    for (int s = 1; s <= Configuration::kCommsPasswordSlots; ++s) {
        const AccessKey fromDevice = AccessKey(tables.messagePasswords.key[s - 1]);
        if (fromDevice != kNoAccessKey && config.commsPassword(s) == kNoAccessKey)
            config.setCommsPasswordSlot(s, fromDevice);
    }
    for (int m = 0; m < tables.messages.size(); ++m) {
        const int slot = int(tables.messages[m].password_slot);
        if (slot < 1 || slot > Configuration::kCommsPasswordSlots)
            continue;
        const int bus = int(tables.messages[m].src_bus) - 1;
        const auto at = msgSection.constFind(m);
        if (bus < 0 || bus > 2 || at == msgSection.constEnd())
            continue;
        if (*at < 0 || *at >= config.bus[bus].sections.size())
            continue;
        CommsSection &sec = config.bus[bus].sections[*at];
        if (sec.messageKey == kNoAccessKey)
            sec.messageKey = config.commsPassword(slot);
    }

    // VALUE NAMES (phase 4, step 3b): each onto the channel its record names,
    // where that is a channel this Get rebuilt; a device channel's are built in.
    for (const QByteArray &slot : tables.valueNameLabels) {
        int signal = -1;
        qint32 value = 0;
        QString name;
        if (!readValueNameSlot(slot, &signal, &value, &name))
            continue;
        const auto at = channelIndexByName.constFind(signalNames.value(signal).toLower());
        if (at != channelIndexByName.constEnd())
            userChannels[*at].enumLabels.insert(int(value), name);
    }
    config.catalog().setUserChannels(userChannels);
    // The tables' axes against their channels, now that the channels are in:
    // the older forms' floats on Default where their sites fit, the typed
    // form's on Default where the type is exactly the channel's.
    adoptChannelTypes(config, firstFixed, firstTyped);
    adoptMatchingTypes(config, firstTyped);
    // CONFIG NOTES, from a unit that keeps them: the notes as a Send wrote them.
    // From one that keeps none they stay empty, as every Get's did.
    if (!tables.noteLabels.isEmpty())
        config.comments = notesOfSlots(tables.noteLabels);
    // A User Condition's output is boolean, and a Get is the one path that could
    // quietly say otherwise. The device stores the type as SIGNAL_TYPE_UINT8 —
    // boolean and u8 are the same eight bits on the wire and always were — so
    // inferDataType reads every condition output back as "u8", and an untyped
    // slot from an older device reads back as nothing at all.
    //
    // The condition TABLE is what settles it. A channel a condition writes is a
    // boolean because a condition writes it, whatever the signal record's type
    // byte happens to say, so this runs after the catalogue is installed and
    // corrects the inference from the one piece of evidence that is not
    // ambiguous. Without it, one Get would un-type every condition output in
    // the document.
    config.forceConditionOutputsBoolean();
    config.setDirty(true);
}

} // namespace ct
