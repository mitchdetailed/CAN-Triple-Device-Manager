#pragma once

// OBD-II ANSWERS (a CAN Triple 2.0 from firmware 2.1.0): a set of diagnostic
// answers (CommsSection::TxMode::OnRequest) that makes the unit an ECU an
// OBD-II scan tool, a phone app or a gauge can read over ISO 15765-4 — for an
// engine swap whose ECU speaks no OBD-II, or a car whose dash wants a value no
// module offers.
//
// What it makes, on one bus, at one ECU's addresses:
//   - a mode 01 answer for each PID given a source channel, the channel packed
//     into the PID's bytes with the standard's scaling (SAE J1979): the engine
//     speed x4 in two bytes, a temperature +40 in one;
//   - the "PIDs supported" answers (01 00, 01 20, ...) that say which, as far
//     as the last one answered, each telling the tool whether to ask for the
//     next;
//   - optionally the monitor status (01 01: no MIL, no codes), "no trouble
//     codes" for modes 03 and 07 and an acknowledgement for 04, the VIN (09 02)
//     and the ECU's name (09 0A) with mode 09's own supported answer (09 00).
//
// The answers are ordinary sections the author can edit afterwards; Check
// Channels says when a supported answer no longer matches the PIDs an address
// answers (obdSupportedMismatches).

#include <QByteArray>
#include <QList>
#include <QString>
#include <QStringList>

#include "comms_types.h"

namespace ct {

class Configuration;

// One mode 01 PID the generator knows: its bytes, the unit its source must be
// in, and the standard's scaling, physical = raw x factor + offset (the answer's
// transmit row carries the offset negated: a transmit row adds its offset on the
// way out).
struct ObdPid {
    int pid;
    const char *name;
    const char *unit;
    int bytes;
    double factor;
    double offset;
};

// The PIDs, in PID order.
const QList<ObdPid> &obdPids();
const ObdPid *obdPidFor(int pid);

// Where an ECU answers: 11-bit (0x7E0 + n, its answers on 0x7E8 + n, every
// ECU's 0x7DF) or 29-bit (0x18DA<ecu>F1, its answers on 0x18DAF1<ecu>, every
// ECU's 0x18DB33F1).
struct ObdAddresses {
    bool extended = false;
    int ecu = 0; // 11-bit: 0..7; 29-bit: the ECU's address byte (the engine's is 0x10)
    quint32 request() const;
    quint32 answer() const;
    quint32 functional() const;
};

struct ObdAnswerSpec {
    ObdAddresses addresses;
    int padByte = 0x00; // -1: not padded
    // Mode 01 PIDs and the channel each is read from.
    QList<QPair<int, QString>> pids;
    bool monitorStatus = true; // 01 01: MIL off, no codes, no monitors
    bool noTroubleCodes = true; // 03 and 07 answer none, 04 is acknowledged
    QString vin;     // 17 characters, or empty: no 09 02
    QString ecuName; // up to 20 characters, or empty: no 09 0A
};

// The mode 01 "PIDs supported" bitmap for the block starting at `base` (0x00,
// 0x20, 0x40, ...): bit 31 is PID base + 1, bit 0 is base + 0x20 — set when any
// PID past the block is supported, so the tool asks for the next.
quint32 obdSupportedBits(const QList<int> &pids, int base);

// The answers, named "OBD 01 0C Engine speed" and so on. Sections only: the
// channels they read are the caller's.
QList<CommsSection> buildObdAnswers(const ObdAnswerSpec &spec);

// Check Channels: for each "PIDs supported" answer of mode 01 on a bus whose
// bitmap is not what the mode 01 answers on its address make it, a sentence
// saying so, keyed by the answer's name.
QList<QPair<QString, QString>> obdSupportedMismatches(const Configuration &config, int busIdx);

} // namespace ct
