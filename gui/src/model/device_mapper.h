// Translates the document model into the firmware's four config tables and
// back. Keeps the signal-index <-> channel-name maps used to label live
// value-stream data.
#pragma once

#include <QByteArray>
#include <QHash>
#include <QStringList>
#include <QVector>

#include "../protocol/capacity.h"
#include "../protocol/wire_structs.h"
#include "comms_types.h"

namespace ct {

class Configuration;

struct DeviceTables {
    // The firmware capacity these tables are sized against. mapToDevice fills
    // it from the document (every "table is full" below is judged against it),
    // a Get fills it with the unit's report (the range each table was read
    // over), and mapFromDevice hands it on to the document it rebuilds. It
    // travels WITH the tables because a table's size means nothing without
    // the ceiling it was checked against: 25 CRC8 rules is a full table on one
    // firmware and a comfortable one on another.
    DeviceCapacity capacity = DeviceCapacity::builtIn();
    QVector<CanMessageConfig> messages; // receive AND transmit (direction is a flag)
    QVector<CanSignalConfig> signalConfigs;
    // The upper halves of a signal's compound identifier and mask, one per
    // record where any is not 0 ((mask >> 16) << 16 | id >> 16): a CAN Triple
    // 2.0 from 2.0.6 (store v24) compares 32 bits and its record ends with
    // them, which ours has no room for. A Send writes them as the record's
    // last 4 bytes, a Get reads them back here. Empty past the last record
    // that has any; never filled for a 1.x, whose record keeps a RECEIVED
    // identifier's in its spare room (sigSetRxMuxHigh).
    QVector<quint32> signalMuxHigh;
    // The NAMES of those records and of `relays`, one per record, as a CAN
    // Triple 2.0 keeps them in its label store: up to capacity.labelBytes of
    // UTF-8, empty for none. mapToDevice fills them for every target, clipped
    // to what the target keeps whole (on a 1.x the records' own label fields
    // carry the same names, and these ride along unsent). A Get from a unit
    // whose names are apart fills them from CMD_READ_LABELS and leaves the
    // records' label fields empty; mapFromDevice prefers these when set.
    QVector<QByteArray> messageLabels;
    QVector<QByteArray> signalLabels;
    QVector<QByteArray> relayLabels;
    // What a CAN Triple 2.0 keeps beside the names (phase 4, step 3b).
    // unitLabels: one per signal record, its channel's unit (UTF-8, up to
    // LABEL_STORE_BYTES; empty for none). valueNameLabels: the configuration's
    // value names, each a whole LABEL_KIND_VALUE_NAME slot (valueNameSlot), in
    // record then value order. mapToDevice fills both for every target, like
    // the names; a Send writes them only to a unit that keeps them
    // (DeviceCapacity::keepsUnits / keepsValueNames). A Get fills them from
    // CMD_READ_LABELS, and mapFromDevice gives the channels it rebuilds their
    // units and value names from them.
    QVector<QByteArray> unitLabels;
    QVector<QByteArray> valueNameLabels;
    // CONFIG NOTES: the document's notes (Configuration::comments) as the label
    // store keeps them, LABEL_KIND_NOTE: UTF-8 in LABEL_STORE_BYTES slots, the
    // last zero-padded, 16 KB at the most. Mapped for every target; a Send
    // writes them only to a unit that keeps them (DeviceCapacity::keepsNotes),
    // and a Get from one reads them back.
    QVector<QByteArray> noteLabels;
    QVector<MathConfig> math;
    QVector<ConditionConfig> conditions;
    QVector<CounterConfig> counters; // firmware v3+
    QVector<TimerConfig> timers;     // firmware v3+
    QVector<ConstantConfig> constants; // firmware v6+
    QVector<RelayConfig> relays;       // firmware v11+ (message relay rules)
    // firmware v13+: the 1-axis 16-site table, split across two parallel
    // tables indexed in lockstep. These two ALWAYS have the same size — the
    // device only evaluates indices present in both.
    QVector<Table2x16Def> tables2x16Def;
    QVector<Table2x16Out> tables2x16Out;
    // The 2-axis 8x8 table, which replaced the 4x4. These two are NOT
    // index-aligned the way the 2x16 pair is: tables8x8Def[t] owns
    // tables8x8Row[t*8 .. t*8+7], so tables8x8Row is always exactly
    // TABLE_8X8_SITES times the size of tables8x8Def. Every table contributes
    // all eight rows even when it uses fewer Y sites — the unused ones are
    // zero-filled — because the device addresses a row by t*8 + y and a short
    // table would slide every later one out of position.
    QVector<Table8x8Def> tables8x8Def;
    QVector<Table8x8GridRow> tables8x8Row;
    QVector<IntegratorConfig> integrators; // firmware v16+ (rate accumulators)
    // Transmit-CRC8 rules (firmware store v8): one Crc8Config per stamped
    // transmit message, bound to `messages` by msg_idx — which is why the
    // mapper fills this INSIDE its message walk, where that index is known.
    // Every record here carries CRC8FLAG_ACTIVE, deliberately: whether the
    // stamp runs is decided by the stamped MESSAGE's own ACTIVE flag (an Off
    // bus deactivates the message, and an un-composed frame is never
    // stamped), so a rule uploaded without ACTIVE would encode nothing —
    // except ambiguity on read-back, where !ACTIVE is the only way to tell a
    // zero-filled slot from a record (msg_idx 0 is a valid message index).
    // On a target whose CRC8 records hold 8 elements (a CAN Triple 2.0 from its
    // store v22, DeviceCapacity::crc8LongRules), a rule of more takes
    // continuation records right after its own, flagged CRC8FLAG_CONTINUATION
    // and not ACTIVE, each holding the next 8 (wire_structs.h, LONG RULES); a
    // CRC8 table's count is records, not rules.
    QVector<Crc8Config> crc8;
    // UDS requests (wire_structs.h, UDS REQUESTS; a CAN Triple 2.0 from its
    // store v23): one record per UdsRequest section, naming its request and
    // response messages in `messages`. Empty for any other target.
    QVector<UdsConfig> uds;
    // Lookup tables of any shape (wire_structs.h, LOOKUP TABLES; a CAN Triple
    // 2.0 from store v25): a Def per table, and the 32-byte chunks its numbers
    // are kept in, a table's consecutive from its Def's first_chunk. Every
    // table of a document mapped for such a target goes here; for any other
    // target the tables go as the 2x16 and 8x8 records above, and these are
    // empty.
    QVector<TableDef> tableDefs;
    QVector<TableChunk> tableData;
    // MESSAGE OPTIONS (wire_structs.h; a CAN Triple 2.0 from store v26,
    // firmware 2.1.0): one record per message that does more than its record
    // says — sent on a change, on an event or on receipt, an alive counter, a
    // received identifier's mask — in msg_idx order, bound to `messages` by
    // index like the CRC8 rules and filled in the same walk. Empty for any
    // other target, which the mapper refuses those sections for.
    QVector<MessageOptionConfig> msgOptions;
    // PID CONTROLLERS (wire_structs.h; a CAN Triple 2.0 from store v26,
    // firmware 2.1.0): one record per active controller of the document, in
    // its order. Empty for any other target, which the mapper refuses them for.
    QVector<PidConfig> pid;
    // v16: the four document-wide message passwords. Not a table - one record
    // that rides in the config header, like deviceChannels. Every marked message
    // names one of these by slot instead of carrying a key of its own.
    MessagePasswordRecord messagePasswords{};
    // Where the firmware publishes the values it produces about itself. Not a
    // table: one small record that rides in the config header. Each entry is
    // SIG_MSG_NONE unless something in the document actually reads that device
    // channel, so an unused device channel costs no signal slot and no bytes.
    // Initialised through the factory, not a brace list — see its comment.
    DeviceChannelsConfig deviceChannels = unusedDeviceChannels();
    // The extended device channels (firmware 1.0.15, DEVCH_EXT_BASE onward),
    // carried by their own commands and stored beside the header, not in it.
    DeviceChannelsExtConfig deviceChannelsExt = unusedDeviceChannelsExt();
    // Compiled device-script bytecode, as 64-byte chunks (firmware store v5).
    // EMPTY when the document has no script — which is both the normal case and
    // what CLEARS a script off a device, since a Send writes each table as it
    // finds it.
    //
    // mapToDevice does NOT fill this. The compiler needs Lua and, more to the
    // point, needs the signal map that mapToDevice itself produces — so the
    // caller compiles and calls attachCompiledScript() below. Keeping the
    // circularity out of the mapper also keeps Lua out of every test that links
    // it.
    //
    // Going the OTHER way, a Get fills this from the device and mapFromDevice
    // keeps it: the image lands in Configuration::scriptBytecode() so a Send can
    // put the same script back byte for byte. That direction needs no Lua, only
    // the verifier — see scriptImageFromChunks() below.
    QVector<ScriptChunk> scriptChunks;
    // The STORED PROJECT (stored_project.h): on a Send, the bytes a CAN Triple
    // 2.0 is to keep with this configuration, header and body, or empty for
    // none, which leaves the unit with none; on a Get, what the unit held,
    // header and (when the header checked out) body, or empty from a unit
    // that keeps none. Never filled by the mapper: the document is not the
    // tables, and only the Send command and the update window's restore store
    // one. A sealed package never carries it.
    QByteArray storedProject;
};

struct MappingResult {
    DeviceTables tables;
    QHash<int, QString> signalToChannel;          // signal idx -> channel name
    QHash<QString, int> channelToSignal;          // lower-case name -> signal idx
    // Message row -> the Communications section it came from, whole (the
    // records' labels may be clipped). A UDS request's two messages both name
    // its section. What a device script names a message by (buffer() and
    // message(), script_compiler.h).
    QHash<int, QString> messageToSection;
    QStringList errors;                           // blocking problems
    QStringList warnings;
    // The configuration READS an extended device channel (firmware 1.0.15,
    // DEVCH_EXT_BASE onward): a table, a transmitted signal or the script names
    // one. Every device channel gets a slot whether read or not (mapToDevice),
    // so the slots cannot tell you this. A sealed package needs to know
    // (package_builder.cpp), because older firmware refuses the write that
    // publishes these channels.
    bool readsExtendedDeviceChannels = false;
    // Which of them, by id: the Send summary names what the connected unit
    // does not publish (the Tx Dropped counts before firmware 1.0.15, the
    // supply on a board that does not measure it). readsExtendedDeviceChannels
    // is "this list is not empty".
    QList<int> extendedDeviceChannelsRead;

    bool ok() const { return errors.isEmpty(); }
};

// Document -> firmware tables.
MappingResult mapToDevice(const Configuration &config);

// A LABEL_KIND_VALUE_NAME slot (wire_structs.h ValueNameLabel; phase 4, step
// 3b): the channel's record, the value, and the name clipped to VALUE_NAME_BYTES
// without splitting a character. And back: false for a slot that names nothing
// (its name empty).
QByteArray valueNameSlot(int signal, qint32 value, const QString &name);
bool readValueNameSlot(const QByteArray &slot, int *signal, qint32 *value, QString *name);

// Firmware tables -> document (lossy; names come from signal labels).
// Existing document content is replaced.
// `busSetup` is the device's ControlCanPayload[3] when CMD_READ_CAN_SETUP
// answered, and EMPTY when it did not (older firmware). Empty means UNKNOWN, not
// "all buses off": the mapper then assumes the firmware bring-up rates and adds
// a note telling the user to check, which is what every Get did before the
// command existed. Passing a wrongly-sized vector is treated the same way.
void mapFromDevice(const DeviceTables &tables, Configuration &config,
                   QStringList *notes = nullptr,
                   const QVector<ControlCanPayload> &busSetup = {});

// The three buses' CONTROL_CAN records (bus 1..3) for a configuration's bus
// settings: mode, rates, termination and (vehicle sleep, a CAN Triple 2.0 from
// 2.1.0) the idle time. A Send sends each unit as much of a record as it
// takes (config_transfer.cpp).
QVector<ControlCanPayload> busSetupsOf(const BusConfig bus[3]);

// Records per table, indexed by DeviceTable — the sizes a Send writes. A
// sealed package records these in its policy so the unit can be checked
// against a stream nobody but the device can read. Defined in plan_budget.cpp,
// beside the arithmetic that sizes a plan from it (memoryUseOf).
QVector<int> tableCountsOf(const DeviceTables &tables);

// Which of these tables a unit of capacity `device` cannot hold, one sentence
// each ("40 CRC8 rules, but this device holds 20"); empty when everything
// fits. The mapper sized the tables against the DOCUMENT's capacity, and the
// unit on the cable may be a smaller variant — or the document may have come
// from a larger one — so a Send asks this before CLEAR_CONFIG rather than
// finding out from an ERR_OUT_OF_BOUNDS half way through, with the unit
// already erased. Tables the device lacks entirely (capacity 0) are reported
// only when the configuration actually uses them. countsExceeding
// (capacity.h) over tableCountsOf().
QStringList tablesExceeding(const DeviceTables &tables, const DeviceCapacity &device);

// A compound identifier wider than 2 bytes, on `target`, of a message going
// `transmit`: the text empty when the target compares it; otherwise why not,
// and whether that refuses the configuration (error) or only needs a unit that
// compares it — a CAN Triple from 1.0.16, which the Send asks (warning).
// Validation and the mapper both ask this, so they cannot disagree.
struct SelectorWidthCheck {
    QString text;
    bool error = false;
};
SelectorWidthCheck checkSelectorWidth(const CompoundIdentifier &ident, const DeviceCapacity &target,
                                      bool transmit);

// A channel's compound identifier's upper halves, (mask << 16) | id, 0 for an
// identifier of 2 bytes, from whichever form the tables carry them in: beside
// the record (signalMuxHigh) for a CAN Triple 2.0, in a received channel's
// spare room for a CAN Triple (1.0.16; wire_structs.h, SIG_FLAG_RX_MUXHI_*),
// where the same bits on a 2.0's record mean other things.
quint32 signalMuxHighOf(const DeviceTables &tables, int signal);

// The tables in the record form of the unit they are about to be sent to: to a
// CAN Triple 2.0 that keeps its names apart (DeviceCapacity::labelsApart) the
// message, signal and relay records go without their names and the names
// follow them; to any other unit the records go whole. The mapper judged the
// tables against the DOCUMENT's target and fills every name both ways, so
// either form carries them, clipped to what that unit keeps; this only picks
// the form, from the unit on the cable. Sent in the document's form instead,
// the other kind of unit refuses the first record after its CLEAR, which on a
// CAN Triple erases the configuration in place. `device` is the unit's
// capacity report, or builtIn() for firmware without one. It carries one more
// fact about the unit, whether it keeps a stored project
// (DeviceCapacity::projectBytes), because that decides how long its CLEAR may
// take. A compound identifier's upper halves move into the unit's form too
// (signalMuxHighOf), and the bit that keeps a CAN Triple 2.0's channel goes to
// no unit that keeps none: on a CAN Triple from 1.0.16 it is a digit of a
// received identifier's mask.
DeviceTables tablesForUnit(const DeviceTables &tables, const DeviceCapacity &device);

// ---- The device script, as an image ---------------------------------------
//
// A retained script image is bytes off a wire that are about to be written back
// into a unit, so it is validated at BOTH ends of the trip — when a Get produces
// it and again before a Send emits it. The second check is not redundant: the
// image may have travelled through a .ct3 (or a hand-edited one) since the Get,
// and the Send that would install it happens after CLEAR_CONFIG has already
// erased the device. Refusing late is refusing after the damage.

// Would the DEVICE accept `image` as a script? This runs script_verify() — the
// firmware's own verifier, byte for byte the function the unit runs before it
// will execute a stored script — rather than a host-side opinion about the
// format, so a yes here is the unit's yes. *reason, when given, gets the
// verifier's verdict in words. `signalSlots` is the channel table the script
// may index — the unit's, when the caller knows which unit; this build's
// ceiling otherwise.
bool validateScriptImage(const QByteArray &image, QString *reason = nullptr,
                         int signalSlots = MAX_SIGNALS);

// One of the verifier's verdicts (SCRIPT_OK, SCRIPT_ERR_*) in words. Shared so
// that a refusal reads the same wherever it surfaces — the Get note, the Send
// refusal, the Script Editor's report on its own compiler's output, and the
// disassembler's reason for not listing an image. The enum's ordering is stable
// ABI precisely so a host can do this (script_vm.h, "Verifier results").
QString scriptVerifyText(quint8 code);

// What a Get made of the script chunks it read back.
//
// `present` and `image` answer two different questions and both are needed. A
// Get reads the script table's FULL capacity and the device zero-fills every
// slot past what it has stored (engine_table_read), so a unit with a perfectly
// good configuration and no script answers with 32 KB of zeros — which is not a
// fault and must not be reported as one. `present` is false there. It is true,
// with `image` empty and `error` set, only when the device really is holding
// something that is not a script this build would send back.
struct RetainedScript {
    QByteArray image;     // ScriptHeader + code, trimmed to code_bytes
    bool present = false; // the device's script table holds something
    QString error;        // why `image` is empty although something was there
};
RetainedScript scriptImageFromChunks(const QVector<ScriptChunk> &chunks,
                                     int signalSlots = MAX_SIGNALS);

// Helper shared with validation: computes the firmware extraction fields for
// a row. Returns false (with reason) when the current firmware cannot express
// the row (multi-byte big-endian, non-contiguous mask, span overflow).
struct ExtractionFields {
    quint16 startBit = 0;
    quint8 bitLength = 0;
    quint8 byteOrder = 0; // 0 Intel, 1 Motorola
    quint8 valueType = SIGNAL_TYPE_UINT16;
};
bool computeExtraction(const CommsChannelRow &row, SectionAlignment alignment,
                       int messageLengthBytes, ExtractionFields *out, QString *reason);

// The largest frame anything here can describe: 64 bytes of CAN FD.
constexpr int MAX_FRAME_BITS = 64 * 8;

// The most distinct compound identifiers the firmware's transmit composer
// serves per message — MAX_TX_MUX_IDS in firmware/src/engine_core.c, mirrored
// by hand because it is engine-internal and so has no protocol.h line for
// wire_structs.h to mirror. collectMuxIdentifiers stops collecting at this
// many and says nothing: variants past it are accepted on Send, stored, and
// never transmitted, so the host must do the warning (mapToDevice) and the
// load estimate (ct3check) from the same number.
constexpr int MAX_TX_MUX_IDS = 32;

// Which physical bits of the frame a row occupies, as absolute positions
// (byte × 8 + bit within the byte), in SIGNAL order — element 0 is the signal's
// LSB. The walk is the one computeExtraction validates and the firmware's
// engine_extract_raw performs: ascend the bit within the byte, then step to the
// next byte (Intel / Word Swap) or the previous one (Motorola / Normal).
//
// Deliberately frame-length agnostic, because its two callers ask different
// questions: the overlap check wants "which bits does this claim", the layout
// map wants "where do I draw it". Positions outside 0..MAX_FRAME_BITS-1 are
// dropped rather than wrapped, so a row that runs off either end of the frame
// comes back SHORTER than its bit length — which is how a caller detects it.
QList<int> rowBitPositions(const CommsChannelRow &row, SectionAlignment alignment);

} // namespace ct
