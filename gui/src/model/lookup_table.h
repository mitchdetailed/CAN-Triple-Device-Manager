// What a LookupTable (comms_types.h) needs beyond its own data: the type each
// axis keeps its sites in (its own, or its input channel's: Default), whether a
// number fits a type, the largest table a target runs, and the table packed
// for a CAN Triple 2.0 that keeps tables of any shape (wire_structs.h, LOOKUP
// TABLES) and back. The editor, Check Channels and the mapper all ask here, so
// the three agree on what a table holds.
#pragma once

#include <QByteArray>
#include <QString>
#include <QStringList>

#include "../protocol/capacity.h"
#include "../protocol/wire_structs.h"
#include "comms_types.h"

namespace ct {

class Configuration;

// A number's type as a table keeps it: a data type (u8 u16 u32 s8 s16 s32
// float) and the decimal places it counts in. A stored integer is the value
// times 10^decimals; a float is the value itself, its decimals only how it is
// shown.
struct TableNumberType {
    QString dataType = QStringLiteral("float");
    int decimalPlaces = 0;
    bool operator==(const TableNumberType &o) const
    {
        return dataType == o.dataType && decimalPlaces == o.decimalPlaces;
    }
};

// The data types an axis may be kept in, in the order the editor offers them:
// a channel's types without boolean (an axis of two sites holds 0 and 1 as a
// u8 does).
const QStringList &tableAxisTypes();

// The channel's own data type and decimal places, from the document's
// catalogue (user channels, the outputs of its calculations, the device's
// channels): false for a channel the document does not know. A boolean reads
// as a u8 of no decimals, and a channel with no type chosen yet as a float.
bool channelNumberType(const Configuration &config, const QString &channel,
                       TableNumberType *out);

// The type an axis keeps its sites in: its own, or on Default its channel's,
// as the channel is now. A channel the document does not know reads as a float
// with the axis's own decimals, so nothing is refused for want of a type.
TableNumberType resolveAxisType(const Configuration &config, const TableAxis &axis);

// The type a table's values are in: its output channel's own, as the
// document's catalogue has it now (set in Edit Custom Channel, as any
// channel's is; a boolean is a u8 of no decimals), or, for an output the
// catalogue does not hold yet, the type the table was entered in
// (LookupTable::dataType and decimalPlaces).
TableNumberType tableValueType(const Configuration &config, const LookupTable &table);

// The values a type holds, lo..hi, and the step between them (10^-decimals;
// 0 for a float).
void numberTypeRange(const TableNumberType &type, double *lo, double *hi, double *step = nullptr);

// Whether `v` is held exactly: inside the type's range and a whole number of
// its steps. A float holds any finite number a float can.
bool fitsNumberType(double v, const TableNumberType &type);

// TABLE_TYPE_* for a data type, float for one this does not know; and back.
quint8 tableTypeCode(const QString &dataType);
QString tableTypeName(quint8 code);

// The most sites an axis of a table of `axes` axes may have on a target:
// TABLE_MAX_SITES on a CAN Triple 2.0 that keeps tables of any shape;
// otherwise what its 2x16 (16, a 1-axis table) or 8x8 (8 a side, a 2-axis one)
// holds, and 0 for a 3-axis one, which it does not run.
int maxTableSites(const DeviceCapacity &target, int axes);

// Put each axis an older document's tables brought in as float (tables
// `first` up to `end`, -1 for the last: LookupTable::fromTable2x16 /
// fromTable8x8) on Default where every site fits its channel's own type, so
// they read as the person meant them. One that does not fit stays float, shown
// at its channel's decimals.
void adoptChannelTypes(Configuration &config, int first = 0, int end = -1);

// After a Get, whose tables come back with every axis's type spelled out: an
// axis kept in exactly its channel's own type and decimals reads as Default,
// which is what the person most likely chose and what follows the channel
// from then on. An older unit's 2x16 and 8x8 come back as floats, and go
// through adoptChannelTypes instead.
void adoptMatchingTypes(Configuration &config, int first = 0);

// A table packed for a unit that keeps tables of any shape: its Def with
// everything but the signal and chunk indices filled in, and its numbers as
// tableLayout lays them out (zero-padded to whole chunks). `error` says why a
// table cannot go, with the Def left empty; `floatValues` is set when the
// values do not all fit the output's type and went as floats instead, which
// Check Channels warns of.
struct PackedTable {
    TableDef def{};
    QByteArray bytes;
    QString error;
    bool floatValues = false;
};
PackedTable packTable(const Configuration &config, const LookupTable &table);

// The reverse, for a Get: a table's shape, types and numbers out of its Def
// and its block of chunks (channel names are the caller's). False when the Def
// is not a table this build can read (its counts, types or block).
bool unpackTable(const TableDef &def, const QByteArray &block, LookupTable *table);

// INVERT (Tables > Invert…): the table that reads a table the other way round,
// giving one of its inputs from its output — the throttle a torque map needs
// for a torque, the duty a flow table needs for a flow. The input solved for,
// `axis`, becomes an axis of output values, read from `inputChannel` (what the
// table outputs), and the new table's values are that input, written to
// `outputChannel`; any other axes stay as they were. Each line of the table
// along `axis` (one per combination of the other axes' sites) is inverted on
// its own, between its sites as the table interpolates them, so it must only
// rise or only fall along it; a flat stretch gives one of its sites for its
// output, which `problems` names.
//
// The new axis's sites: for a 1-axis table, the table's own values
// (`atValues`), which makes the inverse exact, every site of it; otherwise, and
// for a table of more axes, `sites` evenly spaced from `from` to `to`, where
// each line is read between its values and held at its ends.
struct TableInversion {
    int axis = 0;          // 0 X, 1 Y, 2 Z
    QString inputChannel;  // the new axis's input
    QString outputChannel; // the new table's output
    bool atValues = true;  // 1-axis tables only
    int sites = 0;
    double from = 0;
    double to = 0;
};
struct InvertedTable {
    LookupTable table;
    QString error;         // why there is no inverse; empty when there is
    QStringList problems;  // what the inverse cannot say exactly
};
InvertedTable invertTable(const Configuration &config, const LookupTable &forward,
                          const TableInversion &how);
// The smallest and largest of a table's values; false for a table with none.
bool tableValueRange(const LookupTable &table, double *lo, double *hi);

} // namespace ct
