// What a configuration may use on its target, said in one place.
//
// The CAN Triple 2.0 runs things the original CAN Triple does not, and some of
// them came with a later 2.0 firmware than others. A document is made for one
// TARGET (File > New, File > Target Firmware; Configuration::capacity()), and
// each editor offers a feature only where that target has it. Elsewhere the
// control is greyed, with targetLacksText() as its tooltip, so a configuration
// says what its target can't do while it is being made, not at Check Channels
// or a Send. Those still check everything (validation.cpp, unit_target.h): this
// is the first line, not the only one.
//
// A feature is asked of the target's capacity report rather than of its board,
// because that is what decides it: UDS requests came with 2.0.4, and received
// compound identifiers of 4 bytes reached the original CAN Triple in 1.0.16.
#pragma once

#include <QString>

#include "../protocol/capacity.h"

namespace ct {

enum class TargetFeature {
    UdsRequests,       // a message that asks an ECU for data (UDS over ISO 15765-2)
    Crc8WholeId,       // a CRC8 element taking the whole identifier
    Crc8DataRuns,      // a CRC8 element taking a run of data bytes
    Crc8FdBytes,       // CRC8 positions past byte 7, in a CAN FD frame
    Crc8LongRules,     // CRC8 rules of more than CRC8_MAX_ELEMENTS elements
    FastData,          // CAN FD data phases of 4, 5 and 8 Mbit/s
    BrsPerMessage,     // a CAN FD transmit message sent without the bit rate switch
    RetainedChannels,  // any channel's value kept across power cycles
    Selector32,        // compound identifiers of 4 bytes, on transmitted messages
    Selector32Receive, // compound identifiers of 4 bytes, on received messages
    FlexibleTables,    // lookup tables past 16 sites / 8 x 8, of 3 axes, each number in its own type
    MovingAverages,    // the maths op EMA, an exponential moving average
    ScriptFrames,      // the device script's frame buffers: buffer(), message(), send()
    // The gateway's functions of a CAN Triple 2.0 from firmware 2.1.0:
    TxModes,           // a message sent on a change, on an event or on receipt of another
    AliveCounters,     // an alive counter stepped in each frame a message sends
    RxIdMask,          // a received message taking a range of identifiers under a mask
    BusSleep,          // vehicle sleep: none of its own traffic while the watched buses are quiet
    ChecksumAlgorithms, // a checksum rule's CRC-16, SUM, XOR, nibbles and Data ID
    MemoryMaths,       // the maths ops RATE, SLEW, HOLD, MAXHOLD and MINHOLD
    DiagResponder,     // a transmit message answering a diagnostic request, as an ECU
    UdsRequestChannels, // channels packed over a UDS request's bytes
    PidControllers,    // closed loops the unit runs itself (Calculations > PID Controllers)
    ScriptTables,      // a device script reading a lookup table: table() in Lua
};

bool targetHas(const DeviceCapacity &target, TargetFeature feature);

// What a control greyed for `feature` says, as its tooltip; empty when the
// target has it. On an original CAN Triple: that it needs a CAN Triple 2.0, and
// how to make the configuration one. On a CAN Triple 2.0 whose firmware came
// before the feature: that it needs newer firmware, and which where that is
// known.
QString targetLacksText(const DeviceCapacity &target, TargetFeature feature);

// The product a target is: "CAN Triple 2.0", or "CAN Triple" for the original,
// whose numbers this program's built-in ones are.
QString targetProductName(const DeviceCapacity &target);

// The firmware version a target came from, when it says: `firmware`, or for a
// file saved before that was kept, the "(firmware 2.0.11)" its label carries.
// Empty when neither says.
QString targetFirmwareVersion(const DeviceCapacity &target);

// The target at a glance, for the status bar and the Target Firmware window:
// "CAN Triple 2.0 · firmware 2.0.11", "CAN Triple 2.0 · device on COM43",
// "CAN Triple · built-in numbers".
QString targetSummary(const DeviceCapacity &target);

} // namespace ct
