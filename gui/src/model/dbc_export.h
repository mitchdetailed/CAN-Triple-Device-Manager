// Writing a bus's messages as a DBC (Vector CANdb) file: the inverse of
// dbc_import.h, so a file written here imports back to the same rows.
//
// Each convention the importer undoes is done here: a Motorola field's start
// bit becomes its MOST significant bit again (dbcStartBitToLsb's inverse), a
// transmit row's offset is negated back (a DBC scales one way, physical =
// raw x factor + offset, where this application's transmit row ADDS its
// Offset before dividing - transmitRowFromDbcSignal), a compound message's
// identifiers become a multiplexor and its m<n> signals (muxSelectorForValue's
// inverse), a channel's value names become VAL_ at the raw values that decode
// to them, a float becomes SIG_VALTYPE_ 1, and a cyclic transmit message's
// period becomes GenMsgCycleTime.
//
// What is left out, each said in DbcExport::notes: a message marked Hidden or
// Protected (its protocol is exactly what the marking withholds; lower the
// marking to export it), a UDS request and a diagnostic answer (their data is
// ISO 15765-2's, not one frame's), a relay (it has no layout of its own), a
// compound message whose identifiers are not one field of the frame, and a
// second message with an identifier already written. A message that is Off is
// not written and needs no note.
#pragma once

#include <QString>
#include <QStringList>

namespace ct {

class ChannelCatalog;
class Configuration;
struct BusConfig;

struct DbcExport {
    QString text;         // the file, lines ending CR LF
    int messages = 0;     // BO_ lines written
    int signalCount = 0;  // SG_ lines written ("signals" is a Qt keyword macro)
    QStringList notes;    // each message left out or changed, and why
};

// `bus`, CAN `busIndex` + 1, as a DBC: units, ranges and value names from
// `catalog`'s channels. `toolVersion` names the program in the file's comment.
DbcExport exportDbc(const BusConfig &bus, const ChannelCatalog &catalog, int busIndex,
                    const QString &toolVersion);
// The same for bus `busIndex` (0..2) of `config`.
DbcExport exportDbc(const Configuration &config, int busIndex, const QString &toolVersion);

// The DBC start bit of a field whose least significant bit is `lsb`: the same
// bit in Intel order; in Motorola order the most significant bit, walked up
// from the least (dbcStartBitToLsb walks back down). -1 when that walk leaves
// the frame.
int lsbToDbcStartBit(int lsb, int bitLength, bool bigEndian);

// `name` as a DBC identifier, [A-Za-z_][A-Za-z0-9_]*: every other character an
// underscore, which the importer reads back as a space
// (channelNameFromDbcSignal), and an underscore first where it would start
// with a digit.
QString dbcIdentifier(const QString &name);

// A number as written in a DBC: the shortest text that reads back as `v`.
QString dbcNumber(double v);

} // namespace ct
