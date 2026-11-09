#include "config_transfer.h"

#include <QCryptographicHash>
#include <QPointer>
#include <QtEndian>

#include <algorithm>
#include <cstring>

#include "stored_project.h"

namespace ct {

namespace {

QByteArray rangeHeader(quint16 start, quint16 count)
{
    QByteArray b(4, 0);
    b[0] = char(start & 0xFF);
    b[1] = char(start >> 8);
    b[2] = char(count & 0xFF);
    b[3] = char(count >> 8);
    return b;
}

// The bytes of a record a unit takes: all of it, or, on a CAN Triple 2.0 whose
// names are in its label store, the message, signal and relay records without
// their label fields (V2_* in wire_structs.h) — one run of the 1.x struct; and
// on one whose CRC8 records hold 8 elements (store v22, crc8Short), the CRC8
// record's fields and first 8 element types, then its first 8 element values —
// two runs — and from store v26 (crc8Rule) the checksum rule's six bytes after
// them, a third. Ours is a superset no unit takes whole (Crc8Config): a CAN
// Triple's CRC8 record is its first CRC8_1X_RECORD_BYTES.
struct Slice {
    int at;
    int bytes;
    int at2 = 0;
    int bytes2 = 0;
    // A CAN Triple 2.0 from store v24 (signalHigh): a signal record ends with
    // its compound identifier's upper halves, kept beside ours
    // (DeviceTables::signalMuxHigh), V2_SIGNAL_HIGH_BYTES.
    int high = 0;
    int at3 = 0;
    int bytes3 = 0;
    int total() const { return bytes + bytes2 + bytes3 + high; }
};

template <typename T>
Slice sliceFor(bool labelsApart, bool crc8Short = false, bool signalHigh = false,
               bool crc8Rule = false)
{
    if (labelsApart) {
        if constexpr (std::is_same_v<T, CanMessageConfig>)
            return {V2_MESSAGE_AT, V2_MESSAGE_BYTES};
        if constexpr (std::is_same_v<T, CanSignalConfig>)
            return {V2_SIGNAL_AT, V2_SIGNAL_BYTES, 0, 0, signalHigh ? V2_SIGNAL_HIGH_BYTES : 0};
        if constexpr (std::is_same_v<T, RelayConfig>)
            return {V2_RELAY_AT, V2_RELAY_BYTES};
    }
    if constexpr (std::is_same_v<T, Crc8Config>) {
        if (crc8Short && crc8Rule)
            return {V2_CRC8_AT, V2_CRC8_BYTES, V2_CRC8_VALUES_AT, V2_CRC8_VALUES_BYTES,
                    /*high=*/0, V2_CRC8_RULE_AT, V2_CRC8_RULE_BYTES};
        if (crc8Short)
            return {V2_CRC8_AT, V2_CRC8_BYTES, V2_CRC8_VALUES_AT, V2_CRC8_VALUES_BYTES};
        return {0, CRC8_1X_RECORD_BYTES};
    }
    return {0, int(sizeof(T))};
}

template <typename T>
QByteArray writePayload(quint16 start, const QVector<T> &items, int from, int count,
                        Slice slice = {0, int(sizeof(T))}, const QVector<quint32> *high = nullptr)
{
    QByteArray b = rangeHeader(start, quint16(count));
    const int oldSize = b.size();
    b.resize(oldSize + count * slice.total());
    for (int i = 0; i < count; ++i) {
        const char *item = reinterpret_cast<const char *>(items.constData() + from + i);
        char *out = b.data() + oldSize + i * slice.total();
        std::memcpy(out, item + slice.at, size_t(slice.bytes));
        if (slice.bytes2)
            std::memcpy(out + slice.bytes, item + slice.at2, size_t(slice.bytes2));
        if (slice.bytes3)
            std::memcpy(out + slice.bytes + slice.bytes2, item + slice.at3, size_t(slice.bytes3));
        if (slice.high)
            qToLittleEndian<quint32>(high ? high->value(from + i) : 0u,
                                     out + slice.bytes + slice.bytes2 + slice.bytes3);
    }
    return b;
}

template <typename T>
bool appendItems(QVector<T> &dst, const QByteArray &payload, Slice slice = {0, int(sizeof(T))},
                 QVector<quint32> *high = nullptr)
{
    // Response payload: u16 start, u16 count, count records. The echoed start
    // must be exactly the next index we expect — anything else is a stale or
    // out-of-order response and would silently corrupt the table. A sliced
    // record comes back into a zeroed struct: a 2.0's label fields stay empty,
    // and its names arrive by CMD_READ_LABELS.
    if (payload.size() < 4)
        return false;
    quint16 start = 0, count = 0;
    std::memcpy(&start, payload.constData(), 2);
    std::memcpy(&count, payload.constData() + 2, 2);
    if (start != dst.size())
        return false;
    const int available = (payload.size() - 4) / slice.total();
    const int n = qMin<int>(count, available);
    for (int i = 0; i < n; ++i) {
        T item{};
        const char *in = payload.constData() + 4 + i * slice.total();
        std::memcpy(reinterpret_cast<char *>(&item) + slice.at, in, size_t(slice.bytes));
        if (slice.bytes2)
            std::memcpy(reinterpret_cast<char *>(&item) + slice.at2, in + slice.bytes,
                        size_t(slice.bytes2));
        if (slice.bytes3)
            std::memcpy(reinterpret_cast<char *>(&item) + slice.at3, in + slice.bytes + slice.bytes2,
                        size_t(slice.bytes3));
        if (slice.high && high) {
            const quint32 h =
                qFromLittleEndian<quint32>(in + slice.bytes + slice.bytes2 + slice.bytes3);
            const int idx = int(dst.size());
            if (h != 0 || idx < high->size()) {
                if (high->size() <= idx)
                    high->resize(idx + 1);
                (*high)[idx] = h;
            }
        }
        dst.append(item);
    }
    return true;
}

// The label store's payloads: u8 kind, u16 start, u16 count, then count names
// of LABEL_STORE_BYTES, zero-padded. A WRITE carries this; a READ's reply is
// exactly it, which is what makes the write the read-back's expected echo.
QByteArray labelPayload(quint8 kind, int start, const QVector<QByteArray> &labels, int count)
{
    QByteArray b;
    b.append(char(kind));
    b.append(char(start & 0xFF));
    b.append(char((start >> 8) & 0xFF));
    b.append(char(count & 0xFF));
    b.append(char((count >> 8) & 0xFF));
    for (int i = 0; i < count; ++i) {
        const QByteArray name = labels.value(start + i).left(LABEL_STORE_BYTES);
        b.append(name);
        b.append(LABEL_STORE_BYTES - name.size(), '\0');
    }
    return b;
}

QByteArray labelReadRequest(quint8 kind, int start, int count)
{
    return labelPayload(kind, start, {}, 0).left(3)
           + QByteArray(1, char(count & 0xFF)) + QByteArray(1, char((count >> 8) & 0xFF));
}

// The stored project's commands: a write is u32 offset then the bytes; a read
// asks for u32 offset, u16 count, and its reply repeats those six bytes before
// the bytes, so a verify's expected reply is the request and then what was
// written there.
QByteArray projectRequest(int offset, int count)
{
    QByteArray b(6, '\0');
    qToLittleEndian<quint32>(quint32(offset), b.data());
    qToLittleEndian<quint16>(quint16(count), b.data() + 4);
    return b;
}

QByteArray projectWritePayload(int offset, const QByteArray &bytes)
{
    QByteArray b(4, '\0');
    qToLittleEndian<quint32>(quint32(offset), b.data());
    return b + bytes;
}

// A CLEAR on a unit that keeps a project can also have to erase the project a
// Send left beside the half it is about to write: about 2.8 s for a whole
// megabyte with the staged copy, measured on board 2, when the unit's own
// background erase has not done it first (a CLEAR straight behind a SAVE, a
// Send restarted after one abandoned part way through its project). The flash
// timeout is 4 s, close enough to that for a slow part to retransmit the CLEAR.
constexpr int kProjectClearTimeoutMs = 15000;

// A label field's name, as far as its NUL.
QByteArray fieldName(const char *field, int size)
{
    return QByteArray(field, int(qstrnlen(field, size_t(size))));
}

// Every record's name on both sides before a Send: the label list filled from
// the record's own field where the list has none (tables a Get read from a unit
// whose names are in the records, sent to one that keeps them apart), and the
// field from the list where the field is empty (the other way round), clipped
// to the field. Either way the unit gets the names wherever it keeps them.
template <typename T>
void settleLabels(QVector<T> &records, QVector<QByteArray> &labels)
{
    labels.resize(records.size());
    for (int i = 0; i < records.size(); ++i) {
        T &rec = records[i];
        const QByteArray field = fieldName(rec.label, int(sizeof(rec.label)));
        if (labels[i].isEmpty())
            labels[i] = field;
        else if (field.isEmpty()) {
            QByteArray clipped = labels[i].left(int(sizeof(rec.label)) - 1);
            // Not in the middle of a UTF-8 sequence: back to its lead byte.
            if (clipped.size() < labels[i].size()
                && (quint8(labels[i][clipped.size()]) & 0xC0) == 0x80) {
                while (!clipped.isEmpty() && (quint8(clipped.back()) & 0xC0) == 0x80)
                    clipped.chop(1);
                if (!clipped.isEmpty())
                    clipped.chop(1);
            }
            std::memset(rec.label, 0, sizeof(rec.label));
            std::memcpy(rec.label, clipped.constData(), size_t(clipped.size()));
        }
    }
}

// Chunk sizes for the transmit-CRC8 table, derived exactly the way the
// WRITE_CHUNK_*/READ_CHUNK_* figures in wire_structs.h are. Writes: the
// largest n with 4 + n*40 <= MAX_TX_PAYLOAD (496), which is 12 — 4 + 12*40 =
// 484, and 13 would be 524. Reads: the largest n with 4 + n*40 inside the
// 2030-byte response cap that bounds every READ_CHUNK_*, which is 50 (2004;
// 51 would be 2044). This used to be MAX_CRC8_MESSAGES — "the whole table in
// one request" — which was true only while the table was 20 on every unit;
// the Get plan now reads to whatever the unit reports, and a chunk that
// happened to equal one firmware's capacity would read a larger one short.
constexpr int kWriteChunkCrc8 = 12;
constexpr int kReadChunkCrc8 = 50;
// Against the largest record any unit takes, the CAN Triple's 40 bytes: ours is
// a superset sent as the unit's slice of it (sliceFor).
static_assert(4 + kReadChunkCrc8 * CRC8_1X_RECORD_BYTES <= 2030,
              "CRC8 read chunk must fit the response cap");
static_assert(4 + kWriteChunkCrc8 * CRC8_1X_RECORD_BYTES <= MAX_TX_PAYLOAD,
              "CRC8 write chunk must fit the payload cap");
// Message options (the 2.0's store v26), 24 bytes each.
constexpr int kWriteChunkMsgOptions = 20; // 4 + 20*24 = 484 (21 -> 508)
constexpr int kReadChunkMsgOptions = 84;  // 4 + 84*24 = 2020
static_assert(4 + kReadChunkMsgOptions * int(sizeof(MessageOptionConfig)) <= 2030
                  && 4 + kWriteChunkMsgOptions * int(sizeof(MessageOptionConfig)) <= MAX_TX_PAYLOAD,
              "message option chunks must fit the caps");
// PID controllers (the 2.0's store v26), 64 bytes each.
constexpr int kWriteChunkPid = 7;  // 4 + 7*64 = 452 (8 -> 516)
constexpr int kReadChunkPid = 31;  // 4 + 31*64 = 1988 (32 -> 2052)
static_assert(4 + kReadChunkPid * int(sizeof(PidConfig)) <= 2030
                  && 4 + kWriteChunkPid * int(sizeof(PidConfig)) <= MAX_TX_PAYLOAD,
              "PID controller chunks must fit the caps");
// UDS request records (the 2.0's store v23), 82 bytes each.
constexpr int kWriteChunkUds = 6;
constexpr int kReadChunkUds = 24;
static_assert(4 + kReadChunkUds * int(sizeof(UdsConfig)) <= 2030,
              "UDS read chunk must fit the response cap");
static_assert(4 + kWriteChunkUds * int(sizeof(UdsConfig)) <= MAX_TX_PAYLOAD,
              "UDS write chunk must fit the payload cap");
// Lookup tables of any shape (the 2.0's store v25): Defs of 24 bytes, and the
// 32-byte chunks their numbers are in.
constexpr int kWriteChunkTableDefs = 20;
constexpr int kReadChunkTableDefs = 84;
constexpr int kWriteChunkTableData = 15;
constexpr int kReadChunkTableData = 60;
static_assert(4 + kReadChunkTableDefs * int(sizeof(TableDef)) <= 2030
                  && 4 + kReadChunkTableData * int(sizeof(TableChunk)) <= 2030,
              "lookup table read chunks must fit the response cap");
static_assert(4 + kWriteChunkTableDefs * int(sizeof(TableDef)) <= MAX_TX_PAYLOAD
                  && 4 + kWriteChunkTableData * int(sizeof(TableChunk)) <= MAX_TX_PAYLOAD,
              "lookup table write chunks must fit the payload cap");

// CMD_STAGE_PLAN's declaration: the format, the unit's table count, and the
// records each table of this Send holds, in DeviceTable order, the paired
// tables made to agree (planCapacities) — exactly the plan the fit check
// judged. A table this build does not know is declared empty; the count is
// the unit's (its report's ceilings, one per table), because the unit refuses
// any other.
QByteArray stagePlanPayload(const DeviceTables &tables)
{
    const QVector<int> plan = planCapacities(tableCountsOf(tables));
    const int count = int(tables.capacity.plan.ceiling.size());
    QByteArray b;
    b.append(char(STAGE_PLAN_FORMAT));
    b.append(char(count));
    for (int t = 0; t < count; ++t) {
        const quint16 c = quint16(qBound(0, plan.value(t), 0xFFFF));
        b.append(char(c & 0xFF));
        b.append(char(c >> 8));
    }
    // Phase 4, step 3b: the value names the Send's names take, on a unit that
    // keeps them; none is the same as leaving it out.
    if (tables.capacity.keepsValueNames()) {
        const quint16 v = quint16(qBound(0, int(tables.valueNameLabels.size()), 0xFFFF));
        b.append(char(v & 0xFF));
        b.append(char(v >> 8));
    }
    // Config Notes: the notes' slots after them, on a unit that keeps notes,
    // and only when there are some — a plan that stops before them declares
    // none, which is also what a 2.0 from before notes reads.
    if (tables.capacity.keepsNotes() && !tables.noteLabels.isEmpty()) {
        const quint16 n =
            quint16(qBound(0, int(tables.noteLabels.size()), LABEL_NOTE_SLOTS_MAX));
        b.append(char(n & 0xFF));
        b.append(char(n >> 8));
    }
    return b;
}

// CMD_GET_USAGE's reply: a UsageReportHeader, then table_count UsageEntry. The
// records each table of the running configuration holds, by DeviceTable — a
// Send's highest index written, plus one, so every record is below it — or
// false for a reply this build cannot read. Then (phase 4, step 3b) its names'
// kinds: `labelSlots` gets a slot count for each kind the running
// configuration has, and stays empty for a reply that stops at the entries.
bool usageRanges(const QByteArray &payload, QVector<int> *ranges, QVector<int> *labelSlots = nullptr)
{
    constexpr int kHeader = int(sizeof(UsageReportHeader));
    constexpr int kEntry = int(sizeof(UsageEntry));
    if (payload.size() < kHeader || quint8(payload[0]) != USAGE_REPORT_FORMAT)
        return false;
    const int count = quint8(payload[1]);
    if (payload.size() < kHeader + count * kEntry)
        return false;
    ranges->fill(0, DEVICE_TABLE_COUNT);
    for (int t = 0; t < qMin(count, DEVICE_TABLE_COUNT); ++t) {
        const char *e = payload.constData() + kHeader + t * kEntry;
        const int capacity = qFromLittleEndian<quint16>(e);
        const int used = qFromLittleEndian<quint16>(e + 2);
        (*ranges)[t] = qMin(used, capacity);
    }
    if (labelSlots) {
        labelSlots->clear();
        const int at = kHeader + count * kEntry;
        const int kinds = payload.size() >= at + 2 ? quint8(payload[at]) : 0;
        for (int k = 0; k < qMin(kinds, int(LABEL_KIND_COUNT)) && payload.size() >= at + 4 + 2 * k; ++k)
            labelSlots->append(qFromLittleEndian<quint16>(payload.constData() + at + 2 + 2 * k));
    }
    return true;
}

// The one sentence both routes to an abandoned read-back report, so a device
// known to guard Get before the transfer started and one that only said so when
// a read was tried tell the user the same thing. It goes in skippedStages()
// because that is the list every Send caller already prints; verifyWasSkipped()
// is for callers that need to stop saying the word "verified".
QString verifySkippedNote()
{
    return QStringLiteral("Verifying the sent configuration (this device requires its Get "
                          "Configuration password before it will read anything back)");
}

} // namespace

ConfigTransfer::ConfigTransfer(DeviceLink *link, QObject *parent)
    : QObject(parent)
    , m_link(link)
{
}

ConfigTransfer *ConfigTransfer::send(DeviceLink *link, const DeviceTables &tables, bool verify,
                                     const QVector<ControlCanPayload> &busSetups,
                                     bool saveToFlash, std::optional<quint16> configVersion,
                                     const QString &configName, bool resetAfter, QObject *parent,
                                     const device_session::AccessState &deviceAccess)
{
    auto *t = new ConfigTransfer(link, parent);
    // A device that guards Get Configuration will refuse every CMD_READ_* on
    // this connection, because a Send proves only ACCESS_FN_SEND and is never
    // going to stop and ask for the other password. The read-back would fail on
    // its first step no matter how many were queued, so build none of them. This
    // is only the polish: runNext() survives the refusal on its own, which it
    // has to, since a caller that could not read the access state (old firmware,
    // a failed read) passes nothing and gets the old behaviour.
    const bool getGuarded =
        deviceAccess.supported && deviceAccess.isSet(AccessFunction::GetConfiguration);
    if (verify && getGuarded) {
        t->m_verifySkipped = true;
        t->m_skippedStages.append(verifySkippedNote());
    }
    t->buildSendSteps(tables, verify && !getGuarded, busSetups, saveToFlash, configVersion,
                      configName, resetAfter);
    // Run after the caller had a chance to connect signals.
    QMetaObject::invokeMethod(t, &ConfigTransfer::runNext, Qt::QueuedConnection);
    return t;
}

ConfigTransfer *ConfigTransfer::get(DeviceLink *link, QObject *parent,
                                    const DeviceCapacity &capacity)
{
    auto *t = new ConfigTransfer(link, parent);
    t->m_isGet = true;
    t->buildGetSteps(capacity);
    QMetaObject::invokeMethod(t, &ConfigTransfer::runNext, Qt::QueuedConnection);
    return t;
}

QList<PlannedFrame> ConfigTransfer::planInstallFrames(const DeviceTables &tables,
                                                      const QVector<ControlCanPayload> &busSetups,
                                                      quint16 configVersion,
                                                      const QString &configName, int payloadBudget)
{
    // A transfer that never runs: built for its plan alone. No link, no
    // parent, and no runNext() is ever queued.
    ConfigTransfer t(nullptr, nullptr);
    t.m_payloadBudget = qBound(64, payloadBudget, int(MAX_TX_PAYLOAD));
    // A sealed package never stores a project: it is installed by someone who
    // may not read the configuration, so it must not leave a readable document
    // on the unit either.
    DeviceTables sealed = tables;
    sealed.storedProject.clear();
    t.buildSendSteps(sealed, /*verify=*/false, busSetups, /*saveToFlash=*/true, configVersion,
                     configName, /*resetAfter=*/false);
    QList<PlannedFrame> out;
    for (const Step &s : t.m_steps) {
        if (s.cmd == CMD_GET_STATUS)
            continue; // the relay checks the device in the clear, before BEGIN
        PlannedFrame f;
        f.cmd = s.cmd;
        f.payload = s.payload;
        f.stage = s.stage;
        f.flashTimeout = s.timeoutMs >= DeviceLink::kFlashTimeoutMs;
        out.append(f);
    }
    return out;
}

void ConfigTransfer::cancel()
{
    m_cancelled = true;
}

void ConfigTransfer::buildSendSteps(const DeviceTables &sourceTables, bool verify,
                                    const QVector<ControlCanPayload> &busSetups, bool saveToFlash,
                                    std::optional<quint16> configVersion,
                                    const QString &configName, bool resetAfter)
{
    // The names, settled on both sides first (settleLabels), so whichever the
    // unit keeps them in is complete.
    DeviceTables tables = sourceTables;
    settleLabels(tables.messages, tables.messageLabels);
    settleLabels(tables.signalConfigs, tables.signalLabels);
    settleLabels(tables.relays, tables.relayLabels);
    tables.unitLabels.resize(tables.signalConfigs.size()); // a unit a slot, as the unit has
    // A CAN Triple 2.0 that keeps its names in its label store: the three
    // labelled records go without their labels, and the names follow them.
    const bool labelsApart = tables.capacity.labelsApart();
    // And one whose CRC8 records hold 8 elements (store v22) takes the 2.0's
    // record, two runs of ours, and from store v26 the checksum rule's six
    // bytes as a third.
    const bool crc8Short = tables.capacity.crc8LongRules();
    const bool crc8Rule = tables.capacity.crc8Algorithms();
    // And one from store v24 (2.0.6) whose signal records end with their
    // identifiers' upper halves.
    const bool signalHigh = tables.capacity.selector32();
    Step ping;
    ping.cmd = CMD_GET_STATUS;
    ping.stage = QStringLiteral("Checking device");
    m_steps.append(ping);

    Step clear;
    clear.cmd = CMD_CLEAR_CONFIG;
    clear.stage = QStringLiteral("Clearing device configuration");
    // CLEAR erases the whole config region before ACKing — measured ~310 ms on
    // real hardware, past the 250 ms default, and the erase is larger now that
    // the region is 96 KB. On the default timeout every Send retransmitted
    // CLEAR, the device erased twice, and the transfer then ran one stale ACK
    // ahead of the device for its whole length: consecutive host frames lost
    // the stop-and-wait gap, merged into one over-long RX burst, and the
    // fragment NACKed ERR_INVALID_LEN mid-send. The burst limit that made a
    // merge fatal is gone — FIRMWARE-NOTES #5 records the v1 DMA defect as
    // fixed, which is what let MAX_TX_WIRE_BYTES go to 512 — but the double
    // erase is reason enough on its own. A flash operation gets the flash
    // timeout, same as SAVE_TO_FLASH below.
    clear.timeoutMs = DeviceLink::kFlashTimeoutMs;
    if (tables.capacity.keepsProject())
        clear.timeoutMs = kProjectClearTimeoutMs; // see kProjectClearTimeoutMs
    m_steps.append(clear);

    // THE PLAN, on a unit that takes one (a CAN Triple 2.0 from phase 4): how
    // many records each table of this Send holds, declared before anything else
    // is written, so the unit lays its tables out at exactly these sizes rather
    // than at its report's default plan, and pays for nothing more. A unit
    // that does not take one gets no such step — a 1.x would refuse it after
    // its CLEAR — and lays the Send out with its default plan, which the fit
    // check (tablesExceeding) held these tables to. One whose tables do not fit
    // answers ERR_NO_ROOM here, and its running configuration is untouched: the
    // 2.0 stages a Send beside it.
    if (tables.capacity.plansTables()) {
        Step plan;
        plan.cmd = CMD_STAGE_PLAN;
        plan.payload = stagePlanPayload(tables);
        plan.stage = QStringLiteral("Declaring the configuration's tables");
        m_steps.append(plan);
    }

    // Configuration name (CLEAR resets it on the device, so this comes after).
    // Old firmware NACKs the command — tolerated, the name just isn't stored.
    {
        const QByteArray utf8 = configName.toUtf8();
        QByteArray name = utf8.left(CONFIG_NAME_LEN);
        // If the 32-byte cut landed inside a multi-byte codepoint, drop that
        // codepoint's partial bytes rather than storing a broken tail.
        if (utf8.size() > CONFIG_NAME_LEN && (quint8(utf8[CONFIG_NAME_LEN]) & 0xC0) == 0x80) {
            while (!name.isEmpty() && (quint8(name.back()) & 0xC0) == 0x80)
                name.chop(1);
            if (!name.isEmpty())
                name.chop(1); // the lead byte of the split codepoint
        }
        name.append(CONFIG_NAME_LEN - name.size(), '\0');
        Step s;
        s.cmd = CMD_WRITE_CONFIG_NAME;
        s.payload = name;
        s.stage = QStringLiteral("Sending configuration name");
        s.optional = true;
        m_steps.append(s);
    }

    auto addWrites = [&](quint8 cmd, auto const &items, int chunk, const QString &what,
                         bool skipIfUnsupported = false, const QVector<quint32> *high = nullptr) {
        // The WRITE_CHUNK_* constants are sized against MAX_TX_PAYLOAD. A plan
        // built for sealing has less room per frame, so the chunk shrinks to
        // whatever whole records fit the budget it was given.
        using Item = std::decay_t<decltype(items[0])>;
        // A record sent without its label is smaller than the chunk constant
        // was sized for: as many as the payload holds.
        const Slice slice = sliceFor<Item>(labelsApart, crc8Short, signalHigh, crc8Rule);
        const int fit = (m_payloadBudget - 4) / slice.total();
        chunk = qMax(1, slice.total() < int(sizeof(Item)) ? fit : qMin(chunk, fit));
        for (int i = 0; i < items.size(); i += chunk) {
            const int count = qMin(chunk, int(items.size()) - i);
            Step s;
            s.cmd = cmd;
            s.payload = writePayload(quint16(i), items, i, count, slice, high);
            s.stage = QStringLiteral("Sending %1 (%2/%3)").arg(what).arg(i + count).arg(items.size());
            s.skipIfUnsupported = skipIfUnsupported;
            m_steps.append(s);
        }
    };
    addWrites(CMD_WRITE_MSG_CFG, tables.messages, WRITE_CHUNK_MESSAGES, QStringLiteral("messages"));
    addWrites(CMD_WRITE_SIG_CFG, tables.signalConfigs, WRITE_CHUNK_SIGNALS, QStringLiteral("channels"),
              false, &tables.signalMuxHigh);
    addWrites(CMD_WRITE_MATH_CFG, tables.math, WRITE_CHUNK_MATH, QStringLiteral("math"));
    addWrites(CMD_WRITE_COND_CFG, tables.conditions, WRITE_CHUNK_CONDITIONS,
              QStringLiteral("conditions"));
    addWrites(CMD_WRITE_COUNTER_CFG, tables.counters, WRITE_CHUNK_COUNTERS,
              QStringLiteral("counters"));
    addWrites(CMD_WRITE_TIMER_CFG, tables.timers, WRITE_CHUNK_TIMERS,
              QStringLiteral("timers"));
    addWrites(CMD_WRITE_CONST_CFG, tables.constants, WRITE_CHUNK_CONSTANTS,
              QStringLiteral("constants"));
    addWrites(CMD_WRITE_RELAY_CFG, tables.relays, WRITE_CHUNK_RELAYS,
              QStringLiteral("relays"));
    // The names, on a unit that keeps them apart: every message, channel and
    // relay slot the tables fill, an empty name as zeros. Anywhere in the Send
    // would do, since the engine never reads a name; right behind their records
    // keeps the plan readable.
    const int labelChunk = qMax(1, (m_payloadBudget - 5) / LABEL_STORE_BYTES);
    auto addLabelWrites = [&](quint8 kind, const QVector<QByteArray> &labels, const QString &what) {
        for (int i = 0; i < labels.size(); i += labelChunk) {
            const int count = qMin(labelChunk, int(labels.size()) - i);
            Step s;
            s.cmd = CMD_WRITE_LABELS;
            s.payload = labelPayload(kind, i, labels, count);
            s.stage = QStringLiteral("Sending %1 (%2/%3)").arg(what).arg(i + count).arg(labels.size());
            m_steps.append(s);
        }
    };
    if (labelsApart) {
        addLabelWrites(LABEL_KIND_MESSAGE, tables.messageLabels, QStringLiteral("message names"));
        addLabelWrites(LABEL_KIND_SIGNAL, tables.signalLabels, QStringLiteral("channel names"));
        addLabelWrites(LABEL_KIND_RELAY, tables.relayLabels, QStringLiteral("relay names"));
        // Phase 4, step 3b: each channel's unit and the value names, to a unit
        // that keeps them beside the names. The value names are as many as the
        // plan declared (stagePlanPayload).
        if (tables.capacity.keepsUnits())
            addLabelWrites(LABEL_KIND_UNIT, tables.unitLabels, QStringLiteral("channel units"));
        if (tables.capacity.keepsValueNames())
            addLabelWrites(LABEL_KIND_VALUE_NAME, tables.valueNameLabels,
                           QStringLiteral("value names"));
        // Config Notes, as many slots as the plan declared.
        if (tables.capacity.keepsNotes())
            addLabelWrites(LABEL_KIND_NOTE, tables.noteLabels, QStringLiteral("notes"));
    }
    // OUTPUTS BEFORE DEFINITIONS, deliberately. The engine keeps evaluating
    // while the upload streams in, and the Def record is the one carrying
    // TABLEFLAG_ACTIVE and x_count — so a table goes live the instant its Def
    // lands. Writing the values first means it can only ever go live with its
    // outputs already resident. (The firmware also refuses to evaluate an index
    // missing from either table, so this is the second of two guards.)
    addWrites(CMD_WRITE_TABLE2X16_OUT, tables.tables2x16Out, WRITE_CHUNK_TABLES_2X16_OUT,
              QStringLiteral("2x16 table values"));
    addWrites(CMD_WRITE_TABLE2X16_DEF, tables.tables2x16Def, WRITE_CHUNK_TABLES_2X16_DEF,
              QStringLiteral("2x16 tables"));
    // ROWS BEFORE DEFINITIONS, for exactly the reason above and with one extra
    // tooth: an 8x8's grid arrives as eight separate records, so the window in
    // which a table could be half-uploaded is eight times wider than the 2x16's.
    // The Def is the only record carrying TABLEFLAG_ACTIVE, and the firmware
    // will not evaluate table t until it has both a Def at t and (t+1)*8 rows —
    // and unprogrammed flash reads 0xFF, which as a float is NaN. Send the rows
    // first and a table can only ever switch on over a grid that is already
    // there; send the Def first and one interrupted transfer feeds NaN into a
    // live output channel.
    addWrites(CMD_WRITE_TABLE8X8_ROW, tables.tables8x8Row, WRITE_CHUNK_TABLES_8X8_ROW,
              QStringLiteral("8x8 table values"));
    addWrites(CMD_WRITE_TABLE8X8_DEF, tables.tables8x8Def, WRITE_CHUNK_TABLES_8X8_DEF,
              QStringLiteral("8x8 tables"));
    addWrites(CMD_WRITE_INTEG_CFG, tables.integrators, WRITE_CHUNK_INTEGRATORS,
              QStringLiteral("integrators"));
    // Transmit-CRC8 rules, after the messages they bind to by msg_idx. No
    // torn-state ordering to design around beyond that: a rule landing early
    // stamps nothing, because CLEAR_CONFIG above emptied the message table and
    // an un-composed frame is never stamped. Not marked skipIfUnsupported the
    // way the script is, deliberately — firmware that lacks this table is
    // firmware with an older store version, and the Send path refuses those
    // units up front (EXPECTED_STORE_VERSION) instead of part-writing them.
    addWrites(CMD_WRITE_CRC8_CFG, tables.crc8, kWriteChunkCrc8,
              QStringLiteral("CRC8 rules"));
    // UDS requests (store v23): mapped only for a target that makes them, so
    // nothing is sent to a unit without the table.
    addWrites(CMD_WRITE_UDS_CFG, tables.uds, kWriteChunkUds, QStringLiteral("UDS requests"));
    // Lookup tables of any shape (store v25), mapped only for a target that
    // keeps them. THE CHUNKS BEFORE THE DEFS, the 8x8's rule above: a Def names
    // its chunks and is the only record carrying TABLEFLAG_ACTIVE, and the unit
    // evaluates a table only once every one of its chunks is there.
    addWrites(CMD_WRITE_TABLE_DATA, tables.tableData, kWriteChunkTableData,
              QStringLiteral("lookup table data"));
    addWrites(CMD_WRITE_TABLE_DEF, tables.tableDefs, kWriteChunkTableDefs,
              QStringLiteral("lookup tables"));
    // Message options (store v26), mapped only for a target that has them, so
    // nothing is sent to a unit without the table. After the messages,
    // conditions and channels they name; a Send to a 2.0 is staged beside the
    // running configuration, so no order among them is ever live half-written.
    addWrites(CMD_WRITE_MSG_OPTIONS, tables.msgOptions, kWriteChunkMsgOptions,
              QStringLiteral("message options"));
    // PID controllers (store v26), mapped only for a target that runs them, on
    // the same terms.
    addWrites(CMD_WRITE_PID_CFG, tables.pid, kWriteChunkPid, QStringLiteral("PID controllers"));
    // The compiled device script. Unlike the tables above there is no torn-state
    // window to design around: the firmware adopts a script only in
    // engine_load_script(), which runs on config LOAD, so a half-uploaded image
    // is never executed — and script_verify() checks the header's claimed length
    // against the chunk count, so a truncated one is refused rather than run off
    // the end. Empty when the document has no script, which writes zero chunks
    // and is what clears a script off a device (CLEAR_CONFIG already zeroed the
    // count; nothing here puts it back).
    //
    // skipIfUnsupported: firmware older than the v5 store does not know
    // CMD_WRITE_SCRIPT and NACKs ERR_INVALID_CMD. Without this flag that aborted
    // the whole transfer AFTER CLEAR_CONFIG had already erased the device —
    // turning "your firmware is too old for scripts" into "your device is now
    // blank and every retry blanks it again". Tolerated, the script is simply
    // omitted (the rest of the configuration is unaffected, exactly as it would
    // be on a device that never had a script) and the omission is reported
    // through skippedStages().
    addWrites(CMD_WRITE_SCRIPT, tables.scriptChunks, WRITE_CHUNK_SCRIPT,
              QStringLiteral("script"), /*skipIfUnsupported=*/true);

    // Device channels: one small record telling the firmware which slot to
    // publish its own values into. Sent unconditionally, including when nothing
    // reads them — the payload then says SIG_MSG_NONE, which is what clears a
    // destination a previous configuration set. Skipping the step when unused
    // would leave the old one in place on a device being reconfigured.
    // v16: the four document-wide message passwords. Sent unconditionally, for
    // the same reason device channels are: the payload is what CLEARS a slot a
    // previous configuration filled, so skipping the step when the document has
    // none would leave the old passwords on a device being reconfigured.
    {
        Step s;
        s.cmd = CMD_WRITE_MSG_PASSWORDS;
        s.payload = QByteArray(reinterpret_cast<const char *>(&tables.messagePasswords),
                               sizeof(tables.messagePasswords));
        s.stage = QStringLiteral("Sending message passwords");
        s.optional = true; // firmware without them NACKs — not fatal
        m_steps.append(s);
    }
    {
        Step s;
        s.cmd = CMD_WRITE_DEVICE_CHANNELS;
        s.payload = QByteArray(reinterpret_cast<const char *>(&tables.deviceChannels),
                               sizeof(tables.deviceChannels));
        s.stage = QStringLiteral("Sending device channels");
        s.optional = true; // firmware without device channels NACKs — not fatal
        m_steps.append(s);
    }
    // The extended device channels (firmware 1.0.15): their own command, so the
    // step above keeps the 82 bytes every unit takes. Sent unconditionally for
    // the step above's reason — the payload is what clears a destination a
    // previous configuration set. Earlier firmware NACKs ERR_INVALID_CMD, and
    // then those channels simply are not published there. Quietly: that is
    // every unit before 1.0.15, so the caller says so only when the
    // configuration reads one of them (deviceLacked()).
    {
        Step s;
        s.cmd = CMD_WRITE_DEVICE_CHANNELS_EXT;
        s.payload = QByteArray(reinterpret_cast<const char *>(&tables.deviceChannelsExt),
                               sizeof(tables.deviceChannelsExt));
        s.stage = QStringLiteral("Sending extended device channels");
        s.optional = true;
        s.quietIfUnsupported = true; // see deviceLacked()
        m_steps.append(s);
    }

    // The bus setup in the unit's length: with the idle time on a unit that
    // sleeps (a CAN Triple 2.0 from 2.1.0), the 11 bytes every other unit takes
    // — a longer write is refused there, and that would leave the bus as it was.
    const int setupBytes =
        tables.capacity.busSleep() ? int(sizeof(ControlCanPayload)) : CONTROL_CAN_V1_BYTES;
    for (const ControlCanPayload &setup : busSetups) {
        Step s;
        s.cmd = CMD_CONTROL_CAN;
        s.payload = QByteArray(reinterpret_cast<const char *>(&setup), setupBytes);
        s.stage = QStringLiteral("Configuring CAN %1").arg(setup.bus_idx);
        s.optional = true; // v1 firmware NACKs CONTROL_CAN — not fatal
        m_steps.append(s);
    }

    // THE STORED PROJECT (stored_project.h), last of the writes: its body, then
    // its header, stamped here with the fingerprint of exactly the tables
    // above, so it describes what this Send wrote whatever the caller worked
    // out. Header last, because a Send that stops part way through leaves a
    // copy with no header, which a Get reads as no project at all. Required
    // steps, not optional ones: a project that did not go in fails the Send
    // before its SAVE, and a CAN Triple 2.0 keeps running what it had.
    QByteArray project;
    if (!tables.storedProject.isEmpty()) {
        StoredProjectHeader header;
        if (parseStoredProjectHeader(tables.storedProject, &header) != StoredProjectState::Valid
            || tables.storedProject.size()
                   != kStoredProjectHeaderBytes + qsizetype(header.bodyBytes)) {
            m_buildFault = QStringLiteral("Internal error: the project to store on the unit is "
                                          "not one this Manager made.");
        } else {
            header.fingerprint = configurationFingerprint(tables);
            project = buildStoredProjectHeader(header)
                      + tables.storedProject.mid(kStoredProjectHeaderBytes);
            const int chunk = m_payloadBudget - 4;
            const int total = int(project.size());
            const QString kb = QString::number((total + 1023) / 1024);
            for (int at = kStoredProjectHeaderBytes; at < total; at += chunk) {
                const int count = qMin(chunk, total - at);
                Step s;
                s.cmd = CMD_WRITE_PROJECT;
                s.payload = projectWritePayload(at, project.mid(at, count));
                s.stage = QStringLiteral("Storing the project (%1/%2 KB)")
                              .arg((at + count + 1023) / 1024)
                              .arg(kb);
                m_steps.append(s);
            }
            Step head;
            head.cmd = CMD_WRITE_PROJECT;
            head.payload = projectWritePayload(0, project.left(kStoredProjectHeaderBytes));
            head.stage = QStringLiteral("Storing the project (%1/%1 KB)").arg(kb);
            m_steps.append(head);
        }
    }

    // The read-back phase. It has to stay one unbroken run of isVerify steps
    // with the commit behind it, because runNext() abandons the phase by walking
    // forward over consecutive isVerify steps until it reaches the next thing —
    // which must be SAVE_TO_FLASH. Slipping a write in among these would get it
    // silently skipped along with them.
    if (verify) {
        auto addVerify = [&](quint8 cmd, auto const &items, int chunk, const QString &what,
                             bool skipIfUnsupported = false,
                             const QVector<quint32> *high = nullptr) {
            using Item = std::decay_t<decltype(items[0])>;
            const Slice slice = sliceFor<Item>(labelsApart, crc8Short, signalHigh, crc8Rule);
            for (int i = 0; i < items.size(); i += chunk) {
                const int count = qMin(chunk, int(items.size()) - i);
                Step s;
                s.cmd = cmd;
                s.payload = rangeHeader(quint16(i), quint16(count));
                s.stage = QStringLiteral("Verifying %1").arg(what);
                s.expectedEcho = writePayload(quint16(i), items, i, count, slice, high);
                s.isVerify = true;
                s.skipIfUnsupported = skipIfUnsupported;
                m_steps.append(s);
            }
        };
        addVerify(CMD_READ_MSG_CFG, tables.messages, READ_CHUNK_MESSAGES, QStringLiteral("messages"));
        addVerify(CMD_READ_SIG_CFG, tables.signalConfigs, READ_CHUNK_SIGNALS, QStringLiteral("channels"),
                  false, &tables.signalMuxHigh);
        addVerify(CMD_READ_MATH_CFG, tables.math, READ_CHUNK_MATH, QStringLiteral("math"));
        addVerify(CMD_READ_COND_CFG, tables.conditions, READ_CHUNK_CONDITIONS,
                  QStringLiteral("conditions"));
        addVerify(CMD_READ_COUNTER_CFG, tables.counters, READ_CHUNK_COUNTERS,
                  QStringLiteral("counters"));
        addVerify(CMD_READ_TIMER_CFG, tables.timers, READ_CHUNK_TIMERS,
                  QStringLiteral("timers"));
        addVerify(CMD_READ_CONST_CFG, tables.constants, READ_CHUNK_CONSTANTS,
                  QStringLiteral("constants"));
        addVerify(CMD_READ_RELAY_CFG, tables.relays, READ_CHUNK_RELAYS,
                  QStringLiteral("relays"));
        if (labelsApart) {
            // The names come back exactly as they were written: the reply IS
            // the write's payload, empty slots zeros.
            const int readChunk = (2030 - 5) / LABEL_STORE_BYTES;
            auto addLabelVerify = [&](quint8 kind, const QVector<QByteArray> &labels,
                                      const QString &what) {
                for (int i = 0; i < labels.size(); i += readChunk) {
                    const int count = qMin(readChunk, int(labels.size()) - i);
                    Step s;
                    s.cmd = CMD_READ_LABELS;
                    s.payload = labelReadRequest(kind, i, count);
                    s.stage = QStringLiteral("Verifying %1").arg(what);
                    s.expectedEcho = labelPayload(kind, i, labels, count);
                    s.isVerify = true;
                    m_steps.append(s);
                }
            };
            addLabelVerify(LABEL_KIND_MESSAGE, tables.messageLabels, QStringLiteral("message names"));
            addLabelVerify(LABEL_KIND_SIGNAL, tables.signalLabels, QStringLiteral("channel names"));
            addLabelVerify(LABEL_KIND_RELAY, tables.relayLabels, QStringLiteral("relay names"));
            if (tables.capacity.keepsUnits())
                addLabelVerify(LABEL_KIND_UNIT, tables.unitLabels, QStringLiteral("channel units"));
            if (tables.capacity.keepsValueNames())
                addLabelVerify(LABEL_KIND_VALUE_NAME, tables.valueNameLabels,
                               QStringLiteral("value names"));
            if (tables.capacity.keepsNotes())
                addLabelVerify(LABEL_KIND_NOTE, tables.noteLabels, QStringLiteral("notes"));
        }
        addVerify(CMD_READ_TABLE2X16_DEF, tables.tables2x16Def, READ_CHUNK_TABLES_2X16_DEF,
                  QStringLiteral("2x16 tables"));
        addVerify(CMD_READ_TABLE2X16_OUT, tables.tables2x16Out, READ_CHUNK_TABLES_2X16_OUT,
                  QStringLiteral("2x16 table values"));
        // Order is irrelevant here — nothing is being written, so there is no
        // torn state to protect. Def first to match the read order of a Get.
        addVerify(CMD_READ_TABLE8X8_DEF, tables.tables8x8Def, READ_CHUNK_TABLES_8X8_DEF,
                  QStringLiteral("8x8 tables"));
        addVerify(CMD_READ_TABLE8X8_ROW, tables.tables8x8Row, READ_CHUNK_TABLES_8X8_ROW,
                  QStringLiteral("8x8 table values"));
        addVerify(CMD_READ_INTEG_CFG, tables.integrators, READ_CHUNK_INTEGRATORS,
                  QStringLiteral("integrators"));
        // Not skipIfUnsupported, matching its write step: a unit old enough to
        // NACK this read was refused the whole Send before it started.
        addVerify(CMD_READ_CRC8_CFG, tables.crc8, kReadChunkCrc8,
                  QStringLiteral("CRC8 rules"));
        addVerify(CMD_READ_UDS_CFG, tables.uds, kReadChunkUds, QStringLiteral("UDS requests"));
        addVerify(CMD_READ_TABLE_DEF, tables.tableDefs, kReadChunkTableDefs,
                  QStringLiteral("lookup tables"));
        addVerify(CMD_READ_TABLE_DATA, tables.tableData, kReadChunkTableData,
                  QStringLiteral("lookup table data"));
        addVerify(CMD_READ_MSG_OPTIONS, tables.msgOptions, kReadChunkMsgOptions,
                  QStringLiteral("message options"));
        addVerify(CMD_READ_PID_CFG, tables.pid, kReadChunkPid, QStringLiteral("PID controllers"));
        // skipIfUnsupported, to match the WRITE_SCRIPT step above: on pre-v5
        // firmware the write was skipped, so its read-back would NACK
        // ERR_INVALID_CMD too, and demanding it would abort a verify that has
        // otherwise entirely succeeded.
        addVerify(CMD_READ_SCRIPT, tables.scriptChunks, READ_CHUNK_SCRIPT,
                  QStringLiteral("script"), /*skipIfUnsupported=*/true);
        // The project, header and all, back exactly as it was written.
        for (int at = 0; at < project.size(); at += PROJECT_READ_MAX) {
            const int count = qMin(PROJECT_READ_MAX, int(project.size()) - at);
            Step s;
            s.cmd = CMD_READ_PROJECT;
            s.payload = projectRequest(at, count);
            s.stage = QStringLiteral("Verifying the project");
            s.expectedEcho = s.payload + project.mid(at, count);
            s.isVerify = true;
            m_steps.append(s);
        }
    }

    // Persist the verified configuration to flash as the final step so a
    // power cycle reloads it. skipIfUnsupported (not optional): a genuine
    // flash-write error stays fatal and surfaces, but firmware too old to know
    // the command (ERR_INVALID_CMD) is tolerated and reported as skipped.
    //
    // The configuration's version travels as the commit's payload — two bytes,
    // little-endian like every other multi-byte field on this wire — rather than
    // as a command of its own. That is the whole reason it is here: a version
    // written in a separate round trip could land without its tables, or its
    // tables without it, and either way the device's answer to "what revision
    // are you running?" would be a confident lie. Riding the commit, the two
    // become the same flash write.
    //
    // Two bytes when the caller has a version to stamp — a package installing
    // — and an EMPTY payload otherwise, which the firmware reads as "leave the
    // stored version alone". The split is the point: a package is a release and
    // says so, a bench Send is not and must not renumber the unit.
    if (saveToFlash) {
        Step save;
        save.cmd = CMD_SAVE_TO_FLASH;
        if (configVersion.has_value()) {
            save.payload.append(char(*configVersion & 0xFF));
            save.payload.append(char((*configVersion >> 8) & 0xFF));
        }
        save.stage = QStringLiteral("Saving to flash");
        save.timeoutMs = DeviceLink::kFlashTimeoutMs;
        save.skipIfUnsupported = true;
        m_steps.append(save);
    }

    // Optional reboot as the very last step: the device ACKs then resets after
    // a short delay (so this ACK still arrives). skipIfUnsupported so older
    // firmware that doesn't know the command reports it skipped, not failed.
    if (resetAfter) {
        Step reset;
        reset.cmd = CMD_RESET_DEVICE;
        reset.stage = QStringLiteral("Resetting device");
        reset.skipIfUnsupported = true;
        m_steps.append(reset);
    }
    validateReadClassification();
}

void ConfigTransfer::buildGetSteps(const DeviceCapacity &capacity)
{
    // The tables handed back carry the capacity they were read over, so the
    // document a Get rebuilds is sized like the unit — see DeviceTables.
    m_readTables.capacity = capacity;

    Step ping;
    ping.cmd = CMD_GET_STATUS;
    ping.stage = QStringLiteral("Checking device");
    m_steps.append(ping);

    // Each table is read over the range the UNIT reports for it. A unit that
    // takes a plan (a CAN Triple 2.0 from phase 4) lays each configuration out
    // at its own plan, which may hold more records than its report's entries
    // (only its default plan) say: it is asked first what its running
    // configuration holds, and that reply plans the reads (runNext,
    // captureUsage). Required, like the first tables' reads: without it there
    // is nothing to read the records over.
    if (capacity.plansTables()) {
        Step usage;
        usage.cmd = CMD_GET_USAGE;
        usage.stage = QStringLiteral("Reading what the configuration holds");
        usage.captureUsage = true;
        m_steps.append(usage);
    } else {
        QVector<int> ranges(DEVICE_TABLE_COUNT, 0);
        for (int t = 0; t < DEVICE_TABLE_COUNT; ++t)
            ranges[t] = capacity.capacityOf(DeviceTable(t));
        m_steps.append(tableReadSteps(ranges, capacity));
    }
    // Everything from here on is optional, as everything after the first four
    // tables' reads always was.
    const int firstOptionalStep = m_steps.size();
    // Configuration name (v7+; old firmware NACKs — tolerated).
    {
        Step s;
        s.cmd = CMD_READ_CONFIG_NAME;
        s.stage = QStringLiteral("Reading configuration name");
        s.captureName = true;
        m_steps.append(s);
    }
    // Bus modes and rates. Optional like the rest: firmware without
    // CMD_READ_CAN_SETUP NACKs ERR_INVALID_CMD and the mapper falls back to
    // assuming the bring-up rates, which is what every Get did before this.
    {
        Step s;
        s.cmd = CMD_READ_CAN_SETUP;
        s.stage = QStringLiteral("Reading bus setup");
        s.captureBusSetup = true;
        m_steps.append(s);
    }
    // Which slot the device publishes its own values into. Without it a Get
    // would rebuild that slot as an ordinary user channel — a duplicate of the
    // built-in Device OnTime that the user could then edit into disagreeing
    // with the firmware.
    // The four message passwords. Without them a Get returns marked messages
    // pointing at slots it cannot resolve — which is the round-trip loss this
    // whole table was added to end.
    {
        Step s;
        s.cmd = CMD_READ_MSG_PASSWORDS;
        s.stage = QStringLiteral("Reading message passwords");
        s.captureMsgPasswords = true;
        m_steps.append(s);
    }
    {
        Step s;
        s.cmd = CMD_READ_DEVICE_CHANNELS;
        s.stage = QStringLiteral("Reading device channels");
        s.captureDeviceChannels = true;
        m_steps.append(s);
    }
    {
        Step s;
        s.cmd = CMD_READ_DEVICE_CHANNELS_EXT;
        s.stage = QStringLiteral("Reading extended device channels");
        s.captureDeviceChannelsExt = true;
        s.quietIfUnsupported = true; // see deviceLacked(); optional below with the rest
        m_steps.append(s);
    }
    // The stored project, last: its header, whose reply plans the body's reads
    // (addProjectReads). Only from a unit that says it keeps one. Optional like
    // everything from the counters on: a Get that cannot read the project has
    // still read the configuration.
    if (capacity.keepsProject()) {
        Step s;
        s.cmd = CMD_READ_PROJECT;
        s.payload = projectRequest(0, kStoredProjectHeaderBytes);
        s.stage = QStringLiteral("Reading the stored project");
        s.captureProject = true;
        m_steps.append(s);
    }
    for (int i = firstOptionalStep; i < m_steps.size(); ++i)
        m_steps[i].optional = true;
    validateReadClassification();
}

QList<ConfigTransfer::Step> ConfigTransfer::tableReadSteps(const QVector<int> &ranges,
                                                           const DeviceCapacity &capacity,
                                                           const QVector<int> &labelSlots) const
{
    QList<Step> steps;
    // Each table over its range, in chunks sized by the response cap. A table
    // the firmware lacks has range 0 and gets no read at all — which is also
    // what an older firmware's NACK on an optional read amounts to, so the two
    // read the same downstream.
    auto addReads = [&](quint8 cmd, DeviceTable table, int chunk, const QString &what) {
        const int max = ranges.value(int(table));
        for (int i = 0; i < max; i += chunk) {
            const int count = qMin(chunk, max - i);
            Step s;
            s.cmd = cmd;
            s.payload = rangeHeader(quint16(i), quint16(count));
            s.stage = QStringLiteral("Reading %1 (%2/%3)").arg(what).arg(i + count).arg(max);
            s.table = int(table);
            steps.append(s);
        }
    };
    addReads(CMD_READ_MSG_CFG, DeviceTable::Messages, READ_CHUNK_MESSAGES,
             QStringLiteral("messages"));
    addReads(CMD_READ_SIG_CFG, DeviceTable::Signals, READ_CHUNK_SIGNALS,
             QStringLiteral("channels"));
    addReads(CMD_READ_MATH_CFG, DeviceTable::Math, READ_CHUNK_MATH, QStringLiteral("math"));
    addReads(CMD_READ_COND_CFG, DeviceTable::Conditions, READ_CHUNK_CONDITIONS,
             QStringLiteral("conditions"));
    // Older firmware NACKs the counter/timer/constant reads — tolerated, tables
    // stay empty.
    const int firstOptionalStep = steps.size();
    addReads(CMD_READ_COUNTER_CFG, DeviceTable::Counters, READ_CHUNK_COUNTERS,
             QStringLiteral("counters"));
    addReads(CMD_READ_TIMER_CFG, DeviceTable::Timers, READ_CHUNK_TIMERS,
             QStringLiteral("timers"));
    addReads(CMD_READ_CONST_CFG, DeviceTable::Constants, READ_CHUNK_CONSTANTS,
             QStringLiteral("constants"));
    addReads(CMD_READ_RELAY_CFG, DeviceTable::Relays, READ_CHUNK_RELAYS,
             QStringLiteral("relays"));
    addReads(CMD_READ_TABLE2X16_DEF, DeviceTable::Tables2x16Def, READ_CHUNK_TABLES_2X16_DEF,
             QStringLiteral("2x16 tables"));
    addReads(CMD_READ_TABLE2X16_OUT, DeviceTable::Tables2x16Out, READ_CHUNK_TABLES_2X16_OUT,
             QStringLiteral("2x16 table values"));
    // The 8x8 pair took the retired 4x4's slots 10 and 11, which pushed the
    // integrators to 12 — see the table-index note in runNext(). The row table
    // is read over its FLAT range (the unit's row capacity, 64 on every
    // firmware so far), not per table: the device stores it as one table and
    // the t*8 grouping is the reader's arithmetic, not the wire's.
    addReads(CMD_READ_TABLE8X8_DEF, DeviceTable::Tables8x8Def, READ_CHUNK_TABLES_8X8_DEF,
             QStringLiteral("8x8 tables"));
    addReads(CMD_READ_TABLE8X8_ROW, DeviceTable::Tables8x8Row, READ_CHUNK_TABLES_8X8_ROW,
             QStringLiteral("8x8 table values"));
    addReads(CMD_READ_INTEG_CFG, DeviceTable::Integrators, READ_CHUNK_INTEGRATORS,
             QStringLiteral("integrators"));
    // The script, table 13. Read back as BYTECODE, which is not the source and
    // cannot be turned into it — so a Get still cannot recover an EDITABLE
    // script. What it does now is KEEP the image: mapFromDevice validates these
    // chunks and stores them in Configuration::scriptBytecode(), so sending the
    // configuration back restores the same script byte for byte instead of
    // silently removing it.
    //
    // Read over the table's range, like every other table: its full capacity,
    // where the reply carries the device's stored chunks followed by zeros for
    // the rest (engine_table_read zero-fills past the active prefix), or on a
    // unit that takes a plan as far as its configuration holds. The mapper is
    // what trims either back down to the header, the code and (bytecode
    // version 2) the link table after it.
    //
    // It would be read even without any of that, because the comparison in
    // main_window is byte-for-byte against what a Send would produce, and a
    // device whose script differs from the document's is exactly the difference
    // that comparison exists to report.
    addReads(CMD_READ_SCRIPT, DeviceTable::Script, READ_CHUNK_SCRIPT, QStringLiteral("script"));
    // Transmit-CRC8 rules, table 14 (the firmware's ENGINE_TABLE_CRC8).
    // Optional like everything from the counters on: firmware without the
    // table NACKs ERR_INVALID_CMD, and the honest reading of that is "this
    // device stamps no checksums", not a failed Get.
    addReads(CMD_READ_CRC8_CFG, DeviceTable::Crc8, kReadChunkCrc8, QStringLiteral("CRC8 rules"));
    // UDS requests, table 15: none to read on a unit without the table.
    addReads(CMD_READ_UDS_CFG, DeviceTable::Uds, kReadChunkUds, QStringLiteral("UDS requests"));
    // Lookup tables of any shape, tables 16 and 17: none to read on a unit
    // without them.
    addReads(CMD_READ_TABLE_DEF, DeviceTable::TableDefs, kReadChunkTableDefs,
             QStringLiteral("lookup tables"));
    addReads(CMD_READ_TABLE_DATA, DeviceTable::TableData, kReadChunkTableData,
             QStringLiteral("lookup table data"));
    // Message options, table 18 (store v26): none to read on a unit without it.
    addReads(CMD_READ_MSG_OPTIONS, DeviceTable::MsgOptions, kReadChunkMsgOptions,
             QStringLiteral("message options"));
    // PID controllers, table 19 (the same store): likewise.
    addReads(CMD_READ_PID_CFG, DeviceTable::Pid, kReadChunkPid, QStringLiteral("PID controllers"));
    // The names, from a unit that keeps them apart: a slot per record over each
    // table's range, like the records, so the lists line up with them.
    // Optional with the rest: a unit that fails them loses its names from this
    // Get, not the Get.
    if (capacity.labelsApart()) {
        const int readChunk = (2030 - 5) / LABEL_STORE_BYTES;
        auto addLabelReads = [&](quint8 kind, int max, const QString &what) {
            for (int i = 0; i < max; i += readChunk) {
                const int count = qMin(readChunk, max - i);
                Step s;
                s.cmd = CMD_READ_LABELS;
                s.payload = labelReadRequest(kind, i, count);
                s.stage = QStringLiteral("Reading %1 (%2/%3)").arg(what).arg(i + count).arg(max);
                s.captureLabels = kind;
                steps.append(s);
            }
        };
        const int channels = ranges.value(int(DeviceTable::Signals));
        addLabelReads(LABEL_KIND_MESSAGE, ranges.value(int(DeviceTable::Messages)),
                      QStringLiteral("message names"));
        addLabelReads(LABEL_KIND_SIGNAL, channels, QStringLiteral("channel names"));
        addLabelReads(LABEL_KIND_RELAY, ranges.value(int(DeviceTable::Relays)),
                      QStringLiteral("relay names"));
        // Phase 4, step 3b: the units over the channels read, and the value
        // names over as many as the running configuration declared, where
        // GET_USAGE says its names have them (labelSlots, a count per kind).
        if (labelSlots.size() > LABEL_KIND_UNIT)
            addLabelReads(LABEL_KIND_UNIT, channels, QStringLiteral("channel units"));
        if (labelSlots.size() > LABEL_KIND_VALUE_NAME)
            addLabelReads(LABEL_KIND_VALUE_NAME, labelSlots[LABEL_KIND_VALUE_NAME],
                          QStringLiteral("value names"));
        // Config Notes: as many slots as the running configuration declared.
        if (labelSlots.size() > LABEL_KIND_NOTE)
            addLabelReads(LABEL_KIND_NOTE, labelSlots[LABEL_KIND_NOTE], QStringLiteral("notes"));
    }
    for (int i = firstOptionalStep; i < steps.size(); ++i)
        steps[i].optional = true;
    return steps;
}

void ConfigTransfer::addProjectReads(int from, int to)
{
    const QString kb = QString::number((to + 1023) / 1024);
    for (int at = from; at < to; at += PROJECT_READ_MAX) {
        const int count = qMin(PROJECT_READ_MAX, to - at);
        Step s;
        s.cmd = CMD_READ_PROJECT;
        s.payload = projectRequest(at, count);
        s.stage = QStringLiteral("Reading the stored project (%1/%2 KB)")
                      .arg((at + count + 1023) / 1024)
                      .arg(kb);
        s.captureProject = true;
        s.optional = true;
        m_steps.append(s);
    }
}

QByteArray ConfigTransfer::configurationFingerprint(const DeviceTables &source)
{
    // The names where a Send puts them (settleLabels), so the tables a Send
    // writes and the tables a Get reads back agree on every name's place.
    DeviceTables tables = source;
    settleLabels(tables.messages, tables.messageLabels);
    settleLabels(tables.signalConfigs, tables.signalLabels);
    settleLabels(tables.relays, tables.relayLabels);
    const bool labelsApart = tables.capacity.labelsApart();
    const bool crc8Short = tables.capacity.crc8LongRules();
    const bool crc8Rule = tables.capacity.crc8Algorithms();
    const bool signalHigh = tables.capacity.selector32();
    QCryptographicHash hash(QCryptographicHash::Sha256);
    const auto addWord = [&](quint32 v) {
        char b[4];
        qToLittleEndian<quint32>(v, b);
        hash.addData(QByteArrayView(b, 4));
    };
    // Each table by its index in a Get's read-back switch, then how many
    // records up to the last one holding a nonzero byte (a unit reads every
    // slot past what a Send wrote as zeros), then those records as the unit
    // takes them.
    const auto addTable = [&](quint32 id, auto const &items,
                              const QVector<quint32> *high = nullptr) {
        using Item = std::decay_t<decltype(items[0])>;
        const Slice slice = sliceFor<Item>(labelsApart, crc8Short, signalHigh, crc8Rule);
        // A signal record's upper halves (store v24), its last 4 bytes.
        const auto highOf = [&](int i) {
            char b[4];
            qToLittleEndian<quint32>(high ? high->value(i) : 0u, b);
            return QByteArray(b, 4);
        };
        // A record's bytes as the unit takes them: one run, or two or three
        // (the 2.0's CRC8 record), the others empty for every other.
        const auto runOf = [&](int i, int which) {
            const char *item = reinterpret_cast<const char *>(items.constData() + i);
            return which == 0   ? QByteArrayView(item + slice.at, slice.bytes)
                   : which == 1 ? QByteArrayView(item + slice.at2, slice.bytes2)
                                : QByteArrayView(item + slice.at3, slice.bytes3);
        };
        const auto nonzero = [](QByteArrayView r) {
            return std::any_of(r.begin(), r.end(), [](char c) { return c != 0; });
        };
        int n = int(items.size());
        while (n > 0) {
            if (nonzero(runOf(n - 1, 0)) || nonzero(runOf(n - 1, 1)) || nonzero(runOf(n - 1, 2))
                || (slice.high && high && high->value(n - 1) != 0))
                break;
            --n;
        }
        addWord(id);
        addWord(quint32(n));
        for (int i = 0; i < n; ++i) {
            hash.addData(runOf(i, 0));
            if (slice.bytes2)
                hash.addData(runOf(i, 1));
            if (slice.bytes3)
                hash.addData(runOf(i, 2));
            if (slice.high)
                hash.addData(highOf(i));
        }
    };
    addTable(0, tables.messages);
    addTable(1, tables.signalConfigs, &tables.signalMuxHigh);
    addTable(2, tables.math);
    addTable(3, tables.conditions);
    addTable(4, tables.counters);
    addTable(5, tables.timers);
    addTable(6, tables.constants);
    addTable(7, tables.relays);
    addTable(8, tables.tables2x16Def);
    addTable(9, tables.tables2x16Out);
    addTable(10, tables.tables8x8Def);
    addTable(11, tables.tables8x8Row);
    addTable(12, tables.integrators);
    addTable(13, tables.scriptChunks);
    addTable(14, tables.crc8);
    // Lookup tables of any shape (store v25), only when there are some: every
    // configuration without them keeps the fingerprint it had, so a project
    // stored before them still opens with its configuration.
    if (!tables.tableDefs.isEmpty() || !tables.tableData.isEmpty()) {
        addTable(16, tables.tableDefs);
        addTable(17, tables.tableData);
    }
    // Message options (store v26), the same way, and the PID controllers.
    if (!tables.msgOptions.isEmpty())
        addTable(18, tables.msgOptions);
    if (!tables.pid.isEmpty())
        addTable(19, tables.pid);
    // The names, where they are apart from the records: up to the last one
    // that is not empty, each as its length and bytes.
    if (labelsApart) {
        const auto addNames = [&](quint32 kind, const QVector<QByteArray> &names) {
            int n = int(names.size());
            while (n > 0 && names[n - 1].isEmpty())
                --n;
            addWord(0x100u + kind);
            addWord(quint32(n));
            for (int i = 0; i < n; ++i) {
                const QByteArray name = names[i].left(LABEL_STORE_BYTES);
                addWord(quint32(name.size()));
                hash.addData(name);
            }
        };
        addNames(LABEL_KIND_MESSAGE, tables.messageLabels);
        addNames(LABEL_KIND_SIGNAL, tables.signalLabels);
        addNames(LABEL_KIND_RELAY, tables.relayLabels);
        // Phase 4, step 3b: the units and value names, where the unit keeps them.
        if (tables.capacity.keepsUnits())
            addNames(LABEL_KIND_UNIT, tables.unitLabels);
        if (tables.capacity.keepsValueNames())
            addNames(LABEL_KIND_VALUE_NAME, tables.valueNameLabels);
        if (tables.capacity.keepsNotes())
            addNames(LABEL_KIND_NOTE, tables.noteLabels);
    }
    return hash.result().left(kStoredProjectFingerprintBytes);
}

/* The guard behind a six-entry history. DeviceLink::isReadResponse() and
 * echoesRequestRange() are hand-maintained lists, and six read commands have
 * now shipped absent from them — constants, config name, relays, integrators,
 * device channels, and most recently READ_CRC8_CFG. The symptom was identical
 * every time: the device answered instantly, the GUI dropped the reply as
 * unclassified, and the step burned its whole timeout ("no response" in the
 * field, found on hardware, six times).
 *
 * The step flags say which replies must carry data — and which of those echo
 * a range header — INDEPENDENTLY of the lists, so the two can be compared the
 * moment a plan is built, before anything is sent. A disagreement fails the
 * transfer instantly with the fix in the message instead of a mystery
 * timeout, and the classification test builds real plans through this exact
 * check, so the seventh omission fails in the test run, not on a bench. */
void ConfigTransfer::validateReadClassification()
{
    const auto fault = [&](quint8 cmd, const QString &stage, const QString &why) {
        m_buildFault = QStringLiteral("Internal error at \"%1\": command 0x%2 %3 — fix the "
                                      "classification lists in device_link.cpp before this "
                                      "command ships.")
                           .arg(stage, QString::number(cmd, 16).toUpper().rightJustified(2, '0'),
                                why);
    };
    for (const Step &s : std::as_const(m_steps)) {
        const bool awaitsData = s.table != -1 || s.isVerify || s.captureName
                                || s.captureBusSetup || s.captureDeviceChannels
                                || s.captureDeviceChannelsExt || s.captureMsgPasswords
                                || s.captureLabels >= 0 || s.captureProject || s.captureUsage
                                || s.cmd == CMD_GET_STATUS;
        const bool rangeRead =
            s.table != -1 || s.isVerify || s.captureLabels >= 0 || s.captureProject;
        if (awaitsData && !DeviceLink::isReadResponse(s.cmd)) {
            fault(s.cmd, s.stage,
                  QStringLiteral("awaits a data reply that isReadResponse() would discard"));
            return;
        }
        if (rangeRead && !DeviceLink::echoesRequestRange(s.cmd)) {
            fault(s.cmd, s.stage,
                  QStringLiteral("is a range read that echoesRequestRange() does not know"));
            return;
        }
        if (!rangeRead && awaitsData && DeviceLink::echoesRequestRange(s.cmd)) {
            fault(s.cmd, s.stage,
                  QStringLiteral("has a fixed-shape reply that the range-echo check would "
                                 "discard"));
            return;
        }
    }
}

QString ConfigTransfer::planClassificationFaultForTest(bool getPlan,
                                                      const DeviceCapacity &capacity)
{
    ConfigTransfer t(nullptr, nullptr);
    if (getPlan) {
        t.buildGetSteps(capacity);
    } else {
        // One record per table, because the verify phase only enqueues steps
        // for non-empty tables — an empty container would silently exempt its
        // command from the very check this seam exists to run.
        DeviceTables tables;
        tables.capacity = capacity;
        tables.messages.resize(1);
        tables.signalConfigs.resize(1);
        tables.math.resize(1);
        tables.conditions.resize(1);
        tables.counters.resize(1);
        tables.timers.resize(1);
        tables.constants.resize(1);
        tables.relays.resize(1);
        tables.tables2x16Def.resize(1);
        tables.tables2x16Out.resize(1);
        tables.tables8x8Def.resize(1);
        tables.tables8x8Row.resize(1);
        tables.integrators.resize(1);
        tables.crc8.resize(1);
        tables.scriptChunks.resize(1);
        tables.tableDefs.resize(1);
        tables.tableData.resize(1);
        // And the 2.0's own tables, which a CAN Triple 2.0 target's plan has:
        // its UDS requests (store v23) and message options (store v26). A
        // check run for a CAN Triple alone never asked for them, which is how
        // the message options' read shipped unclassified.
        tables.uds.resize(1);
        tables.msgOptions.resize(1);
        tables.pid.resize(1);
        // A project too, on a unit that keeps one, so its writes and its
        // read-back are in the plan the check runs over.
        if (capacity.keepsProject())
            tables.storedProject = buildStoredProject(QByteArray(1, 'p'), StoredProjectHeader{});
        t.buildSendSteps(tables, /*verify=*/true, {}, /*saveToFlash=*/true,
                         /*configVersion=*/std::nullopt, {}, /*resetAfter=*/false);
    }
    return t.m_buildFault;
}

QList<QPair<quint8, QByteArray>>
ConfigTransfer::planGetRequestsForTest(const DeviceCapacity &capacity)
{
    ConfigTransfer t(nullptr, nullptr);
    t.buildGetSteps(capacity);
    QList<QPair<quint8, QByteArray>> out;
    for (const Step &s : std::as_const(t.m_steps))
        out.append(qMakePair(s.cmd, s.payload));
    return out;
}

void ConfigTransfer::runNext()
{
    if (m_cancelled) {
        emit finished(false, QStringLiteral("Cancelled"));
        deleteLater();
        return;
    }
    if (!m_buildFault.isEmpty()) {
        emit finished(false, m_buildFault);
        deleteLater();
        return;
    }
    if (m_index >= m_steps.size()) {
        if (m_isGet)
            emit tablesReady(m_readTables);
        emit finished(true, {});
        deleteLater();
        return;
    }
    const Step &step = m_steps[m_index];
    emit progress(m_index, m_steps.size(), step.stage);
    m_link->request(
        step.cmd, step.payload,
        [this, self = QPointer<ConfigTransfer>(this)](
            bool ok, quint8 errCode, const QByteArray &payload, const QString &error) {
            // The link holds this handler until the reply lands or the request
            // times out — which for a CLEAR can be tens of seconds with retries.
            // If the owning dialog is closed in that window, it takes this
            // ConfigTransfer (its child) with it, and the link then calls a
            // handler over freed memory. The QPointer, captured by value, is the
            // one thing that outlives the object: null here means we are gone,
            // so there is nothing left to drive and every `this` below would be
            // a use-after-free.
            if (!self)
                return;
            const Step &cur = m_steps[m_index];
            // An optional step tolerates ANY failure — a NACK and a timeout
            // alike. "Optional" means the transfer is complete without this
            // step's answer, and that is as true when the reply was lost as
            // when the device declined; errCode==0 (link failure) used to fall
            // through to the fatal path below, which made a single lost reply
            // on an optional read abort a whole Get. A skipIfUnsupported step
            // is narrower on purpose: only "the firmware doesn't know the
            // command" (ERR_INVALID_CMD) is tolerable — a real error like
            // ERR_FLASH_WRITE, or a timeout, stays fatal so it surfaces.
            const bool unsupported = errCode == ERR_INVALID_CMD;
            if (!ok && (cur.optional || (cur.skipIfUnsupported && unsupported))) {
                if (cur.cmd == CMD_SAVE_TO_FLASH)
                    m_flashSaveSkipped = true;
                // errCode == 0 is a LOST reply (a timeout past every retry), not
                // a device NACK. For an optional READ that means the table this
                // step would have filled is left EMPTY not because the device
                // has none but because we never heard the answer — a distinction
                // that is invisible in the result and dangerous to a caller
                // about to save it as a backup. Record it so such a caller can
                // refuse. (A device NACK, errCode != 0, is a truthful "not
                // present" and does not set this.)
                if (errCode == 0)
                    m_replyLost = true;
                if (cur.quietIfUnsupported && unsupported)
                    m_lacked.append(cur.cmd);
                else
                    m_skippedStages.append(QStringLiteral("%1 (%2)")
                                               .arg(cur.stage,
                                                    errCode ? DeviceLink::errorCodeText(errCode)
                                                            : QStringLiteral("no response")));
                if (cur.captureProject) {
                    // A project with a piece missing is no project: what was
                    // read goes, and the rest is not asked for. (Only steps
                    // after this one are removed, so `cur` stays where it is.)
                    m_readTables.storedProject.clear();
                    for (int i = m_steps.size() - 1; i > m_index; --i)
                        if (m_steps[i].captureProject)
                            m_steps.removeAt(i);
                }
                ++m_index;
                runNext();
                return;
            }
            // A verify read refused for want of the Get Configuration password
            // is not a failed verification — it is a verification that never
            // happened, and the two must not be treated alike.
            //
            // Everything ahead of this step was ACKed, so the device is holding
            // what was sent; the only thing missing is the proof, and this
            // connection cannot obtain it because a Send proves ACCESS_FN_SEND
            // and the reads are gated on ACCESS_FN_GET. Aborting here would be
            // the worst answer available: CLEAR_CONFIG has already erased the
            // unit and SAVE_TO_FLASH is still ahead, so the operation meant to
            // update the device would leave it wiped instead. Anyone who set a
            // Get password would have bricked their own updates. So drop the
            // rest of the read-back and carry on to the commit.
            //
            // A MISMATCH below stays fatal, and must. There the read SUCCEEDED
            // and came back with bytes other than the ones sent, which means the
            // device is not holding the configuration it was given — writing
            // that to flash would make a corrupt config the one it reloads at
            // every power-up. Silence about the contents is survivable; a
            // demonstrated disagreement about them is not.
            if (!ok && errCode == ERR_LOCKED && cur.isVerify) {
                m_verifySkipped = true;
                m_skippedStages.append(verifySkippedNote());
                while (m_index < m_steps.size() && m_steps[m_index].isVerify)
                    ++m_index;
                runNext();
                return;
            }
            if (!ok) {
                // Record WHY, so a caller can offer the right password instead
                // of repeating the device's word "locked" at the user. See
                // failedLocked() for why a Get can reach here having already
                // proved its own Get password.
                m_failedLocked = errCode == ERR_LOCKED;
                emit finished(false, QStringLiteral("%1 — %2")
                                         .arg(m_steps[m_index].stage,
                                              error.isEmpty() ? QStringLiteral("failed") : error));
                deleteLater();
                return;
            }
            const Step &step = m_steps[m_index];
            if (!step.expectedEcho.isEmpty() && payload != step.expectedEcho) {
                emit finished(false, QStringLiteral("%1 — device data does not match what was sent")
                                         .arg(step.stage));
                deleteLater();
                return;
            }
            if (step.captureName) {
                const int nul = payload.indexOf('\0');
                m_deviceConfigName = QString::fromUtf8(nul >= 0 ? payload.left(nul) : payload);
            }
            if (step.captureBusSetup) {
                // Three packed records, bus 1..3 in order: of 13 bytes from a
                // unit that sleeps (2.0 from 2.1.0), of 11 from every other,
                // whose records read as idle time 0. A reply of neither size
                // is left as "not read" rather than half-applied: a
                // partially-believed bus map is worse than an admitted guess,
                // because the guess at least tells the user to go and look.
                const int each = payload.size() == 3 * int(sizeof(ControlCanPayload))
                                     ? int(sizeof(ControlCanPayload))
                                 : payload.size() == 3 * CONTROL_CAN_V1_BYTES ? CONTROL_CAN_V1_BYTES
                                                                              : 0;
                if (each != 0) {
                    m_deviceBusSetup.resize(3);
                    for (int b = 0; b < 3; ++b) {
                        ControlCanPayload s{};
                        std::memcpy(&s, payload.constData() + b * each, size_t(each));
                        m_deviceBusSetup[b] = s;
                    }
                }
            }
            if (step.captureMsgPasswords
                && payload.size() == int(sizeof(MessagePasswordRecord))) {
                std::memcpy(&m_readTables.messagePasswords, payload.constData(),
                            sizeof(MessagePasswordRecord));
            }
            if (step.captureDeviceChannels && payload.size() > 0
                && payload.size() <= int(sizeof(DeviceChannelsConfig))
                && payload.size() % int(sizeof(quint16)) == 0) {
                // A SHORT reply is a PREFIX, not a failure — the mirror of what
                // the device does with a short write. Firmware that predates the
                // CAN diagnostic channels answers with just the two OnTime bytes,
                // and reading them is strictly better than discarding a
                // destination the device really is publishing into. Whatever the
                // reply does not cover keeps the field's SIG_MSG_NONE, which
                // reads as "this device publishes nothing there" — the same
                // answer a NACK gives, and the safe one either way.
                //
                // A reply that is not a whole number of destinations is treated
                // as unreadable rather than truncated: half a uint16 is a
                // corrupt index, not a short one.
                std::memcpy(&m_readTables.deviceChannels, payload.constData(),
                            size_t(payload.size()));
            }
            if (step.captureDeviceChannelsExt && payload.size() > 0
                && payload.size() % int(sizeof(quint16)) == 0) {
                // The extended list is built to grow, so a reply may be LONGER
                // than this build's list: a newer unit publishing channels this
                // Manager has no catalogue entry for. Keep the entries both
                // know; the rest stay SIG_MSG_NONE. Shorter is a prefix, as for
                // the list above.
                const int n = qMin(payload.size(), int(sizeof(DeviceChannelsExtConfig)));
                std::memcpy(&m_readTables.deviceChannelsExt, payload.constData(), size_t(n));
            }
            if (step.captureLabels >= 0) {
                // u8 kind, u16 start, u16 count, then the names. The start is
                // the one asked for, and never behind what is already read (a
                // stale or repeated reply). It may be AHEAD of it: the reads are
                // optional, and a chunk the unit refused costs only its names,
                // which stay empty, not the Get.
                QVector<QByteArray> &labels =
                    step.captureLabels == LABEL_KIND_MESSAGE      ? m_readTables.messageLabels
                    : step.captureLabels == LABEL_KIND_SIGNAL     ? m_readTables.signalLabels
                    : step.captureLabels == LABEL_KIND_UNIT       ? m_readTables.unitLabels
                    : step.captureLabels == LABEL_KIND_VALUE_NAME ? m_readTables.valueNameLabels
                    : step.captureLabels == LABEL_KIND_NOTE       ? m_readTables.noteLabels
                                                                  : m_readTables.relayLabels;
                const int asked = quint8(step.payload[1]) | (quint8(step.payload[2]) << 8);
                const int start = payload.size() >= 5
                                      ? (quint8(payload[1]) | (quint8(payload[2]) << 8)) : -1;
                const int count = payload.size() >= 5
                                      ? (quint8(payload[3]) | (quint8(payload[4]) << 8)) : 0;
                if (start != asked || start < labels.size()
                    || quint8(payload[0]) != step.captureLabels
                    || payload.size() < 5 + count * LABEL_STORE_BYTES) {
                    emit finished(false, QStringLiteral("%1 — out-of-order device response")
                                             .arg(step.stage));
                    deleteLater();
                    return;
                }
                labels.resize(start); // a refused chunk before this one: no names
                // A value name is binary up front (ValueNameLabel), and a notes
                // slot may end inside a character: both kept whole.
                const bool whole = step.captureLabels == LABEL_KIND_VALUE_NAME
                                   || step.captureLabels == LABEL_KIND_NOTE;
                for (int i = 0; i < count; ++i) {
                    const char *slot = payload.constData() + 5 + i * LABEL_STORE_BYTES;
                    labels.append(whole ? QByteArray(slot, LABEL_STORE_BYTES)
                                        : QByteArray(slot, int(qstrnlen(slot, LABEL_STORE_BYTES))));
                }
            }
            if (step.table >= 0) {
                bool placed = false;
                const bool apart = m_readTables.capacity.labelsApart();
                // These indices ARE the firmware's EngineTable enum values, and
                // the correspondence is not decorative: engine_core.c uses the
                // enum value as the flash-layout index, so the two lists have to
                // be read side by side whenever either changes. Retiring the 4x4
                // freed 10; the 8x8 Def and Row pair took 10 and 11, and the
                // integrators moved 11 -> 12 rather than leaving a hole, which
                // is what keeps the firmware's
                // "ENGINE_TABLE_INTEGRATORS + 1 == FLASH_NUM_TABLES" assertion
                // true at 13 tables.
                switch (step.table) {
                case 0:
                    placed = appendItems(m_readTables.messages, payload,
                                         sliceFor<CanMessageConfig>(apart));
                    break;
                case 1:
                    placed = appendItems(m_readTables.signalConfigs, payload,
                                         sliceFor<CanSignalConfig>(
                                             apart, false, m_readTables.capacity.selector32()),
                                         &m_readTables.signalMuxHigh);
                    break;
                case 2: placed = appendItems(m_readTables.math, payload); break;
                case 3: placed = appendItems(m_readTables.conditions, payload); break;
                case 4: placed = appendItems(m_readTables.counters, payload); break;
                case 5: placed = appendItems(m_readTables.timers, payload); break;
                case 6: placed = appendItems(m_readTables.constants, payload); break;
                case 7:
                    placed = appendItems(m_readTables.relays, payload, sliceFor<RelayConfig>(apart));
                    break;
                case 8: placed = appendItems(m_readTables.tables2x16Def, payload); break;
                case 9: placed = appendItems(m_readTables.tables2x16Out, payload); break;
                case 10: placed = appendItems(m_readTables.tables8x8Def, payload); break;
                case 11: placed = appendItems(m_readTables.tables8x8Row, payload); break;
                case 12: placed = appendItems(m_readTables.integrators, payload); break;
                case 13: placed = appendItems(m_readTables.scriptChunks, payload); break;
                case 14:
                    placed = appendItems(m_readTables.crc8, payload,
                                         sliceFor<Crc8Config>(
                                             apart, m_readTables.capacity.crc8LongRules(), false,
                                             m_readTables.capacity.crc8Algorithms()));
                    break;
                case 15: placed = appendItems(m_readTables.uds, payload); break;
                case 16: placed = appendItems(m_readTables.tableDefs, payload); break;
                case 17: placed = appendItems(m_readTables.tableData, payload); break;
                case 18: placed = appendItems(m_readTables.msgOptions, payload); break;
                case 19: placed = appendItems(m_readTables.pid, payload); break;
                }
                if (!placed) {
                    emit finished(false, QStringLiteral("%1 — out-of-order device response")
                                             .arg(step.stage));
                    deleteLater();
                    return;
                }
            }
            if (step.captureProject) {
                // u32 offset, u16 count, then the bytes: the reply to the read
                // asked for, starting where what has been read so far ends.
                // Last in this handler, because planning the body's reads
                // appends to m_steps, which `step` points into.
                const QByteArray asked = step.payload;
                const QString stage = step.stage;
                const int count = int(qFromLittleEndian<quint16>(asked.constData() + 4));
                const int offset = int(qFromLittleEndian<quint32>(asked.constData()));
                if (payload.size() != 6 + count || payload.left(6) != asked
                    || offset != m_readTables.storedProject.size()) {
                    // Not the reply asked for, or a gap where a read was
                    // refused or lost: the project is not read, and the rest of
                    // it is not asked for. The configuration stands on its own.
                    m_readTables.storedProject.clear();
                    for (int i = m_steps.size() - 1; i > m_index; --i)
                        if (m_steps[i].captureProject)
                            m_steps.removeAt(i);
                    m_skippedStages.append(QStringLiteral("%1 (the unit's replies did not "
                                                          "fit together)")
                                               .arg(stage));
                } else {
                    m_readTables.storedProject += payload.mid(6);
                    StoredProjectHeader header;
                    if (offset == 0
                        && parseStoredProjectHeader(m_readTables.storedProject, &header)
                               == StoredProjectState::Valid)
                        addProjectReads(kStoredProjectHeaderBytes,
                                        kStoredProjectHeaderBytes + int(header.bodyBytes));
                }
            }
            if (step.captureUsage) {
                // What the running configuration holds, table by table: the
                // reads of its records and names, planned right behind this
                // step. Last in this handler, because that inserts into
                // m_steps, which `step` points into.
                QVector<int> ranges, labelSlots;
                if (!usageRanges(payload, &ranges, &labelSlots)) {
                    emit finished(false, QStringLiteral("%1 — the device's answer could not be read")
                                             .arg(step.stage));
                    deleteLater();
                    return;
                }
                const QList<Step> reads = tableReadSteps(ranges, m_readTables.capacity, labelSlots);
                for (int i = 0; i < reads.size(); ++i)
                    m_steps.insert(m_index + 1 + i, reads[i]);
                validateReadClassification();
            }
            ++m_index;
            runNext();
        },
        step.timeoutMs);
}

} // namespace ct
