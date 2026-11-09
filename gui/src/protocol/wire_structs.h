// Packed mirrors of the CAN Triple firmware's protocol.h / config_types.h.
// Any change here must match ../../src (firmware) byte for byte.
#pragma once

#include <cstdint>
#include <cstring>

namespace ct {

// Command IDs
constexpr uint8_t CMD_GET_STATUS       = 0x01;
constexpr uint8_t CMD_WRITE_MSG_CFG    = 0x02;
constexpr uint8_t CMD_READ_MSG_CFG     = 0x03;
constexpr uint8_t CMD_WRITE_SIG_CFG    = 0x04;
constexpr uint8_t CMD_READ_SIG_CFG     = 0x05;
constexpr uint8_t CMD_WRITE_MATH_CFG   = 0x06;
constexpr uint8_t CMD_READ_MATH_CFG    = 0x07;
constexpr uint8_t CMD_WRITE_COND_CFG   = 0x08;
constexpr uint8_t CMD_READ_COND_CFG    = 0x09;
constexpr uint8_t CMD_SAVE_TO_FLASH    = 0x0A;
// 0x0B retired (was LOAD_FROM_FLASH). Its purpose — reloading a stored
// backup image over the live tables after a bad upload — predates the
// flash-resident single-copy store, under which the live tables ARE the
// stored image and there is no second copy to load. Do not reuse the opcode.
constexpr uint8_t CMD_CLEAR_CONFIG     = 0x0C;
constexpr uint8_t CMD_CONTROL_CAN      = 0x0D; // firmware v2+
constexpr uint8_t CMD_INJECT_CAN_FRAME = 0x0E;
constexpr uint8_t CMD_STREAM_VALUES     = 0x0F; // firmware v2+: payload u8 mask
constexpr uint8_t CMD_WRITE_COUNTER_CFG = 0x10; // firmware v3+: up/down counter table
constexpr uint8_t CMD_READ_COUNTER_CFG  = 0x11;
constexpr uint8_t CMD_WRITE_TIMER_CFG   = 0x12; // firmware v3+: timer table
constexpr uint8_t CMD_READ_TIMER_CFG    = 0x13;
constexpr uint8_t CMD_WRITE_CONST_CFG   = 0x14; // firmware v6+: constants table
constexpr uint8_t CMD_READ_CONST_CFG    = 0x15;
constexpr uint8_t CMD_WRITE_CONFIG_NAME = 0x16; // firmware v7+: 32-byte config name
constexpr uint8_t CMD_READ_CONFIG_NAME  = 0x17;
constexpr uint8_t CMD_RESET_DEVICE      = 0x18; // firmware v7+: reboot after ACK
constexpr uint8_t CMD_WRITE_RELAY_CFG   = 0x19; // firmware v11+: message relay table
constexpr uint8_t CMD_READ_RELAY_CFG    = 0x1A;
// 0x1B/0x1C were the v12 2x8 lookup table, retired in v13 and NOT reused: the
// v13 definition record is also 70 bytes, so a v12 device would accept one and
// misread it. Talking to v12 firmware now fails cleanly on ERR_INVALID_CMD.
// 0x1D/0x1E were the v12 4x4 lookup table. RETIRED with the record itself when
// the 8x8 replaced it, and deliberately NOT reused — the same discipline, for
// the same reason. It happens that a stale 4x4 host would fail the length check
// against an 8x8 device anyway (105-byte records against a 73-byte Def), but
// that is a coincidence of two sizes, not a guarantee: the next record to be
// given these ids might match, and a retired id that answers is a silent
// misread waiting for one. The 8x8 pair took fresh ids at 0x34 (see below).
constexpr uint8_t CMD_WRITE_TABLE2X16_DEF = 0x1F; // firmware v13+: 2x16 axis/dest/sites
constexpr uint8_t CMD_READ_TABLE2X16_DEF  = 0x20;
constexpr uint8_t CMD_WRITE_TABLE2X16_OUT = 0x21; // firmware v13+: 2x16 output values
constexpr uint8_t CMD_READ_TABLE2X16_OUT  = 0x22;
constexpr uint8_t CMD_WRITE_INTEG_CFG     = 0x23; // firmware v16+: integrators
constexpr uint8_t CMD_READ_INTEG_CFG      = 0x24;
// 0x25-0x28 were the v18 single configuration password. RETIRED in v19 and not
// reused — see firmware/include/protocol.h for why a retired ID stays retired.
// firmware v18+: device binding. GET_DEVICE_ID answers the 96-bit unique chip
// ID plus a status byte saying why the stored configuration is or is not
// running — the only way to tell "no configuration" from "a configuration
// belonging to another device", which look identical otherwise.
constexpr uint8_t CMD_GET_DEVICE_ID       = 0x29;
constexpr uint8_t CMD_WRITE_CONFIG_BINDING = 0x2A;
constexpr int CONFIG_UID_LEN            = 12; // 96-bit STM32 unique device ID
// firmware v19+: per-function access keys. READ_ACCESS_KEYS answers WHICH of
// the three passwords are set and never what they are; proving one is
// challenge-response over the 4-byte key.
constexpr uint8_t CMD_READ_ACCESS_KEYS    = 0x2B;
constexpr uint8_t CMD_WRITE_ACCESS_KEYS   = 0x2C;
constexpr uint8_t CMD_ACCESS_CHALLENGE    = 0x2D;
constexpr uint8_t CMD_ACCESS_RESPONSE     = 0x2E;
// RETIRED in 2.3.0 with the per-message key it proved. The id is kept — never
// reused — because what matters about it now is that the device answers
// ERR_INVALID_CMD, and something has to name the opcode that asserts it.
//
// The value of ERR_INVALID_CMD here is load-bearing, not incidental. Shipped
// 2.2.x Managers still send this before every Send; ERR_INVALID_CMD maps to
// wrongPassword = false, which those builds read as "keyless" and proceed past
// silently. Answer ERR_LOCKED instead and every one of them enters an
// unescapable password prompt loop. Nothing in this build sends it.
constexpr uint8_t CMD_MSG_ACCESS_RESPONSE = 0x40;
// 0x2F and 0x31 were the compiled-in fleet identity's read and prove. Retired,
// not reused, when the identity became the writable firmware licence
// (CMD_READ_LICENSE and friends) and the hardware record moved into OTP
// (CMD_GET_DEVICE_INFO). The one field of the old reply still consumed — the
// configuration version — has its own command below.
// Reads back what the three buses are running (mode / rate / FD rate /
// termination) as ControlCanPayload[3], bus 1..3 in order. CONTROL_CAN is
// write-only, so before this a Get had to assume the bring-up rates and say so.
constexpr uint8_t CMD_READ_CAN_SETUP      = 0x30;
// Device channels: values the DEVICE produces about itself, as opposed to the
// rest of a configuration, which tells it what to do with values from the bus.
// The host sends only a destination -- which signal slot the firmware should
// publish each into -- so this is configuration and rides with SAVE_TO_FLASH,
// not telemetry. Old firmware NACKs both with ERR_INVALID_CMD; the Send and Get
// steps are marked optional so that reads as "this device has no device
// channels" rather than as a failure.
constexpr uint8_t CMD_WRITE_DEVICE_CHANNELS = 0x32;
constexpr uint8_t CMD_READ_DEVICE_CHANNELS  = 0x33;
// Firmware 1.0.15: the EXTENDED device channels (DEVCH_EXT_BASE onward, the
// first of them CAN1..3 Tx Dropped), in their own pair so the pair above keeps
// its 41 entries exactly — Managers up to 1.2.6 discard a longer reply to it,
// and every device channel mapping with it. A WRITE of more entries than the
// unit knows is accepted and the extras dropped; a READ answers the unit's own
// count, of which this build keeps the ones it knows. Send- and Get-gated like
// the pair above; older firmware NACKs ERR_INVALID_CMD, so both steps are
// optional. The read is fixed-shape with no echo: in isReadResponse() only.
constexpr uint8_t CMD_WRITE_DEVICE_CHANNELS_EXT = 0x55;
constexpr uint8_t CMD_READ_DEVICE_CHANNELS_EXT  = 0x56;
// The 8x8 lookup table — the 4x4's replacement — carried in the shape v13 gave
// the 2x16: a definition record plus the grid, split because a combined record
// would be 73 + 8*32 = 329 bytes. Note WHICH limit forbids that, because it is
// no longer the obvious one: 329 fits the raised 496-byte payload cap. It does
// not fit MAX_PADDED_RECORD — flash_store programs one padded slot at a time
// through a 112-byte buffer and PAD8(329) is 336 — and that limit did not move.
//
// The grid is one record PER ROW rather than one blob, and that is the whole
// point of the shape. The device pads every record slot to 8 bytes, and
// PAD8(32) == 32, so table t's eight rows sit at row indices t*8..t*8+7 as 256
// BYTE-CONTIGUOUS bytes: the engine takes one pointer at row t*8 and indexes
// grid[y*8 + x], exactly as the retired 4x4's outputs[y*4 + x] did. No
// reassembly buffer, no cross-record arithmetic, no RAM. Chunking it any other
// way loses that.
//
// Fresh ids rather than the 4x4's — see the retirement note at 0x1D above.
constexpr uint8_t CMD_WRITE_TABLE8X8_DEF = 0x34;
constexpr uint8_t CMD_READ_TABLE8X8_DEF  = 0x35;
constexpr uint8_t CMD_WRITE_TABLE8X8_ROW = 0x36;
constexpr uint8_t CMD_READ_TABLE8X8_ROW  = 0x37;
// Transmit CRC8: a rule that stamps a CRC-8 into one byte of a transmit
// message's frame, after every other byte is final. See Crc8Config below.
// Ids sit past the script block — 0x38..0x3F are taken (FW update + scripts)
// and 0x40 is the retired CMD_MSG_ACCESS_RESPONSE above, which must keep
// answering ERR_INVALID_CMD for as long as 2.2.x Managers keep sending it.
constexpr uint8_t CMD_WRITE_CRC8_CFG     = 0x41;
// v16: the four document-wide message passwords. The READ returns the keys, not
// a set mask - see protocol.h for why this one is deliberately unlike
// CMD_READ_ACCESS_KEYS.
constexpr uint8_t CMD_WRITE_MSG_PASSWORDS = 0x43;
constexpr uint8_t CMD_READ_MSG_PASSWORDS  = 0x44;
constexpr uint8_t CMD_READ_CRC8_CFG      = 0x42;
// 2.0 line, store v23: the UDS request records (UdsConfig), a table like the
// others: a range write and a range read.
constexpr uint8_t CMD_WRITE_UDS_CFG      = 0x61;
constexpr uint8_t CMD_READ_UDS_CFG       = 0x62;
// 2.0 line, store v25: LOOKUP TABLES of any shape (TableDef, TableChunk), two
// tables like the others, each a range write and a range read.
constexpr uint8_t CMD_WRITE_TABLE_DEF    = 0x65;
constexpr uint8_t CMD_READ_TABLE_DEF     = 0x66;
constexpr uint8_t CMD_WRITE_TABLE_DATA   = 0x67;
constexpr uint8_t CMD_READ_TABLE_DATA    = 0x68;
// 2.0 line, store v26 (firmware 2.1.0): MESSAGE OPTIONS (MessageOptionConfig),
// what a message does beyond its record — how it is sent, its alive counter, a
// received identifier's mask — a table like the others.
constexpr uint8_t CMD_WRITE_MSG_OPTIONS  = 0x69;
constexpr uint8_t CMD_READ_MSG_OPTIONS   = 0x6A;
// Firmware 2.1.0: THE EVENT LOG (EventLogHeader, EventRecord below).
constexpr uint8_t CMD_READ_EVENT_LOG     = 0x6B;
constexpr uint8_t CMD_CLEAR_EVENT_LOG    = 0x6C;
// Firmware 2.1.0, store v26: PID CONTROLLERS (PidConfig below), a table like
// the others: a range write and a range read.
constexpr uint8_t CMD_WRITE_PID_CFG      = 0x6D;
constexpr uint8_t CMD_READ_PID_CFG       = 0x6E;

// The firmware licence: who this FIRMWARE is licensed to, and the key that
// proves it. Replaces the compiled-in fleet identity, which could only be
// changed by rebuilding and reflashing — fine for an identity, useless for a
// licence, which is a thing you issue and revise.
//
// THERE IS NO KEY FIELD HERE AND THERE IS NOT MEANT TO BE. The device never
// discloses the key in any form. It is written (derived, never as the
// passphrase) and afterwards it can only be PROVED, by answering a challenge.
// LicenseRecordPublic is the whole of what a host may learn.
//
// Sizes are BYTES, not characters — one non-ASCII character costs two to four
// of them, so the dialog clamps on bytes the way every other name field does.
constexpr uint8_t CMD_READ_LICENSE       = 0x46; // -> LicenseRecordPublic
constexpr uint8_t CMD_WRITE_LICENSE      = 0x47; // LicenseWritePayload; needs the key proved
constexpr uint8_t CMD_LICENSE_CHALLENGE  = 0x48; // -> a nonce
constexpr uint8_t CMD_LICENSE_RESPONSE   = 0x49; // HMAC-SHA256(updater password, nonce)
// The Firmware Key runs the OTHER WAY: the host picks the nonce and the device
// answers under its stored key. That direction is what makes the answer mean
// anything — a unit cannot pre-compute a reply to a challenge it has not been
// given — and it is the only use a key nobody may read can ever have.
constexpr uint8_t CMD_LICENSE_KEY_PROVE  = 0x4A; // challenge -> HMAC-SHA256
// The configuration's revision number out of the flash header: a u16, little-
// endian, 0 = unversioned. A READ with a fixed-shape reply and no echo, so it
// belongs in DeviceLink::isReadResponse() — and is listed there in the same
// edit that added it.
constexpr uint8_t CMD_READ_CONFIG_VERSION = 0x4B;
// v22 (firmware 1.0.8): the sealed install tunnel — firmware/include/seal.h
// and src/model/sealed_stream.h. SEAL_FRAME answers with the INNER command's
// own ACK or NACK, echoing the outer request's CRC like any write.
constexpr uint8_t CMD_SEAL_BEGIN = 0x4C; // salt[16]
constexpr uint8_t CMD_SEAL_FRAME = 0x4D; // u32le index || ciphertext || tag[16]
constexpr uint8_t CMD_SEAL_END   = 0x4E;
// v23 (firmware 1.0.9): the STM32 readout-protection level, one byte
// (0 off, 1 the flash cannot be read over the debug port, 2 permanent).
// A licensed unit sets level 1 itself at boot.
constexpr uint8_t CMD_GET_PROTECTION = 0x4F;
// v24 (firmware 1.0.10): the capacity report — how many of each table the
// firmware holds and each table's record size, read off the unit instead of
// assumed from the MAX_* constants below. The reply is a CapacityReportHeader
// followed by table_count CapacityEntry records in DeviceTable order (all
// three below). Ungated, fixed shape, no echo: it belongs in isReadResponse()
// and NOT in echoesRequestRange(). The same bytes sit in a .ctf at
// FW_CAPS_OFFSET (fw_image.h) behind FW_CAPS_MAGIC, so a host can ask a FILE
// the same question — protocol/capacity.h parses both. Older firmware NACKs
// ERR_INVALID_CMD, which reads as "the numbers this build always assumed"
// (DeviceCapacity::builtIn()).
//
// A CAN Triple from 1.0.16 also takes a REQUIREMENT CHECK: the request
// carrying a u16 of CapacityExtension.can_features bits, answered ACK when the
// unit has every one and ERR_INVALID_CMD when it lacks one (never the report).
// Earlier firmware refuses any request that carries a payload
// (ERR_INVALID_LEN). Only a sealed package's stream sends it, at its head,
// where its reply is the sealed frame's ACK (package_builder.cpp).
constexpr uint8_t CMD_GET_CAPACITY = 0x50;
constexpr uint8_t CAPACITY_REPORT_FORMAT = 1;
// The CAN Triple 2.0 line: format 1 followed by a CapacityExtension, which says
// what the unit holds besides its tables (today: its retained values). The 1.x
// line sends format 1 until 1.0.16, and then format 2 with the extension's
// head as far as can_features (the 1.x's CapacityExtensionHead).
constexpr uint8_t CAPACITY_REPORT_FORMAT_EXT = 2;
// v25 (firmware 1.0.12): channel overrides. SET pins one signal at a value in
// its physical units (OverridePayload below, 7 bytes) or releases it; LEASE
// keeps every override alive and CLEAR releases them all; both carry nothing.
// The firmware releases every override on its own when OVERRIDE_LEASE_MS pass
// without a SET or a LEASE, so a Manager that dies or loses its cable cannot
// leave a pinned value driving a transmit message — the Monitor Channels
// dialog refreshes the lease each second while anything is pinned. Ungated.
// An index that is not an active signal, or that a device channel is written
// to, is refused ERR_OUT_OF_BOUNDS; older firmware NACKs ERR_INVALID_CMD.
constexpr uint8_t CMD_SET_OVERRIDE = 0x51;
constexpr uint8_t CMD_OVERRIDE_LEASE = 0x52;
constexpr uint8_t CMD_CLEAR_OVERRIDES = 0x53;
constexpr int OVERRIDE_LEASE_MS = 3000;
// v26 (firmware 1.0.15): the hardware report — which board this unit is. There
// are two: the CAN Triple (1.x, a 48-pin STM32G473 behind an ST-LINK serial
// port) and the CAN Triple 2.0 (a 100-pin STM32G474 with native USB), and each
// takes its own firmware. The reply (HardwareReport below) names the family the
// running firmware was built for, what the silicon says (package code, flash
// size, debug ID), the board revision and its hardware options, and the running
// firmware and bootloader versions. Ungated, empty request, fixed shape, no
// echo: it belongs in isReadResponse() and NOT in echoesRequestRange(), and is
// listed there in the same edit. Older firmware NACKs ERR_INVALID_CMD, which
// reads as a CAN Triple 1.x (DeviceHardware::builtIn()) — every 2.0 ships with
// firmware that answers. protocol/hardware.h parses it.
constexpr uint8_t CMD_GET_HARDWARE = 0x54;
constexpr uint8_t HARDWARE_REPORT_FORMAT = 1;
constexpr uint8_t HW_FAMILY_CAN_TRIPLE = 1;   // the 1.x board
constexpr uint8_t HW_FAMILY_CAN_TRIPLE_2 = 2; // CAN Triple 2.0
constexpr uint8_t HW_REV_SOURCE_NONE = 0;     // not known: a 1.x board records none
constexpr uint8_t HW_REV_SOURCE_OTP = 1;      // the OTP board descriptor
constexpr uint8_t HW_REV_SOURCE_DEFAULT = 2;  // the family's first revision, assumed
constexpr uint8_t HW_REV_SOURCE_RECORD = 3;   // the OTP record's HW Version (2.0 from 2.1.0)
// Hardware the unit has AND its firmware drives. A bit a firmware does not know
// stays clear, so gating on a bit needs no firmware-version check beside it.
constexpr uint32_t HW_FEAT_TERMINATION = 0x00000001;  // termination switched in software
constexpr uint32_t HW_FEAT_XCVR_STANDBY = 0x00000002; // transceivers can stand by
constexpr uint32_t HW_FEAT_USB_LINK = 0x00000004;     // native USB, not an ST-LINK port
constexpr uint32_t HW_FEAT_QSPI_FLASH = 0x00000008;   // external QSPI flash
constexpr uint32_t HW_FEAT_FRAM = 0x00000010;         // external FRAM
constexpr uint32_t HW_FEAT_RGB_LEDS = 0x00000020;     // RGB status LEDs
constexpr uint32_t HW_FEAT_SUPPLY_SENSE = 0x00000040; // measures its supply voltage
// The package codes the two boards' parts report, and the debug ID both share.
constexpr uint8_t HW_PACKAGE_LQFP48 = 0x0B;
constexpr uint8_t HW_PACKAGE_LQFP100 = 0x02;
constexpr uint16_t HW_DEV_ID_STM32G47X = 0x469;

constexpr int LICENSE_MANUFACTURER_LEN = 32;
constexpr int LICENSE_MODEL_LEN        = 32;
constexpr int LICENSE_VERSION_LEN      = 8;
constexpr int LICENSE_KEY_LEN          = 16; // the DERIVED key, never the passphrase
constexpr int LICENSE_PASSPHRASE_MAX   = 32; // characters the user may type

// TWO SECRETS. The FW Updater Password is the GATE — it decides who may write
// this record. The Firmware Key is a CLAIM — it decides nothing, and is what a
// unit proves to show which licence it holds. Neither is ever read back; these
// two bits are the whole of what a host learns about them.
constexpr quint16 LICENSE_FLAG_KEY_SET     = 0x0001;
constexpr quint16 LICENSE_FLAG_UPDATER_SET = 0x0002;

// key_action on a write. KEEP is the ordinary case: editing the model name must
// not make you retype the passphrase, so clearing a key has to be asked for.
constexpr quint8 LICENSE_KEY_KEEP  = 0;
constexpr quint8 LICENSE_KEY_SET   = 1;
constexpr quint8 LICENSE_KEY_CLEAR = 2;

// The OTP manufacturing record: who built this board, what it is, and when.
// Burned once during manufacture into one-time-programmable memory, so it is
// read-only for the life of the part and there is deliberately no write half —
// see protocol.h, which owns the field layout these offsets mirror.
//
// A READ whose reply carries a fixed-shape payload and echoes nothing, so it
// belongs in DeviceLink::isReadResponse() and NOT in echoesRequestRange(). The
// commands above it record six occasions on which that was learned from a
// device answering in under a millisecond and a GUI seeing nothing at all.
constexpr uint8_t CMD_GET_DEVICE_INFO    = 0x45;
constexpr int OTP_INFO_LEN               = 88; // 11 double-words
constexpr int OTP_INFO_MANUFACTURER_AT   = 0;
constexpr int OTP_INFO_MANUFACTURER_LEN  = 32;
constexpr int OTP_INFO_PRODUCT_AT        = 32;
constexpr int OTP_INFO_PRODUCT_LEN       = 32;
constexpr int OTP_INFO_HW_VERSION_AT     = 64;
constexpr int OTP_INFO_HW_VERSION_LEN    = 8;
constexpr int OTP_INFO_SERIAL_AT         = 72;
constexpr int OTP_INFO_SERIAL_LEN        = 8;   // big-endian u64, unlike the rest
constexpr int OTP_INFO_DATE_AT           = 80;
constexpr int OTP_INFO_DATE_LEN          = 8;   // ASCII "DDMMYYYY"

// Firmware update (v2 bootloader). The RUNNING application receives the image
// into its bank-2 staging slot and the bootloader installs it on the next
// boot, so none of these ever touches the executing firmware — an upload that
// fails costs a transfer and nothing else.
//
// BEGIN erases staging and takes several hundred milliseconds, so it must be
// issued with DeviceLink::kFlashTimeoutMs rather than the default. STATUS is a
// READ whose reply echoes the command; it therefore has to appear in
// DeviceLink::isReadResponse(), and test_firmware_link checks that it does —
// the list below it records five previous commands that forgot.
constexpr uint8_t CMD_FW_UPDATE_BEGIN  = 0x38;
constexpr uint8_t CMD_FW_UPDATE_DATA   = 0x39;
constexpr uint8_t CMD_FW_UPDATE_END    = 0x3A;
constexpr uint8_t CMD_FW_UPDATE_STATUS = 0x3B;
constexpr uint8_t CMD_FW_UPDATE_ABORT  = 0x3C;
// CAN Triple 2.0 line (firmware 2.0.0 on): keep the running image. An update
// there starts on trial, and a unit that restarts FW_MAX_TRIAL_BOOTS times
// before the new image is confirmed goes back to the image it replaced. The
// Update Firmware window sends this once the unit has come back and answered;
// the unit also confirms itself after a minute of running. ACK only (so NOT in
// DeviceLink::isReadResponse), ungated, and ACKed whether or not anything was
// on trial. 1.x firmware answers ERR_INVALID_CMD and has nothing to confirm.
constexpr uint8_t CMD_FW_CONFIRM       = 0x57;

// The CAN Triple 2.0's LABEL STORE (its protocol.h, "The label store"): every
// channel, message and relay NAME kept apart from its record, LABEL_STORE_BYTES
// each (UTF-8, zero-padded, no terminator when all 32 are used). WRITE only
// inside a Send: u8 kind, u16 start, u16 count, count x 32 -> ACK. READ: u8
// kind, u16 start, u16 count -> the same five bytes, then count x 32; a slot
// never written reads as zeros. A unit whose capacity report states
// label_bytes takes the message, signal and relay records WITHOUT their label
// fields (V2_* below); the CAN Triple 1.x answers either command
// ERR_INVALID_CMD, its names being in the records. A WRITE with count 0 (five
// bytes, no names) is a probe, ACKed anywhere by a unit that keeps names: a
// sealed package for one leads with it (package_builder.cpp).
constexpr uint8_t CMD_WRITE_LABELS     = 0x59;
constexpr uint8_t CMD_READ_LABELS      = 0x5A;
constexpr uint8_t LABEL_KIND_MESSAGE   = 0;
constexpr uint8_t LABEL_KIND_SIGNAL    = 1;
constexpr uint8_t LABEL_KIND_RELAY     = 2;
constexpr int LABEL_STORE_BYTES        = 32;
// Phase 4, step 3b: two more kinds beside the names, on a unit whose report's
// label_flags says so (LABEL_FLAG_*). LABEL_KIND_UNIT: a slot for each channel
// record, its display unit (UTF-8, zero-padded; empty for none).
// LABEL_KIND_VALUE_NAME: as many slots as the Send's plan declares
// (CMD_STAGE_PLAN's value_names), each one name for one value of one channel
// (ValueNameLabel). A configuration written before step 3b has the names'
// three kinds alone (LABEL_KINDS_NAMES); GET_USAGE says which a running one has
// (UsageLabels), and a read past them is refused ERR_OUT_OF_BOUNDS. The probe
// (count 0) is answered for every kind a unit knows, so a sealed package that
// writes units or value names leads with a probe of the last kind it writes.
constexpr uint8_t LABEL_KIND_UNIT       = 3;
constexpr uint8_t LABEL_KIND_VALUE_NAME = 4;
// Config Notes: the configuration's notes, UTF-8 text run through as many slots
// as the Send's plan declares (a u16 after its value names), up to
// LABEL_NOTE_SLOTS_MAX (16 KB), on a unit whose label_flags says
// LABEL_FLAG_NOTES. The unit keeps them and never reads them.
constexpr uint8_t LABEL_KIND_NOTE       = 5;
constexpr uint8_t LABEL_KIND_COUNT      = 6;
constexpr int LABEL_NOTE_SLOTS_MAX      = 512;
constexpr uint8_t LABEL_KINDS_NAMES     = 3;
constexpr int VALUE_NAME_BYTES          = 26;

// The CAN Triple 2.0's own settings (its protocol.h, "Device settings"): not
// configuration, so a Send leaves them alone and a Get does not read them; the
// unit keeps them across restarts and firmware updates. One so far: every
// LED's brightness, a percent of what the LEDs have always shown,
// LED_BRIGHTNESS_MIN..LED_BRIGHTNESS_MAX, bright and dim together. READ
// (empty) answers DeviceSettings as running. WRITE takes DeviceSettings then a
// store byte: 1 keeps them, 0 applies them only until the next restart (a
// preview while a slider moves). ERR_OUT_OF_BOUNDS refuses a value or format
// the unit does not take; ERR_FLASH_WRITE means applied but not kept. The
// write is gated by the Send password; the read is not. The CAN Triple 1.x
// answers either command ERR_INVALID_CMD.
constexpr uint8_t CMD_READ_DEVICE_SETTINGS  = 0x5B;
constexpr uint8_t CMD_WRITE_DEVICE_SETTINGS = 0x5C;
constexpr uint8_t DEVICE_SETTINGS_FORMAT    = 1;
constexpr int LED_BRIGHTNESS_MIN            = 5;
constexpr int LED_BRIGHTNESS_MAX            = 100;

// The CAN Triple 2.0's STORED PROJECT (its protocol.h, "The stored project"):
// the document a configuration was sent from, kept with it, so a Get can give
// the project back and not only the records. The bytes are the Manager's own
// (stored_project.h: a header, then the document sealed like a .ct3); the unit
// keeps them encrypted under a key of its own and reads none of them. WRITE
// only inside a Send: u32 offset, bytes -> ACK; a byte already written is taken
// again only unchanged (ERR_FLASH_WRITE otherwise). READ: u32 offset, u16 count
// (1..PROJECT_READ_MAX) -> those six bytes, then count bytes: as written up to
// the end of what was written, 0xFF past it, and 0xFF throughout when the
// running configuration came without a project. Staged with the Send like the names: what a Send writes goes live
// with its SAVE, and a Send that writes none leaves the unit with none. A unit
// whose capacity report states project_bytes keeps one; the CAN Triple 1.x
// answers either command ERR_INVALID_CMD.
constexpr uint8_t CMD_WRITE_PROJECT  = 0x5D;
constexpr uint8_t CMD_READ_PROJECT   = 0x5E;
constexpr int PROJECT_BYTES          = 1024 * 1024;
constexpr int PROJECT_READ_MAX       = 2016;

// The CAN Triple 2.0's PLAN (its protocol.h, "The plan"; phase 4, store v21):
// how many records each table of a configuration holds is the configuration's
// own choice. A Send declares it right after its CLEAR and before anything
// else: u8 STAGE_PLAN_FORMAT, u8 table_count (the unit's report's), then a u16
// capacity per table in DeviceTable order, and on a unit that keeps value names
// (LABEL_FLAG_VALUE_NAMES) a u16 of them (step 3b; absent, none), then on one that
// keeps notes (LABEL_FLAG_NOTES) a u16 of the notes' slots (absent, none), which come out
// of the room for names with the rest -> ACK, so the command is NOT in
// DeviceLink::isReadResponse. ERR_OUT_OF_BOUNDS: a capacity past its ceiling,
// a 2x16 Out table not as long as its Def table, or 8x8 rows not eight a
// table; ERR_NO_ROOM: the tables would not fit the unit's configuration flash,
// its engine's RAM or its room for names. A unit takes a plan when its
// capacity report says so (CAPACITY_PLAN_STAGE, DeviceCapacity::plansTables);
// a Send that declares none is laid out with the report's entries, the
// DEFAULT plan. Format STAGE_PLAN_FORMAT_ASK asks what a plan would cost and is
// answered with a PlanCost DATA frame; the Manager works the cost out from the
// report itself (DeviceCapacity::planCost, the same arithmetic) and never
// asks, which keeps one command one kind of reply. The CAN Triple 1.x, and the
// 2.0 firmware before phase 4, answer ERR_INVALID_CMD.
constexpr uint8_t CMD_STAGE_PLAN         = 0x5F;
constexpr uint8_t STAGE_PLAN_FORMAT      = 1;
constexpr uint8_t STAGE_PLAN_FORMAT_ASK  = 2;
// The rooms a plan overruns (PlanCost.short_of, DeviceCapacity::planCost).
constexpr uint8_t PLAN_SHORT_FLASH       = 0x01;
constexpr uint8_t PLAN_SHORT_ARENA       = 0x02;
constexpr uint8_t PLAN_SHORT_NAMES       = 0x04;
// What the RUNNING configuration uses (its protocol.h, "What the running
// configuration uses"): the plan's capacity and the records in use for each
// table, and what the rooms hold. Empty request -> UsageReportHeader, then
// table_count UsageEntry in DeviceTable order, then (step 3b) UsageLabels: the
// running configuration's label kinds and each kind's slots, which a Get reads
// its names over; a reply that ends with the entries has the names' three
// kinds; then (step 4c) UsageQueues: each bus's transmit queue and what its
// transmit messages would like of it. Gated like a table read, fixed
// shape, no echo: in DeviceLink::isReadResponse and NOT in echoesRequestRange.
// A Get from a unit that takes plans reads each table this far (its running
// plan may hold more than the report's entries). The CAN Triple 1.x, and the
// 2.0 firmware before phase 4, answer ERR_INVALID_CMD.
constexpr uint8_t CMD_GET_USAGE          = 0x60;
constexpr uint8_t USAGE_REPORT_FORMAT    = 1;
constexpr uint8_t USAGE_REFS_OVERFLOW    = 0x01; // the references did not fit: every row runs every pass
constexpr uint8_t USAGE_SEND_OPEN        = 0x02; // a Send is in progress, with a plan of its own
constexpr uint8_t USAGE_NAMES_KEPT       = 0x04; // the unit keeps names

// Which USB device a CAN Triple 2.0 is (its protocol.h, "Which USB device the
// unit is"): the Manager's serial port, or a gs_usb CAN adapter that Linux's
// own gs_usb driver makes three SocketCAN interfaces of, with no serial port at
// all. SET (firmware 2.0.7): u8 mode, u8 store -> ACK, then the unit
// re-enumerates as that device a moment later and this link ends with the
// port; store 1 (2.0.10) also keeps it as the device every start begins in,
// and the Manager's port with store 1 from the Manager's port changes only
// that. ERR_LOCKED: the adapter is behind the CAN Viewer password (the
// Manager's port was too before 2.0.11); ERR_FLASH_WRITE: it could not be kept
// and nothing changed; ERR_OUT_OF_BOUNDS: store 1 on firmware that cannot
// keep it. GET (2.0.10, empty) -> UsbModeState, ungated. In adapter mode the
// way back is not this protocol but a USB vendor request to the device
// (usb_adapter.h). The CAN Triple 1.x answers either command ERR_INVALID_CMD.
constexpr uint8_t CMD_SET_USB_MODE       = 0x63;
constexpr uint8_t CMD_GET_USB_MODE       = 0x64;
constexpr uint8_t USB_MODE_MANAGER       = 0;
constexpr uint8_t USB_MODE_GS_USB        = 1;
constexpr uint8_t USB_MODE_FELL_BACK     = 0x01; // UsbModeState.flags: no PC here used the adapter
// The vendor request back to the Manager's port: bmRequestType 0x40 (OUT,
// vendor, device), bRequest CT_USB_REQ_SET_MODE, wValue the mode, wIndex
// CT_USB_REQ_STORE to keep it as the start mode too, no data. Unguarded.
constexpr uint8_t CT_USB_REQ_SET_MODE    = 0x63;
constexpr uint16_t CT_USB_REQ_STORE      = 0x0001;

#pragma pack(push, 1)
struct DeviceSettings {
    uint8_t format;         // DEVICE_SETTINGS_FORMAT
    uint8_t led_brightness; // percent, LED_BRIGHTNESS_MIN..LED_BRIGHTNESS_MAX
    uint8_t reserved[6];    // 0
};
#pragma pack(pop)
static_assert(sizeof(DeviceSettings) == 8, "DeviceSettings is 8 bytes on the wire");

#pragma pack(push, 1)
struct UsbModeState {
    uint8_t current; // USB_MODE_*: the device the unit is now
    uint8_t stored;  // USB_MODE_*: the one every start begins in
    uint8_t flags;   // USB_MODE_FELL_BACK
};
#pragma pack(pop)
static_assert(sizeof(UsbModeState) == 3, "UsbModeState is 3 bytes on the wire");

// Device scripts. The bytecode rides in the configuration as an ordinary table
// of 64-byte chunks, so WRITE/READ_SCRIPT are plain range commands and Send,
// Get, Verify and Clear carry it for free. SCRIPT_STATUS is a READ whose reply
// echoes the command — so it belongs in DeviceLink::isReadResponse(), which is
// where five earlier commands learned that lesson the expensive way.
constexpr uint8_t CMD_WRITE_SCRIPT     = 0x3D;
constexpr uint8_t CMD_READ_SCRIPT      = 0x3E;
constexpr uint8_t CMD_SCRIPT_STATUS    = 0x3F;

// Why the device's stored configuration is or is not running.
constexpr uint8_t CONFIG_STATUS_OK           = 0x00;
constexpr uint8_t CONFIG_STATUS_NONE         = 0x01; // blank, or bad magic/version/CRC
constexpr uint8_t CONFIG_STATUS_WRONG_DEVICE = 0x02; // valid, but bound to another chip
// The CAN Triple 2.0 (phase 4): valid, but its tables need more engine RAM than
// this firmware has, so it does not run. Met after a firmware update that left
// the engine less room; a Send refuses such a configuration before it starts.
constexpr uint8_t CONFIG_STATUS_NO_ROOM      = 0x03;
constexpr int CONFIG_NAME_LEN           = 32;

// CanSignalConfig::label is 32 bytes, so a channel name reaches the device as at
// most 31 UTF-8 bytes + NUL. The name dialogs enforce this budget up front — a
// longer name would silently truncate on the device and two names sharing a
// truncated prefix would merge back into one on a Get.
//
// v15 had cut this to 16 bytes to buy signal capacity; the capacity expansion
// bought that back from the flash region instead and put the 32 bytes back,
// which also lands the record on 64 bytes exactly (PAD8(64) = 64, zero padding
// waste). Every site that enforces the budget derives it from here rather than
// writing 31 or taking sizeof by accident — the dialogs, the DBC importer,
// device_mapper's label fill and its collision check — because a site that
// misses a change to this number silently truncates or rejects a legal name.
constexpr int SIGNAL_LABEL_LEN          = 32;
constexpr int MAX_CHANNEL_NAME_BYTES    = SIGNAL_LABEL_LEN - 1;
// A MESSAGE's name. 18 is what lands CanMessageConfig on 32 bytes exactly
// (14 + 18), which PAD8 leaves alone; one more character would pad the slot to
// 40 and cost another 4,000 B of config flash.
constexpr int MESSAGE_LABEL_LEN         = 18;
constexpr int MAX_MESSAGE_NAME_BYTES    = MESSAGE_LABEL_LEN - 1;

constexpr uint8_t CMD_ACK            = 0x80;
constexpr uint8_t CMD_NACK           = 0x81;
constexpr uint8_t CMD_MONITOR_STREAM = 0x82;
constexpr uint8_t CMD_VALUE_STREAM   = 0x83;
constexpr uint8_t CMD_LOG            = 0x90; // firmware v2+: framed ASCII log

constexpr uint8_t STREAM_ENABLE_VALUES  = 0x01;
constexpr uint8_t STREAM_ENABLE_MONITOR = 0x02;

// The protocol this build speaks, and the only version there has ever been as
// far as anything outside this repository is concerned.
//
// There used to be a V2..V17 ladder here. It was deleted rather than renumbered:
// nothing has shipped, so it recorded the development history of a product no
// customer has held, and — the deciding point — not one of those constants was
// ever compared against anything. They read like feature gates and gated
// nothing, which is worse than having no ladder at all, because the next person
// to add a real gate would have copied a pattern that does not work.
//
// If a genuine compatibility break ever ships, add V2 and an actual comparison
// at the same time.
constexpr uint8_t PROTOCOL_VERSION_V1 = 1;
constexpr uint8_t PROTOCOL_VERSION_CURRENT = PROTOCOL_VERSION_V1;

constexpr uint8_t ERR_OK            = 0x00;
constexpr uint8_t ERR_INVALID_CMD   = 0x01;
constexpr uint8_t ERR_INVALID_LEN   = 0x02;
constexpr uint8_t ERR_INVALID_CRC   = 0x03;
constexpr uint8_t ERR_OUT_OF_BOUNDS = 0x04;
constexpr uint8_t ERR_FLASH_WRITE   = 0x05;
constexpr uint8_t ERR_BUS_BUSY      = 0x06;
// v18: the device's stored configuration is password protected and this serial
// session has not proved the password. Returned for reads when read protection
// is set and for writes when write protection is set, so the two are
// distinguishable from what was asked.
constexpr uint8_t ERR_LOCKED        = 0x07;
// v2 bootloader: a firmware image was refused. One code rather than one per
// reason — there are ten reasons (FW_RESULT_* below) and they would crowd a
// NACK space every command shares. Read CMD_FW_UPDATE_STATUS for which one,
// and for the bootloader's verdict on the last commit, which no NACK could
// have carried.
constexpr uint8_t ERR_FW_REJECTED   = 0x08;
// The CAN Triple 2.0 (phase 4): a configuration that does not fit the unit. A
// CMD_STAGE_PLAN whose tables need more configuration flash, engine RAM or room
// for names than the unit has, or the SAVE of a Send whose dependency
// references overrun the RAM its plan left. The running configuration is
// untouched either way: a 2.0's Send is staged beside it.
constexpr uint8_t ERR_NO_ROOM       = 0x09;

// Bootloader state and verdicts, mirroring fw_image.h. The GUI only reports
// these; the device is the one that acts on them.
constexpr uint8_t FW_STATE_IDLE    = 0;
constexpr uint8_t FW_STATE_PENDING = 1;
// CAN Triple 2.0 line: the running image is new and not yet confirmed
// (CMD_FW_CONFIRM). A 1.x unit never reports it.
constexpr uint8_t FW_STATE_TRIAL   = 2;

constexpr uint8_t FW_RESULT_NONE           = 0;
constexpr uint8_t FW_RESULT_OK             = 1;
constexpr uint8_t FW_RESULT_BAD_MAGIC      = 2;
constexpr uint8_t FW_RESULT_WRONG_PRODUCT  = 3;
constexpr uint8_t FW_RESULT_BAD_SIZE       = 4;
constexpr uint8_t FW_RESULT_BAD_CRC        = 5;
constexpr uint8_t FW_RESULT_BL_TOO_OLD     = 6;
constexpr uint8_t FW_RESULT_ERASE_FAILED   = 7;
constexpr uint8_t FW_RESULT_PROGRAM_FAILED = 8;
constexpr uint8_t FW_RESULT_VERIFY_FAILED  = 9;
constexpr uint8_t FW_RESULT_GAVE_UP        = 10;
// CAN Triple 2.0 line, reported after the fact like the rest.
//   ROLLED_BACK  the new image restarted before it was confirmed, and the
//                bootloader went back to the image before it
//                (FwUpdateStatus2::failed_version names the one it gave up on);
//   RECOVERED    the installed firmware was found damaged at start-up and was
//                written again from the unit's stored copy;
//   NO_IMAGE     no stored copy could be used. A unit in that state does not
//                start, so a host can only meet this one in a file's verdict.
constexpr uint8_t FW_RESULT_ROLLED_BACK    = 11;
constexpr uint8_t FW_RESULT_RECOVERED      = 12;
constexpr uint8_t FW_RESULT_NO_IMAGE       = 13;

// CAN Triple 2.0 line: the firmware copies the unit keeps. An update goes into
// whichever of A and B the running image did not come from, so the one before
// it is still there to go back to; the factory copy is written at the unit's
// first start and is the last resort.
constexpr uint8_t FW_SLOT_A       = 0;
constexpr uint8_t FW_SLOT_B       = 1;
constexpr uint8_t FW_SLOT_FACTORY = 2;
constexpr uint8_t FW_SLOT_NONE    = 3;
constexpr int     FW_SLOT_COUNT   = 3;

// The image header itself is NOT mirrored here, unlike every other structure
// in this file. src/protocol/firmware_image.* includes the firmware's real
// fw_image.h and links its real fw_image.c instead.
//
// The reason is that a mirror plus a static_assert catches a struct whose SIZE
// drifted, and that is all it catches. What matters for an image header is the
// CRC32 — and a second implementation of a CRC agrees with the first by
// inspection only, which is exactly the sort of agreement that turns out to be
// false at the worst moment. Linking the device's own validator means the
// answer the GUI gives about a file is the answer the bootloader will give
// about it, by construction rather than by review.

// 250 -> 500. The binding limit on this axis is now the SIGNAL record, not the
// flash region: sig_msg_idx is a 9-bit field (SIG_MSG_IDX_MASK, 0..510) whose
// all-ones value 511 is the SIG_MSG_NONE "virtual signal" marker, so 0..510 are
// the usable message indices. 500 fits with 11 to spare; 512 would NOT, and
// raising this past 510 means widening the packed field on both sides of the
// wire, not just changing this number.
constexpr int MAX_MESSAGES          = 500; // receive AND transmit share this table
constexpr int MAX_SIGNALS           = 1000; // 96 KB of config flash bought the room
constexpr int MAX_MATH_COMPUTATIONS = 100;
// 100 -> 250 at store v10, then 250 -> 200 at store v13, which is a REDUCTION
// and the only one in this list. It bought the "for" qualifier: a 60-byte record
// pads to a 64-byte slot, and 200 of those are 12,800 B against the 14,000 B
// that 250 fifty-six-byte records cost — so the feature came in 1,200 B under
// what it replaced.
//
// 200 is not a number the flash forced; 250 would have fitted at 16,000 B if
// something else had paid. It is what the signal table can carry: each active
// condition owns one of the MAX_SIGNALS slots above, and 250 of them could claim
// a quarter of that table for boolean outputs alone.
constexpr int MAX_CONDITIONS        = 200;
constexpr int MAX_COUNTERS          = 50;  // firmware v3+
constexpr int MAX_TIMERS            = 50;  // firmware v3+ (20 -> 50)
constexpr int MAX_CONSTANTS         = 100; // firmware v6+
constexpr int MAX_RELAYS            = 32;  // firmware v11+: message relay rules
constexpr int MAX_TABLES_2X16       = 8;   // firmware v13+: 1-axis 16-site tables
constexpr int TABLE_2X16_SITES      = 16;  // axis sites / outputs per 2x16 table
// The 8x8 lookup table, which replaced the 4x4 (MAX_TABLES_4X4 is gone with it).
// Def and Row are two parallel device tables, but they are NOT indexed in
// lockstep the way the 2x16 pair is: table t owns Def index t and ROW indices
// t*8 .. t*8+7, so the row table's capacity is 8 tables * 8 rows = 64.
constexpr int MAX_TABLES_8X8        = 8;
constexpr int TABLE_8X8_SITES       = 8;   // X sites, Y sites and grid width
constexpr int MAX_TABLE_8X8_ROWS    = MAX_TABLES_8X8 * TABLE_8X8_SITES; // 8*8 = 64
constexpr int MAX_INTEGRATORS       = 8;   // firmware v16+: rate accumulators (v17: 4 -> 8)
constexpr int MAX_CRC8_MESSAGES     = 20;  // transmit-CRC8 rules, one per stamped message
// v16: the four DOCUMENT-WIDE message passwords. A marked message names one by
// slot rather than carrying a key of its own, which is what lets a marking
// survive a Get for three bits and sixteen header bytes instead of a table.
// Named kMsgPasswordSlots, not MSG_PASSWORD_SLOTS: the firmware header defines
// the latter as a MACRO, and test_firmware_link includes both. A constexpr of
// the same name would be textually replaced by the macro before the compiler
// ever saw a declaration.
constexpr int kMsgPasswordSlots      = 4;
// Script bytecode chunks: 512 * 64 = 32,768 bytes of compiled script, the cap
// the firmware's flash table is sized for (protocol.h MAX_SCRIPT_CHUNKS).
// 512 -> 384 to pay for CanMessageConfig::label: 128 chunks give back 8,192 B
// and 500 messages at a 32-byte slot cost 8,000. See protocol.h, and the budget
// in the firmware's flash_store.c that decides which table pays.
constexpr int MAX_SCRIPT_CHUNKS     = 384;
// The engine ticks at 100 Hz, so one step per tick is the ceiling — an
// integrator cannot add more often than the evaluation pass runs.
constexpr int INTEGRATOR_MAX_HZ     = 100;

// The configuration tables as the device numbers them: the firmware's
// EngineTable enum, which is also the order of its FLASH_TABLE_LIST and
// therefore the order of the capacity report's entries. test_firmware_link
// pins every value against the firmware's, because the index a report entry
// sits at IS the table it describes — a slip would size the timer check from
// the counter table. ConfigTransfer's per-step table indices are these same
// numbers.
enum class DeviceTable : uint8_t {
    Messages = 0,
    Signals = 1,
    Math = 2,
    Conditions = 3,
    Counters = 4,
    Timers = 5,
    Constants = 6,
    Relays = 7,
    Tables2x16Def = 8,
    Tables2x16Out = 9,
    Tables8x8Def = 10,
    Tables8x8Row = 11,
    Integrators = 12,
    Script = 13,
    Crc8 = 14,
    Uds = 15, // 2.0 line, store v23: UDS requests (UdsConfig)
    // 2.0 line, store v25: lookup tables of any shape — their Defs, and the
    // 32-byte chunks their numbers are kept in (TableDef, TableChunk).
    TableDefs = 16,
    TableData = 17,
    // 2.0 line, store v26 (firmware 2.1.0): what a message does beyond its
    // record (MessageOptionConfig), one record per message that does more.
    MsgOptions = 18,
    // And the PID controllers (PidConfig), in the same store version.
    Pid = 19,
};
// FLASH_NUM_TABLES on the device. A newer firmware may report MORE entries
// than this (an appended table); a host indexes by DeviceTable and ignores the
// rest, so this is how many tables THIS build understands, not a ceiling on
// what a reply may carry. The CAN Triple 1.x line, frozen at firmware 1.0.15,
// has the first fifteen (through the CRC8 rules), and is what a unit that
// cannot report is assumed to be (DeviceCapacity::builtIn()); the sixteenth,
// the UDS requests, is the 2.0's from store v23, the lookup tables' two its
// from store v25 and the message options and the PID controllers its from
// store v26, and they only ever come from a report.
constexpr int DEVICE_TABLE_COUNT = 20;
constexpr int DEVICE_TABLE_COUNT_1X = int(DeviceTable::Crc8) + 1;

constexpr uint8_t START_MARKER = 0x55;

// CanSignalConfig::msg_idx (v3): 0..499 = the message this signal belongs to
// (parsed if that message is receive, packed if transmit); 0xFFFF = virtual.
constexpr uint16_t SIG_MSG_NONE = 0xFFFF;

// MonitorStreamPayload.flags bits (raw-frame monitor stream)
constexpr uint8_t MONFLAG_EXTENDED = 0x01;
constexpr uint8_t MONFLAG_FD       = 0x02;
constexpr uint8_t MONFLAG_BRS      = 0x04; // CAN FD bit-rate switch used
constexpr uint8_t MONFLAG_ESI      = 0x08; // CAN FD error-state indicator (passive)
// One or more frames were LOST between the previous frame and this one. The
// monitor stream is best-effort — it shares the serial link with everything
// else, and a bus busier than the link can describe will overrun it — so the
// requirement is not that it never drops but that it never drops SILENTLY. A
// trace missing half its frames without saying so invites the reader to
// conclude a message was never sent when it was only never reported.
constexpr uint8_t MONFLAG_GAP      = 0x10;

// The monitor stream sends MONITOR_HEADER_BYTES + data_len, not the whole
// struct: it reserves the CAN FD maximum, so a fixed-size frame spent 76 bytes
// describing a 4-byte message. Trimming takes that frame from 85 bytes on the
// wire to 25, which is the difference between a link that can describe a busy
// bus and one that drops two thirds of it.
//
// Read data_len from the payload and treat anything past it as absent. A
// payload of exactly sizeof(MonitorStreamPayload) is the older fixed-size form
// and must keep working, because a current Manager still has to read a device
// that has not been updated.
constexpr int MONITOR_HEADER_BYTES = 12; // through data_len, before data[]

// Message flags bits
constexpr uint8_t MSGFLAG_EXTENDED = 0x01;
constexpr uint8_t MSGFLAG_FD       = 0x02;
constexpr uint8_t MSGFLAG_ROUTING  = 0x04;
constexpr uint8_t MSGFLAG_ACTIVE   = 0x08;
constexpr uint8_t MSGFLAG_TRANSMIT = 0x10; // v3: transmit (compose+send) vs receive
constexpr uint8_t MSGFLAG_TX_SEQUENTIAL = 0x20; // v10: compound tx one-variant-per-period (else batch)

// CanMessageConfig::tx_trigger_flags — Triggered transmit. A separate byte and
// not two more MSGFLAG_* bits because this byte is full: 0x01..0x20 are taken
// and 0x40/0x80 are the protection level, whose values are pinned.
//
// Clear TXTRIG_ENABLED means Cyclic — transmit every period_ms, as always.
constexpr uint8_t TXTRIG_ENABLED     = 0x01; // transmit only while the condition holds
// 0x02 was TXTRIG_RESET_ON_TX — "Reset User Condition once Triggered". Retired
// before it ever shipped, superseded by the Reset expression a Set/Reset
// condition now carries: "send once when the request arrives" is a condition
// set on Message Received and reset on Message Transmitted, which says so where
// the user can see it instead of reaching across from a transmit message to
// rewrite a calculation's output. See protocol.h.
// tx_trigger_cond when no condition is named. TXTRIG_ENABLED is what decides
// whether the message is gated; this only stops an unset field from reading as
// condition 0 after a round trip.
constexpr uint16_t TX_TRIGGER_COND_NONE = 0xFFFFu;
// The same byte, 2.0 line (CAPACITY_CAN_BRS_PER_MESSAGE): a CAN FD transmit
// message sent WITHOUT the bit rate switch, every bit at the nominal rate.
// Clear, as on every message before it, an FD frame switches as it always has.
// A receive message and a classic frame do not read it.
constexpr uint8_t MSGTX_NO_BRS = 0x04;
// 2.0 line (CAPACITY_CAN_UDS_REQUESTS): the transmit message a UDS request is
// timed by (UdsConfig::request_msg). When it comes due the record's bytes go
// out as ISO-TP frames instead of a frame of its channels.
constexpr uint8_t MSGTX_UDS_REQUEST = 0x08;
// The same byte of a RECEIVE message: a UDS request's response message
// (UdsConfig::response_msg). Its frames are the transport's, and its channels
// decode the reassembled response rather than any one frame.
constexpr uint8_t MSGRX_UDS_RESPONSE = 0x10;
// 2.0 line, firmware 2.0.12 (DeviceCapacity::scriptFrames): a transmit message
// the device script sends (send() in Lua; script_vm.h, TXSEND) and nothing
// else does. It never comes due on its own, so its period and trigger are not
// read. A firmware before it would send the message on its period, so the
// mapper sets it only for a target that runs scripts of version 2.
constexpr uint8_t MSGTX_SCRIPT_ONLY = 0x20;
// 2.0 line, firmware 2.1.0 (DeviceCapacity::diagResponder; the unit's protocol.h,
// "DIAGNOSTIC RESPONDER"). On a RECEIVE message: a diagnostic request address
// the unit answers on, as an ECU (0x7E0, or the functional 0x7DF); its frames
// are the responder's, and no channel decodes them. On a TRANSMIT message: a
// responder record's answer, never due on its own.
constexpr uint8_t MSGRX_DIAG_REQUEST = 0x40;
constexpr uint8_t MSGTX_DIAG_RESPONSE = 0x40;
// 2.3.0: bits 6-7 are ONE ORDERED PROTECTION LEVEL, not two independent flags.
// level = (flags & MSGPROT_MASK) >> 6, and that number IS CommsProtection:
//
//   0  None       ordinary message
//   1  ReadOnly   viewable, not editable
//   2  Hidden     not viewable, not editable
//   3  Protected  Hidden, plus the untick costs Protected Comms proved
//                 against a connected device
//
// THE DEVICE ENFORCES NONE OF THIS. All three tiers are conventions of this
// application; the bits are on the wire for ROUND-TRIP FIDELITY ONLY, so a Get
// followed by a Send cannot launder a Hidden message into an ordinary one.
//
// The VALUES are not free choices — this is the only assignment under which the
// two patterns that exist in shipped 2.2.x flash decode to the right new tier,
// which is what kept the protection change itself off the store version (it
// has since moved to 7 for the CAN diagnostic device channels, which is a
// layout change and a different question):
//
//   0x80  2.2.x "Read-only"             -> HIDDEN. 2.2.x concealed those in the
//                                         Manager, so decoding 0x80 as the new
//                                         VISIBLE Read Only would print the CAN
//                                         ID, layout and every channel's bit
//                                         position of every marked message on
//                                         the first Get. Over-restricting
//                                         annoys; under-restricting leaks.
//   0xC0  2.2.x "Protect Communication" -> PROTECTED. Exact match.
//   0x40  never emitted by 2.2.x        -> READ ONLY. Free precisely because
//                                         nothing shipped could produce it: the
//                                         old 0x40 flag was only ever sent
//                                         together with 0x80.
//
// MSGFLAG_PROTECTED and MSGFLAG_READONLY are DELETED as names, not renamed.
// Keeping them would be actively dangerous: 0x40 alone now means the WEAKEST
// tier, the inverse of what the name MSGFLAG_PROTECTED asserts.
//
// Must stay byte-for-byte identical to protocol.h. See the mirror note above.
constexpr uint8_t MSGPROT_MASK      = 0xC0;
constexpr uint8_t MSGPROT_NONE      = 0x00;
constexpr uint8_t MSGPROT_READONLY  = 0x40;
constexpr uint8_t MSGPROT_HIDDEN    = 0x80;
constexpr uint8_t MSGPROT_PROTECTED = 0xC0;
// The width of CanMessageConfig::reserved, and of an access key. Declared here
// rather than with the access-key block below because CanMessageConfig needs it
// first; the block below is unchanged.
constexpr int ACCESS_KEY_LEN         = 4;

// RelayConfig flags (v11)
constexpr uint8_t RELAYFLAG_EXTENDED = 0x01; // acts on extended frames (else standard)
constexpr uint8_t RELAYFLAG_INVERT   = 0x02; // forward the NON-matching frames
constexpr uint8_t RELAYFLAG_ACTIVE   = 0x04;
// 2.3.0: bits 6-7 of a relay's flags carry the SAME MSGPROT_* level, same
// values, same meaning. Free here because RELAYFLAG_* only used bits 0-2.
// Transported, not enforced — exactly like messages. It closes the gap where a
// marked relay section concealed in the GUI and reached the device carrying
// nothing, so a Get read it back as ordinary.

// Table2x16Def / Table8x8Def flags (v12). Axis interpolate bit set = linear
// interpolation; clear = discrete-centered (nearest site, midpoint transitions).
constexpr uint8_t TABLEFLAG_ACTIVE   = 0x01;
constexpr uint8_t TABLEFLAG_X_INTERP = 0x02;
constexpr uint8_t TABLEFLAG_Y_INTERP = 0x04; // a Y axis: an 8x8, a TableDef with Y_AXIS
constexpr uint8_t TABLEFLAG_Y_AXIS   = 0x08; // TableDef (store v25): a Y axis, a second input
constexpr uint8_t TABLEFLAG_Z_AXIS   = 0x10; // TableDef: a Z axis too, a third (needs Y_AXIS)
constexpr uint8_t TABLEFLAG_Z_INTERP = 0x20; // TableDef: the Z axis interpolates

// Counter flags / mode (v3)
constexpr uint8_t COUNTERFLAG_ROLL     = 0x01;
constexpr uint8_t COUNTERFLAG_PRESERVE = 0x02;
constexpr uint8_t COUNTERFLAG_ACTIVE   = 0x04;
// COUNTER_MODE_RATE only: step down instead of up.
constexpr uint8_t COUNTERFLAG_RATE_DOWN = 0x08;
constexpr uint8_t COUNTER_MODE_UPDOWN  = 0;
constexpr uint8_t COUNTER_MODE_FOLLOW  = 1;
// Driven by the clock instead of by a channel: one step every 1/rate_hz
// seconds. Up/Down/Follow are ignored; Enable and Reset still apply.
constexpr uint8_t COUNTER_MODE_RATE    = 2;

// Steps per second offered for COUNTER_MODE_RATE. The engine ticks at 100 Hz,
// which is the ceiling; every entry divides 100 exactly, so each is a whole
// number of ticks per step and the rate is exact rather than averaged. The
// firmware accepts any 1..COUNTER_MAX_HZ (its phase accumulator handles the
// awkward ones), so this list is the host's editorial choice about what is
// worth offering, not a limit of the device.
constexpr int COUNTER_MAX_HZ = 100;
inline constexpr int kCounterRateChoices[] = {1, 2, 5, 10, 20, 50, 100};

// Timer flags (v3)
constexpr uint8_t TIMERFLAG_COUNTDOWN    = 0x01;
constexpr uint8_t TIMERFLAG_ROLLOVER     = 0x02;
constexpr uint8_t TIMERFLAG_SET_ON_START = 0x04;
constexpr uint8_t TIMERFLAG_SET_ON_STOP  = 0x08;
constexpr uint8_t TIMERFLAG_ACTIVE       = 0x10;

// Integrator flags (v16; COUNT_DOWN and PRESERVE added in v17)
constexpr uint8_t INTEGFLAG_ACTIVE      = 0x01;
constexpr uint8_t INTEGFLAG_CONST_INPUT = 0x02; // accumulate input_const, not a channel
constexpr uint8_t INTEGFLAG_COUNT_DOWN  = 0x04; // subtract instead of add (a "decrementor")
constexpr uint8_t INTEGFLAG_PRESERVE    = 0x08; // retain across power cycles (shares the
                                                // counters' retained-value limit)
constexpr uint8_t INTEGFLAG_ROLL        = 0x10; // v21: wrap at min/max instead of holding
                                                // there. Same meaning and range convention
                                                // as COUNTERFLAG_ROLL - the value lands in
                                                // [min, max), so max is never sent. NOT the
                                                // same as max <= min, which turns limiting
                                                // off and lets a float32 total freeze past
                                                // 2^24. Accumulation only; reset seeds are
                                                // still clamped.

// Signal value types
enum SignalDataType : uint8_t {
    SIGNAL_TYPE_UINT8  = 0x01,
    SIGNAL_TYPE_UINT16 = 0x02,
    SIGNAL_TYPE_UINT32 = 0x04,
    SIGNAL_TYPE_INT8   = 0x11,
    SIGNAL_TYPE_INT16  = 0x12,
    SIGNAL_TYPE_INT32  = 0x14,
    SIGNAL_TYPE_FLOAT  = 0x34,
    SIGNAL_TYPE_DOUBLE = 0x38,
};

enum MathOp : uint8_t {
    MATH_OP_ADD = 0, MATH_OP_SUB = 1, MATH_OP_MUL = 2, MATH_OP_DIV = 3,
    MATH_OP_SCALE = 4, MATH_OP_MIN = 5, MATH_OP_MAX = 6, MATH_OP_AND = 7, MATH_OP_OR = 8,
    // Advanced math (24-byte record). Booleans follow the true = value > 0
    // convention; comparisons with a NaN operand take the false branch (IEEE),
    // so LNOT(NaN) is 1. EQ/NE are EXACT float comparisons.
    MATH_OP_ABS    = 9,  // fabsf(a)
    MATH_OP_NEG    = 10, // -a
    MATH_OP_SQRT   = 11, // a < 0 ? 0 : sqrtf(a)  (guard mirrors DIV-by-0 -> 0)
    MATH_OP_FLOOR  = 12, // floorf(a)
    MATH_OP_CEIL   = 13, // ceilf(a)
    MATH_OP_ROUND  = 14, // roundf(a)
    MATH_OP_MOD    = 15, // b != 0 ? fmodf(a, b) : 0
    MATH_OP_XOR    = 16, // (float)(floatToI32Sat(a) ^ floatToI32Sat(b))
    MATH_OP_LAND   = 17, // (a > 0 && b > 0) ? 1 : 0
    MATH_OP_LOR    = 18, // (a > 0 || b > 0) ? 1 : 0
    MATH_OP_LNOT   = 19, // (a > 0) ? 0 : 1
    MATH_OP_GT     = 20, // (a > b) ? 1 : 0
    MATH_OP_GE     = 21, // (a >= b) ? 1 : 0
    MATH_OP_LT     = 22, // (a < b) ? 1 : 0
    MATH_OP_LE     = 23, // (a <= b) ? 1 : 0
    MATH_OP_EQ     = 24, // (a == b) ? 1 : 0  (exact float compare)
    MATH_OP_NE     = 25, // (a != b) ? 1 : 0
    MATH_OP_MULADD = 26, // a * b + c  (scale WITH offset — see FIRMWARE-NOTES #8)
    MATH_OP_CLAMP  = 27, // c > b ? min(max(a, b), c) : a — hi <= lo disables clamping
    MATH_OP_LERP   = 28, // a + (b - a) * c
    MATH_OP_SELECT = 29, // (a > 0) ? b : c
    MATH_OP_WRAP   = 30, // clampRoll(a, b, c) — the engine's NaN-safe wrap helper
    // A CAN Triple 2.0 from 2.0.12 (CapacityExtension.math_op_count): the
    // exponential moving average of a, b its time constant in seconds — each
    // pass moves the output toward a by 1 - e^(-dt/b) of the gap; b <= 0 is no
    // averaging. The one op with a memory (its output), so a maths row only:
    // not a script instruction, and never sent to a unit that does not run it.
    MATH_OP_EMA    = 31,
    // A CAN Triple 2.0 from 2.1.0 (CapacityExtension.math_op_count 37): the
    // ops with a memory beside EMA, maths rows only like it.
    //   RATE     how fast a changes, per second; b > 0 smooths it as EMA does,
    //            b its time constant in seconds (the first reading gives 0).
    //   SLEW     follows a at no more than b a second.
    //   HOLD     a while b > 0; while b <= 0, what it was when b fell.
    //   MAXHOLD  the highest a since b was last > 0 (while b > 0: a).
    //   MINHOLD  the lowest, the same way.
    MATH_OP_RATE    = 32,
    MATH_OP_SLEW    = 33,
    MATH_OP_HOLD    = 34,
    MATH_OP_MAXHOLD = 35,
    MATH_OP_MINHOLD = 36,
};
// The ops a unit that does not say runs, 0 .. MATH_OP_WRAP; the ops a CAN
// Triple 2.0 on 2.0.12 runs, through EMA; and every op this program knows.
constexpr int MATH_OP_COUNT_BEFORE_EMA = MATH_OP_WRAP + 1;
constexpr int MATH_OP_COUNT_BEFORE_MEMORY = MATH_OP_EMA + 1;
constexpr int MATH_OP_COUNT = MATH_OP_MINHOLD + 1;
// The ops whose output remembers: a maths row's alone, never a script
// instruction (EMA and the five after it).
constexpr bool mathOpHasMemory(int op)
{
    return op == MATH_OP_EMA || (op >= MATH_OP_RATE && op <= MATH_OP_MINHOLD);
}

// The NAME of each math op, and the ONE table that maps names to values and
// back. It sits here beside the enum, and beside mathOpArity() below, because
// two unrelated places need it and neither may keep a copy: the Lua binding (a
// name written in a script, and the ct.ops table it publishes) and the script
// disassembler — a script opcode in 0x00..0x1E IS a MathOp value handed
// straight to the same evaluator (script_vm.h, OPCODES), so naming an
// instruction and naming a math row are the same question. A second table would
// drift the moment an op was added, and the drift would surface as a
// disassembly listing confidently naming the wrong operation. EMA, past 0x1E,
// is a maths row's alone: opcode 0x1F is another instruction, which the
// disassembler names itself.
struct MathOpEntry {
    const char *name;
    int value;
};

// Compile-time references to the wire constants, so a value here can never
// drift from the firmware's. A NEW op does have to be added by hand; the count
// assert below is what catches forgetting.
constexpr MathOpEntry kMathOps[] = {
    { "ADD", MATH_OP_ADD },       { "SUB", MATH_OP_SUB },
    { "MUL", MATH_OP_MUL },       { "DIV", MATH_OP_DIV },
    { "SCALE", MATH_OP_SCALE },   { "MIN", MATH_OP_MIN },
    { "MAX", MATH_OP_MAX },       { "AND", MATH_OP_AND },
    { "OR", MATH_OP_OR },         { "ABS", MATH_OP_ABS },
    { "NEG", MATH_OP_NEG },       { "SQRT", MATH_OP_SQRT },
    { "FLOOR", MATH_OP_FLOOR },   { "CEIL", MATH_OP_CEIL },
    { "ROUND", MATH_OP_ROUND },   { "MOD", MATH_OP_MOD },
    { "XOR", MATH_OP_XOR },       { "LAND", MATH_OP_LAND },
    { "LOR", MATH_OP_LOR },       { "LNOT", MATH_OP_LNOT },
    { "GT", MATH_OP_GT },         { "GE", MATH_OP_GE },
    { "LT", MATH_OP_LT },         { "LE", MATH_OP_LE },
    { "EQ", MATH_OP_EQ },         { "NE", MATH_OP_NE },
    { "MULADD", MATH_OP_MULADD }, { "CLAMP", MATH_OP_CLAMP },
    { "LERP", MATH_OP_LERP },     { "SELECT", MATH_OP_SELECT },
    { "WRAP", MATH_OP_WRAP },     { "EMA", MATH_OP_EMA },
    { "RATE", MATH_OP_RATE },     { "SLEW", MATH_OP_SLEW },
    { "HOLD", MATH_OP_HOLD },     { "MAXHOLD", MATH_OP_MAXHOLD },
    { "MINHOLD", MATH_OP_MINHOLD },
};
static_assert(sizeof(kMathOps) / sizeof(kMathOps[0]) == MATH_OP_COUNT,
              "kMathOps must list every math op - a new opcode was added without "
              "a name");

// The mnemonic for `op`, or an empty string when it is not a math op. A walk
// rather than kMathOps[op] so the table's ORDER is not load-bearing: an entry
// inserted in the wrong place would otherwise rename every op after it.
constexpr const char *mathOpName(int op)
{
    for (const MathOpEntry &e : kMathOps) {
        if (e.value == op) {
            return e.name;
        }
    }
    return "";
}

// Operand count of a math op: 1 = A only, 2 = A and B, 3 = A, B and C. Unused
// operands are ignored by the engine and carried as defaults on the wire. The
// SINGLE source of truth for arity — the row editor (which operand groups to
// show), the device mapper, the validator (which references to check) and the
// Config Summary all ask this; nothing else may keep its own table.
constexpr int mathOpArity(int op)
{
    switch (op) {
    case MATH_OP_ABS: case MATH_OP_NEG: case MATH_OP_SQRT: case MATH_OP_FLOOR:
    case MATH_OP_CEIL: case MATH_OP_ROUND: case MATH_OP_LNOT:
        return 1;
    case MATH_OP_MULADD: case MATH_OP_CLAMP: case MATH_OP_LERP:
    case MATH_OP_SELECT: case MATH_OP_WRAP:
        return 3;
    default:
        return 2;
    }
}

enum ConditionOp : uint8_t {
    COND_OP_EQ = 0, COND_OP_NEQ = 1, COND_OP_LT = 2, COND_OP_LTE = 3,
    COND_OP_GT = 4, COND_OP_GTE = 5,
    // The two MESSAGE operators. A term carrying one of these is not a
    // comparison: input_a_signal_idx holds a MESSAGE index, and input_b is
    // unused and written zero. True only on the evaluation pass in which a
    // frame actually happened — see protocol.h for the receive/transmit
    // asymmetry, which is visible to a user.
    COND_OP_MSG_RX = 6,
    COND_OP_MSG_TX = 7,
};

// Does this operator take a MESSAGE index in input_a rather than a signal? The
// bounds check differs, so every site validating a term has to ask.
inline bool condOpIsMessage(uint8_t op)
{
    return op == COND_OP_MSG_RX || op == COND_OP_MSG_TX;
}

// The logical negation of a comparison, which is what migrates a pre-modes
// condition into a Set/Reset: the Reset expression is the inverse of the Set,
// and inverting an expression means flipping every operator and every joiner.
//
// All six comparisons invert WITHIN the set, so the migration is lossless. The
// message operators have no negation — "a frame did not arrive this pass" is
// not a thing a Set/Reset wants to latch on — and are returned unchanged;
// callers must not offer them to the migration.
inline uint8_t condOpNegate(uint8_t op)
{
    switch (op) {
    case COND_OP_EQ:  return COND_OP_NEQ;
    case COND_OP_NEQ: return COND_OP_EQ;
    case COND_OP_LT:  return COND_OP_GTE;
    case COND_OP_GTE: return COND_OP_LT;
    case COND_OP_LTE: return COND_OP_GT;
    case COND_OP_GT:  return COND_OP_LTE;
    default:          return op;
    }
}

// v14: how one comparison of a condition joins to the next.
enum ConditionJoin : uint8_t {
    COND_JOIN_AND = 0, COND_JOIN_OR = 1,
};
constexpr int COND_MAX_TERMS = 3; // comparisons per condition, per expression

// ConditionConfig::flags
constexpr uint8_t CONDFLAG_ACTIVE   = 0x01;
constexpr uint8_t CONDFLAG_SETRESET = 0x02; // set = Set/Reset latch, clear = Momentary

// Momentary hold ceiling. The hold is spent against elapsed_ms on the device's
// 10 ms calculation pass, so 100 Hz is the frequency whose period is one tick
// and nothing finer can be represented.
constexpr uint8_t COND_LATCH_MAX_HZ = 100;


#pragma pack(push, 1)

struct CanMessageConfig {
    uint32_t can_id;
    uint8_t flags;          // MSGFLAG_* â€” bit4 selects transmit vs receive
    uint8_t src_bus;        // source bus (receive) / target bus (transmit), 1..3
    uint8_t route_bus_mask; // receive only: bit0=CAN1 bit1=CAN2 bit2=CAN3
    uint8_t dlc;
    uint16_t period_ms;     // transmit: send period >= 10. receive (v4): receive
                            // timeout in ms (0 = no timeout / defaults off)
    // Triggered transmit (store v10). Three of the four retired per-message key
    // bytes, claimed in place: the record is still 14 bytes, so no offset moved,
    // no chunk constant changed and the feature cost no config flash at all.
    // TXTRIG_ENABLED clear — an all-zero field — means Cyclic, which is exactly
    // what every message did before this existed.
    uint16_t tx_trigger_cond;  // condition index gating this message, or
                               // TX_TRIGGER_COND_NONE
    uint8_t tx_trigger_flags;  // TXTRIG_*
    // v16: WHICH OF THE DOCUMENT'S FOUR MESSAGE PASSWORDS GUARDS THIS MESSAGE.
    // 0 = none, 1..MSG_PASSWORD_SLOTS. Three bits of a byte that already existed.
    //
    // The same byte carried the last octet of the v20 PER-MESSAGE key, retired
    // in 2.3.0 because live key material on the device made it a distribution
    // channel for the secret. What sits here now is a REFERENCE: the four keys
    // live once in the config header, not once per message. The device clamps
    // anything above MSG_PASSWORD_SLOTS to 0 on both the write and the read
    // path, which keeps the spare bits from becoming private host storage —
    // the reason the old scrub existed, carried over.
    uint8_t password_slot;
    // The message's NAME. Last, so no offset above moves. Host metadata: the
    // engine never reads it, and it exists so a Get from a device this host has
    // never seen returns the author's names rather than "Receive 0x640".
    // Written for concealed messages too — see protocol.h for why that
    // discloses nothing the device did not already hold.
    char label[MESSAGE_LABEL_LEN];
};

// 64 bytes: label 32 + five floats 20 + four u16 8 + one u32 4.
//
// v15 took this record 72 -> 48 by cutting the label 32 -> 16, bit-packing the
// eight small fields and narrowing mux_id/mux_mask to 16 bits (a 2-byte selector
// window). The bit packing and the narrow mux fields STAY — they cost nothing
// and the accessors below depend on them. Only the label went back to 32, paid
// for out of the enlarged flash region rather than out of the record, because a
// 15-character channel name is a limit users hit and a 31-character one is not.
// 64 also happens to be the free size: slots pad to 8 bytes and PAD8(64) = 64,
// so the wider label wastes not one byte of padding.
// MUST stay byte-identical to firmware/include/protocol.h; the accessors below
// mirror the ones there and test_firmware_link cross-checks that both agree.
struct CanSignalConfig {
    char label[SIGNAL_LABEL_LEN]; // MAX_CHANNEL_NAME_BYTES chars + NUL
    float factor;
    float offset;
    float min_val;
    float max_val;
    float default_value;     // v4: physical value applied on receive-message timeout
    uint16_t mux_id;         // v8/v15: compound gating â€” see mux_mask
    uint16_t mux_mask;       // 0 = always active; else extract only while
                             // (2-byte LE window at mux_byte_offset & mux_mask)
                             //   == (mux_id & mux_mask)
    uint16_t msg_and_flags;  // msg_idx(9) | byte_order<<9 | is_active<<10
                             //   | tx_wrap<<11 | selector_only<<12.
                             //   Bits 13-15 are free.
    uint16_t tx_source;      // transmit source signal index + 1; 0 = own slot
    uint32_t bits;           // start_bit(9) | (bit_length-1)(6)<<9 | value_type(6)<<15
                             //   | decimal_places(4)<<21 | mux_byte_offset(6)<<25
};

// 18 -> 24 bytes for the third operand (advanced math). Offsets 0-17 are
// UNCHANGED, so a legacy record is the first 18 bytes of this one; bytes 18-23
// of pre-existing flash slots are pad (0xFF), and only arity-3 ops ever read C
// — mapFromDevice normalises anyway. Device-side this rode a FLASH_STORE_VERSION
// bump (1 -> 2): the boot CRC hashes item_size bytes per stored record, so a v1
// image with math rows would fail it under the new firmware regardless; the bump
// just makes every v1 image read back as empty uniformly (FIRMWARE-NOTES #22).
// input_c_val is four RAW bytes, hand-packed like the bit-packed signal fields
// (FIRMWARE-NOTES #9b discipline — no union, no bitfield): the accessors below
// are the only place the layout is spelled out.
struct MathConfig {
    uint8_t op;
    uint8_t input_a_type;   // 0 = const, 1 = signal
    uint16_t input_a_idx;
    float input_a_const;
    uint8_t input_b_type;
    uint16_t input_b_idx;
    float input_b_const;
    uint16_t dest_signal_idx;
    uint8_t is_active;
    uint8_t input_c_type;   // 0 = const, 1 = signal
    uint8_t input_c_val[4]; // type 0: float32 LE; type 1: u16 idx in [0..1], [2..3] = 0
    uint8_t reserved0;      // write 0
};

// C-operand pack/unpack. Byte assembly is explicit so the wire stays
// little-endian regardless of the host.
inline void mathSetInputCConst(MathConfig &m, float v)
{
    uint32_t u = 0;
    static_assert(sizeof(u) == sizeof(v), "float32 wire format");
    std::memcpy(&u, &v, sizeof(u));
    m.input_c_type = 0;
    m.input_c_val[0] = uint8_t(u);
    m.input_c_val[1] = uint8_t(u >> 8);
    m.input_c_val[2] = uint8_t(u >> 16);
    m.input_c_val[3] = uint8_t(u >> 24);
}
inline void mathSetInputCSignal(MathConfig &m, uint16_t idx)
{
    m.input_c_type = 1;
    m.input_c_val[0] = uint8_t(idx);
    m.input_c_val[1] = uint8_t(idx >> 8);
    m.input_c_val[2] = 0;
    m.input_c_val[3] = 0;
}
inline float mathInputCConst(const MathConfig &m)
{
    const uint32_t u = uint32_t(m.input_c_val[0]) | (uint32_t(m.input_c_val[1]) << 8)
                       | (uint32_t(m.input_c_val[2]) << 16) | (uint32_t(m.input_c_val[3]) << 24);
    float v = 0;
    std::memcpy(&v, &u, sizeof(v));
    return v;
}
inline uint16_t mathInputCIdx(const MathConfig &m)
{
    return uint16_t(uint16_t(m.input_c_val[0]) | (uint16_t(m.input_c_val[1]) << 8));
}

// One "A op B" comparison of a condition — or, for the message operators, one
// event test.
//
// B IS A UNION, and that is what pays for the second expression. The members
// were always mutually exclusive (input_b_type says which is live) so
// overlapping them takes the term 10 -> 8 bytes, which takes a six-term
// ConditionConfig 72 -> 56 and is the difference between 250 conditions fitting
// and not fitting.
//
// ZERO THE WHOLE UNION BEFORE WRITING input_b_idx. The upper two bytes travel
// on the wire and are otherwise whatever the writer left there; value-
// initialising the record does it.
struct ConditionTerm {
    uint16_t input_a_signal_idx; // signal index — or MESSAGE index for the
                                 // message operators
    uint8_t op;
    uint8_t input_b_type;   // 0 = const, 1 = signal; ignored for message ops
    union {
        uint16_t input_b_idx;
        float input_b_const;
    } b;
};

// A User Condition drives a boolean output slot, in one of TWO MODES. See
// protocol.h for the full contract; the short version:
//
//   MOMENTARY (CONDFLAG_SETRESET clear) — the RISING EDGE of the Set expression
//     drives the output to 1 and it holds for one period of latch_hz (10 Hz is
//     100 ms), then drops on its own. Retriggerable: a fresh edge RELOADS the
//     hold. reset_terms unused.
//   SET / RESET (CONDFLAG_SETRESET set) — a latch. Set drives 1, Reset drives 0,
//     it HOLDS in between, and RESET IS DOMINANT. latch_hz unused.
//
// The plain level a condition used to be is gone, and every configuration
// written before the modes was migrated to a Set/Reset whose Reset expression is
// the logical inverse of its Set — which behaves identically. See condOpNegate.
//
// Both expressions fold up to COND_MAX_TERMS comparisons STRICTLY LEFT TO RIGHT
// — ((t0 J0 t1) J1 t2) — matching the bracketing the editor shows rather than
// C's precedence for &&. Each joiner byte holds one ConditionJoin BIT per gap.
struct ConditionConfig {
    ConditionTerm set_terms[COND_MAX_TERMS];
    ConditionTerm reset_terms[COND_MAX_TERMS];
    // v14: the "for" qualifier, ONE PER EXPRESSION, in CENTISECONDS. That side
    // must be continuously true for this long before it counts as true; 0
    // disables it. Reset defaults to 0 — immediate — because a latch that
    // cannot be cleared promptly is the wrong way for one to fail, but delay is
    // available for "clear only once the fault has been gone a while".
    //
    // Centiseconds is what makes the second pair FREE: two u32 plus two masks is
    // a 66-byte record and a 72-byte slot, 1,600 B the region has not got. Two
    // u16 is 62 and the slot stays 64. The ceiling is 655.35 s at 10 ms
    // resolution, which is the calculation tick. See protocol.h.
    uint16_t set_qualify_cs;
    uint16_t reset_qualify_cs;
    // Which comparisons each qualifier applies to — bit i for term i of that
    // expression. 0 means the whole folded expression; non-zero qualifies those
    // terms individually and leaves the rest instant.
    uint8_t set_qualify_terms;
    uint8_t reset_qualify_terms;
    uint16_t dest_signal_idx; // boolean output: 1.0 while held, else 0.0
    uint8_t flags;            // CONDFLAG_*
    uint8_t set_count;        // 1..COND_MAX_TERMS
    uint8_t set_joiners;
    uint8_t reset_count;      // Set/Reset only
    uint8_t reset_joiners;
    uint8_t latch_hz;         // Momentary only, 1..COND_LATCH_MAX_HZ
};

// v16: rate accumulator — `out += input` (or `-=` with COUNT_DOWN, v17),
// rate_hz times per second. RAW accumulation, deliberately not `input * dt`:
// the rate scales the result, which is what makes it worth configuring. To turn
// a rate channel into a total, pre-scale it with a Math channel so one step
// moves the right slice.
// The engine ticks at 100 Hz, so rate_hz is clamped to 1..INTEGRATOR_MAX_HZ; a
// rate that does not divide 1000 is carried in a Hz*ms phase accumulator, so it
// averages exactly rate_hz steps per second instead of drifting.
// v17: a "decrementor" is COUNT_DOWN plus start_value at the peak — the same
// record and the same engine pass, differing by a sign and a seed.
struct IntegratorConfig {
    uint16_t input_signal_idx;  // accumulated each step (unused if CONST_INPUT)
    uint16_t reset_signal_idx;  // rising edge -> reset_value (0xFFFF = unused)
    uint16_t enable_signal_idx; // gate: accumulates only while > 0 (0xFFFF = always)
    uint16_t dest_signal_idx;   // output value slot
    float input_const;          // accumulated instead when CONST_INPUT is set
    float min_value;            // clamp; max <= min disables clamping
    float max_value;
    float reset_value;          // loaded on the reset input's rising edge
    float start_value;          // v17: seeded into the slot when the config loads
                                // (a restored PRESERVE value overrides it)
    uint8_t rate_hz;            // steps per second, 1..INTEGRATOR_MAX_HZ
    uint8_t flags;              // INTEGFLAG_*
};

// Transmit CRC8 rule (CMD_WRITE/READ_CRC8_CFG). Binds to a MESSAGE table
// entry; the composer stamps the computed byte into the frame LAST — after
// the channels and, on a compound message, the variant's selector — and
// publishes it to dest_signal_idx. The parameterisation is the standard
// CRC-8 set (x^8 implicit): SAE J1850 = 0x1D/0xFF/0xFF, CCITT = 0x07/0/0.
constexpr uint8_t CRC8FLAG_ACTIVE  = 0x01;
constexpr uint8_t CRC8FLAG_REF_IN  = 0x02; // reflect each input byte first
constexpr uint8_t CRC8FLAG_REF_OUT = 0x04; // reflect the register before final XOR
// The CAN Triple 2.0's long rules (store v22): this record carries more of the
// elements of the rule before it, and is no rule of its own. ACTIVE is clear on
// it, so a firmware before long rules passes over it as a rule not in use.
constexpr uint8_t CRC8FLAG_CONTINUATION = 0x08;

constexpr int CRC8_MAX_ELEMENTS = 15;
// LONG RULES (the CAN Triple 2.0 from its store v22, CAPACITY_CRC8_LONG_RULES):
// its record holds CRC8_V2_RECORD_ELEMENTS elements, and a rule of more, up to
// CRC8_MAX_RULE_ELEMENTS, carries the rest in the records right after it, each
// flagged CRC8FLAG_CONTINUATION alone with the rule's msg_idx and the count it
// holds. The rule's own record holds every other field and the WHOLE rule's
// element_count. The Manager keeps those records in the struct below too, and
// sends the 2.0's 26-byte form as two runs of it (V2_CRC8_*).
constexpr int CRC8_V2_RECORD_ELEMENTS = 8;
constexpr int CRC8_MAX_RULE_ELEMENTS = 70;

// elem_type values: what one element feeds into the CRC, in element order.
constexpr uint8_t CRC8_ELEM_ID   = 0; // elem_value = shift 0..3: (id >> 8*v) & 0xFF
constexpr uint8_t CRC8_ELEM_DATA = 1; // elem_value = frame byte, 0 past the DLC: 0..7 on
                                      // the CAN Triple, 0..63 on the 2.0
constexpr uint8_t CRC8_ELEM_RAW  = 2; // elem_value fed as-is
// The CAN Triple 2.0 line's, where its capacity report states them
// (CAPACITY_CRC8_*). A firmware without them skips the element, feeding
// nothing, and stamps a different checksum — so they go nowhere else.
constexpr uint8_t CRC8_ELEM_ID_ALL = 3;        // the whole identifier: elem_value below
constexpr uint8_t CRC8_IDALL_BYTES_MASK = 0x07; // 1..4 bytes; 0 = by the frame (2 for an
                                                // 11-bit identifier, 4 for a 29-bit one)
constexpr uint8_t CRC8_IDALL_LSB_FIRST = 0x80;  // clear: the most significant byte first
// A RUN of frame bytes in one element: elem_type = CRC8_ELEM_DATA_RUN | first
// (0..63), elem_value = last (0..63). Fed first to last, rising or falling,
// with the rule's own byte_location left out.
constexpr uint8_t CRC8_ELEM_DATA_RUN = 0x40;
constexpr uint8_t CRC8_ELEM_RUN_MASK = 0xC0;
constexpr uint8_t CRC8_RUN_FIRST_MASK = 0x3F;
constexpr uint8_t CRC8_RUN_LAST_MASK = 0x3F;

// v16: the four document-wide message passwords, as they ride in the config
// header. A slot holding kNoAccessKey (0) is empty.
//
// UNLIKE the device's own access keys, these COME BACK OUT on a Get. Those gate
// the device and are write-only by design; these are the lock on a marking the
// Device Manager enforces, and a configuration read back without them has
// marked messages nobody can open, edit or release.
struct MessagePasswordRecord {
    uint32_t key[kMsgPasswordSlots];
};

// UDS REQUESTS (the 2.0 line's protocol.h, "UDS REQUESTS"; store v23). The
// unit is the tester: one record makes one diagnostic request of one ECU over
// ISO 15765-2 and decodes the response. request_msg is a TRANSMIT message
// flagged MSGTX_UDS_REQUEST (the request's identifier, bus, frame format and
// timing); response_msg a RECEIVE message flagged MSGRX_UDS_RESPONSE (the
// response's identifier, whose channels decode the whole reassembled response
// by byte, byte 0 the service byte), or SIG_MSG_NONE when none is awaited.
// `request` is the request's bytes, the service first; response_max the bytes
// of a response kept for the channels (the bus's buffer in the unit's RAM is
// the largest request or response_max on it: planUdsBytes); timeout_ms the
// wait for the response and pending_ms the wait after a 7F xx 78; block_size
// and st_min the flow control the unit sends; status_signal_idx a channel told
// how each request ended: 0 a positive response, 1..255 the negative
// response's code, 256 no response, 257 a transport fault.
constexpr int UDS_REQUEST_MAX = 64;
constexpr int UDS_RESPONSE_MAX = 4095;
constexpr uint8_t UDSFLAG_ACTIVE = 0x01;
constexpr uint8_t UDSFLAG_PAD = 0x02; // frames padded to 8 bytes with pad_byte
constexpr uint8_t UDSFLAG_NO_RESPONSE = 0x04; // nothing awaited: the request ends when it is out
// DIAGNOSTIC RESPONDER (firmware 2.1.0, DeviceCapacity::diagResponder; the
// unit's protocol.h, "DIAGNOSTIC RESPONDER"): the unit answers rather than asks.
// request_msg is the request's PHYSICAL address, a receive message flagged
// MSGRX_DIAG_REQUEST, and functional_msg its FUNCTIONAL one, or SIG_MSG_NONE;
// response_msg the answer, a transmit message flagged MSGTX_DIAG_RESPONSE whose
// channels are composed after the answer's fixed bytes. `request` holds the
// request_len bytes a request must be (1..7, a single frame), then `reserved`
// fixed bytes; status_signal_idx is counted up by each answer. The bus's
// buffer holds the longest answer of more than 7 bytes (planUdsBytes).
constexpr uint8_t UDSFLAG_RESPONDER = 0x08;
constexpr int DIAG_REQUEST_MAX = 7; // a single frame's
constexpr int UDS_RESULT_TIMEOUT = 256;
constexpr int UDS_RESULT_TRANSPORT = 257;
struct UdsConfig {
    uint16_t request_msg;
    uint16_t response_msg;
    uint16_t status_signal_idx;
    uint16_t timeout_ms;
    union {
        uint16_t pending_ms;
        uint16_t functional_msg; // a responder's (UDSFLAG_RESPONDER)
    };
    uint16_t response_max;
    uint8_t flags;
    uint8_t pad_byte;
    uint8_t block_size;
    uint8_t st_min;
    uint8_t request_len;
    uint8_t reserved; // a responder's: the answer's fixed bytes, after the request's
    uint8_t request[UDS_REQUEST_MAX];
};

// MESSAGE OPTIONS (the 2.0 line's protocol.h, "MESSAGE OPTIONS"; store v26,
// firmware 2.1.0): what a message does beyond its record, one record per
// message that does more, in msg_idx order (DeviceTable::MsgOptions).
//
//   transmit   tx_mode: TXMODE_ON_CHANGE (a frame when what it carries changes,
//              gap_ms apart at the least, and on its period as a heartbeat; 0
//              none), TXMODE_ON_EVENT (on the rising edge of User Condition
//              `source`: `repeats` frames gap_ms apart) or TXMODE_ON_RECEIPT
//              (composed over each frame RECEIVE message `source` brings, at
//              once, its channels packed over the received bytes; gap_ms the
//              least time between; MSGOPT_KEEP_LENGTH the received frame's
//              length). MSGOPT_COUNTER: an ALIVE COUNTER of counter_bits at
//              counter_start (MSGOPT_COUNTER_MOTOROLA for a big-endian one),
//              counter_min..counter_max (max < min: the field's whole range) by
//              counter_step a frame, packed before the checksum; the value sent
//              is told to dest_signal_idx.
//   receive    MSGOPT_ID_MASK: frames whose identifier matches the message's
//              under id_mask, where no receive message has it exactly; the
//              free bits, gathered low to high, told to dest_signal_idx.
constexpr uint8_t MSGOPT_ACTIVE           = 0x01;
constexpr uint8_t MSGOPT_COUNTER          = 0x02;
constexpr uint8_t MSGOPT_COUNTER_MOTOROLA = 0x04;
constexpr uint8_t MSGOPT_ID_MASK          = 0x08;
constexpr uint8_t MSGOPT_KEEP_LENGTH      = 0x10;
constexpr uint8_t TXMODE_NONE       = 0; // cyclic or triggered, as the record says
constexpr uint8_t TXMODE_ON_CHANGE  = 1;
constexpr uint8_t TXMODE_ON_EVENT   = 2;
constexpr uint8_t TXMODE_ON_RECEIPT = 3;
constexpr int MSGOPT_COUNTER_BITS_MAX = 16;
struct MessageOptionConfig {
    uint16_t msg_idx;
    uint8_t flags;           // MSGOPT_*
    uint8_t tx_mode;         // TXMODE_*
    uint16_t source;         // ON_EVENT: a condition; ON_RECEIPT: a receive message
    uint16_t gap_ms;
    uint8_t repeats;         // ON_EVENT: frames an event (0 as 1)
    uint8_t counter_bits;    // 1..16 (0 as 8)
    uint16_t counter_start;  // its LSB, byte * 8 + bit
    uint16_t counter_min;
    uint16_t counter_max;
    uint8_t counter_step;    // 0 as 1
    uint8_t reserved;        // 0
    uint16_t dest_signal_idx; // the counter's value, or the matched identifier's free bits
    uint32_t id_mask;
};

// PID CONTROLLERS (the 2.0 line's protocol.h, "PID CONTROLLERS"; store v26,
// firmware 2.1.0; DeviceTable::Pid): a closed loop the unit runs in its
// calculation pass after the maths rows, on every 10 ms pass and never on a
// received frame's, driving `dest_signal_idx` so that `measure_idx` follows a
// setpoint. Never budgeted and never stopped, as a script can be.
//
//   e = setpoint - measurement, 0 within +/- deadband
//   output = feed-forward + Kp e + I + Kd d, held to [out_min, out_max]
//   I     += Ki e dt, held to [i_min, i_max]; it takes the output as far as a
//            limit and no further
//   d      = -d(measurement)/dt, or de/dt with PIDFLAG_D_ON_ERROR, smoothed as
//            an exponential moving average of time constant d_filter_s
//
// A channel index of SIG_MSG_NONE takes the constant beside it (setpoint, the
// gains) or means none (no feed-forward, always enabled, never reset, tracking
// the feed-forward). Disabled (enable not > 0), the output is the track channel
// held to the limits and the integral is worked back from it, so enabling again
// does not jump. Limits whose max <= min do not limit.
constexpr uint8_t PIDFLAG_ACTIVE     = 0x01;
constexpr uint8_t PIDFLAG_D_ON_ERROR = 0x02;
struct PidConfig {
    uint16_t measure_idx;     // the measured channel
    uint16_t dest_signal_idx; // the output channel
    uint16_t setpoint_idx;    // SIG_MSG_NONE: `setpoint`
    uint16_t kp_idx;          // the gains' channels; SIG_MSG_NONE: the constant
    uint16_t ki_idx;
    uint16_t kd_idx;
    uint16_t ff_idx;          // the feed-forward; SIG_MSG_NONE: none
    uint16_t enable_idx;      // runs while > 0; SIG_MSG_NONE: always
    uint16_t track_idx;       // the output while disabled; SIG_MSG_NONE: the feed-forward
    uint16_t reset_idx;       // the integral is 0 while > 0; SIG_MSG_NONE: never
    float setpoint;
    float kp;
    float ki;                 // per second
    float kd;                 // seconds
    float out_min;
    float out_max;
    float i_min;
    float i_max;
    float d_filter_s;         // <= 0: none
    float deadband;           // <= 0: none
    uint8_t flags;            // PIDFLAG_*
    uint8_t reserved[3];      // 0
};

// THE CHECKSUM RULE (a CAN Triple 2.0 from store v26, firmware 2.1.0;
// CAPACITY_CRC8_ALGORITHMS): the record grew six bytes into a rule for the
// checksums vehicles use beside the CRC-8 — a CRC of 8 or 16 bits, a SUM or an
// XOR, 4..16 bits wide, at any start bit in either byte order, of bytes or
// nibbles, negated, with the frame's length and a Data ID among its elements.
// The 2.0's protocol.h, "THE CHECKSUM RULE", has the whole of it.
constexpr uint8_t CHKALGO_CRC = 0;
constexpr uint8_t CHKALGO_SUM = 1;
constexpr uint8_t CHKALGO_XOR = 2;
constexpr uint8_t chkAlgo(uint8_t algoWidth) { return uint8_t(algoWidth >> 6); }
constexpr uint8_t chkWidth(uint8_t algoWidth)
{
    return uint8_t((algoWidth & 0x1Fu) == 0u ? 8u : (algoWidth & 0x1Fu));
}
constexpr uint8_t chkAlgoWidth(uint8_t algo, uint8_t width)
{
    return uint8_t((algo << 6) | (width & 0x1Fu));
}
constexpr uint8_t CHKFLAG_NEGATE   = 0x10; // the result negated (two's complement)
constexpr uint8_t CHKFLAG_MOTOROLA = 0x20; // a big-endian field, start_bit its LSB
constexpr uint8_t CHKFLAG_NIBBLES  = 0x40; // a SUM or an XOR of nibbles
constexpr uint8_t CHKFLAG_DATAID   = 0x80; // the rule has a Data ID list (its last record)
constexpr uint8_t CRC8_ELEM_LENGTH = 4;    // feeds the frame's length in bytes
constexpr uint8_t CRC8_ELEM_DATAID = 5;    // feeds the Data ID the frame's counter picks
constexpr uint8_t CRC8_DATAID_HIGH = 0x40; // CRC8_ELEM_DATAID's value: the high nibble
constexpr uint8_t CRC8_DATAID_BYTE_MASK = 0x3F;
constexpr int CRC8_DATAID_COUNT = 16;

// The Manager's record is a SUPERSET no unit takes whole: the CAN Triple's
// record is its first CRC8_1X_RECORD_BYTES, and the 2.0's three runs of it
// (V2_CRC8_*): the fields and 8 element types, 8 element values, and from
// store v26 the six bytes after the 1.x record's forty.
struct Crc8Config {
    uint16_t msg_idx;          // the message table entry this rule stamps
    uint16_t dest_signal_idx;  // slot the CRC publishes to (SIG_MSG_NONE = none)
    uint8_t byte_location;     // frame byte receiving the CRC, 0..7 (0..63 on the 2.0;
                               // from store v26 start_bit's byte)
    uint8_t polynomial;        // a 16-bit CRC's low byte
    uint8_t init_value;        // the seed's low byte
    uint8_t final_xor;         // the final XOR's low byte
    uint8_t flags;             // CRC8FLAG_*, and from store v26 CHKFLAG_*
    uint8_t element_count;     // 1..CRC8_MAX_ELEMENTS
    uint8_t elem_type[CRC8_MAX_ELEMENTS];
    uint8_t elem_value[CRC8_MAX_ELEMENTS];
    // Store v26 (CAPACITY_CRC8_ALGORITHMS): zero is the CRC-8 every rule before
    // it was, at byte_location.
    uint8_t algo_width;        // chkAlgoWidth(CHKALGO_*, bits); 0: an 8-bit CRC
    uint8_t poly_hi;           // a 16-bit CRC's generator, high byte
    uint8_t init_hi;           // the seed's high byte
    uint8_t xor_hi;            // the final XOR's high byte
    uint16_t start_bit;        // the checksum's LSB, byte * 8 + bit, 0..511
};
constexpr int CRC8_1X_RECORD_BYTES = 40; // the CAN Triple's record: the struct to start_bit's
                                         // fields

struct DeviceStatus {
    uint32_t uptime_ms;
    uint32_t rx_count[3];
    uint32_t tx_count[3];
    uint8_t bus_state[3];
    uint16_t active_msg_count;
    uint16_t active_sig_count;
    uint16_t active_math_count;
    uint16_t active_cond_count;
};

struct ControlCanPayload {
    uint8_t bus_idx;         // 1..3
    uint8_t mode;            // 0 = off, 1 = active, 2 = listen-only
    uint32_t baud_rate;
    uint32_t data_baud_rate; // > baud_rate enables CAN FD with BRS
    uint8_t termination;     // v9: 1 = enable the bus termination resistor
    // VEHICLE SLEEP (a CAN Triple 2.0 from firmware 2.1.0; CAPACITY_CAN_BUS_SLEEP):
    // the bus is watched, and quiet once it has received nothing for this long;
    // the unit sleeps — sends none of its own traffic — while every watched bus
    // is quiet. 0: not watched. Sent only to a unit that takes it: every other
    // unit's CONTROL_CAN and READ_CAN_SETUP carry the first
    // CONTROL_CAN_V1_BYTES, and a 13-byte write would be refused.
    uint16_t idle_ms;
};
constexpr int CONTROL_CAN_V1_BYTES = 11;

// kbps <-> Hz for the bus rates, in ONE place because 83 is the label that
// lies: "83.3k" is GMLAN's 83,333 bit/s (1 Mbit / 12), and the kbps*1000 the
// other rates use would program 83,000 — 0.4% slow, enough that a real GMLAN
// node answers with error frames instead of ACKs. Every conversion in either
// direction goes through this pair so the two directions cannot disagree.
constexpr uint32_t busRateHz(int kbps)
{
    return kbps == 83 ? 83333u : uint32_t(kbps) * 1000u;
}
constexpr int busRateKbpsFromHz(uint32_t hz)
{
    return hz == 83333u ? 83 : int(hz / 1000u);
}

// v19: the access keys as they sit in the device's flash header. Mirrors
// AccessKeyRecord in firmware/include/protocol.h byte for byte — the pair is
// asserted equal in test_firmware_link, the only place both headers are visible.
// The keys are write-only: nothing reads them back, so the wire never carries
// one and a serial capture yields nothing to replay.
constexpr int ACCESS_CHALLENGE_LEN   = 16;
constexpr uint8_t ACCESS_FN_SEND       = 0;
constexpr uint8_t ACCESS_FN_GET        = 1;
constexpr uint8_t ACCESS_FN_EDIT_COMMS = 2;
// Firmware 1.0.14: the CAN Viewer password — raw frame stream and injection.
// Its key is NOT in AccessKeyRecord (it sits in the flash header's tail, so the
// store layout did not move), hence the record's own count below.
constexpr uint8_t ACCESS_FN_CAN_VIEWER = 3;
constexpr int ACCESS_FN_COUNT        = 4;
constexpr int ACCESS_FN_RECORD_KEYS  = 3; // functions keyed in AccessKeyRecord.keys
constexpr uint8_t ACCESS_MASK_SEND       = 1u << ACCESS_FN_SEND;
constexpr uint8_t ACCESS_MASK_GET        = 1u << ACCESS_FN_GET;
constexpr uint8_t ACCESS_MASK_EDIT_COMMS = 1u << ACCESS_FN_EDIT_COMMS;
constexpr uint8_t ACCESS_MASK_CAN_VIEWER = 1u << ACCESS_FN_CAN_VIEWER;
// READ_ACCESS_KEYS's third byte on 1.0.14: every function the firmware has.
constexpr uint8_t ACCESS_FN_KNOWN_MASK =
    ACCESS_MASK_SEND | ACCESS_MASK_GET | ACCESS_MASK_EDIT_COMMS | ACCESS_MASK_CAN_VIEWER;

struct AccessKeyRecord {
    uint8_t set_mask;                              // ACCESS_MASK_*; 0 = no passwords
    uint8_t keys[ACCESS_FN_RECORD_KEYS][ACCESS_KEY_LEN]; // never read back off the device
    // v17: Protected Comms slots 2..4 (slot 1 is keys[ACCESS_FN_EDIT_COMMS]).
    // An all-zero key is an empty slot; any non-empty slot proves the function.
    uint8_t prot_comms_extra[3][ACCESS_KEY_LEN];
};

struct AccessKeyWritePayload {
    uint8_t function;               // ACCESS_FN_*
    uint8_t clear;                  // non-zero = remove the password
    uint8_t key[ACCESS_KEY_LEN];
    // v17: which Protected Comms slot (1..4); ignored for Send and Get. The
    // device also accepts the old 6-byte payload as slot 1.
    uint8_t slot;
};

struct InjectCanPayload {
    uint8_t bus_idx;        // 1..3
    uint32_t can_id;
    uint8_t flags;          // bit0 = extended, bit1 = fd
    uint8_t data_len;       // 0..64 (physical TX truncates to 8)
    uint8_t data[64];
};

// CMD_SET_OVERRIDE payload: enable 1 pins signal_idx at value, 0 releases it.
struct OverridePayload {
    uint16_t signal_idx;
    uint8_t enable;
    float value;
};

struct MonitorStreamPayload {
    uint32_t timestamp_ms;
    uint8_t bus_idx;        // 1..3
    uint8_t direction;      // 0 = Rx, 1 = Tx
    uint32_t can_id;
    uint8_t flags;          // MONFLAG_* (extended / FD / BRS / ESI)
    uint8_t data_len;
    uint8_t data[64];
};

struct SignalValueEntry {
    uint16_t signal_idx;
    float physical_value;
};

// v3: up/down counter â€” edge-triggered on the rising edge of boolean channels.
struct CounterConfig {
    uint16_t up_signal_idx;     // 0xFFFF = unused
    uint16_t down_signal_idx;
    uint16_t follow_signal_idx;
    uint16_t reset_signal_idx;
    uint16_t enable_signal_idx; // 0xFFFF = always enabled
    uint16_t dest_signal_idx;
    float min_value;
    float max_value;
    float reset_value;
    float step;
    uint8_t mode;               // COUNTER_MODE_*
    uint8_t flags;              // COUNTERFLAG_*
    // COUNTER_MODE_RATE: steps per second, 1..COUNTER_MAX_HZ. The record grew
    // 30 -> 31 for this at no cost in device flash (slots pad to 8, and both
    // 30 and 31 pad to 32). On the wire it was free at the old 112-byte cap
    // (4 + 3*31 = 97, still 3 records per frame) and costs exactly one record
    // per frame at 496: WRITE_CHUNK_COUNTERS is 15 where a 30-byte record would
    // have fitted 16. Fifty counters is 4 frames either way.
    uint8_t rate_hz;
    // v15: where each input comes from, two bits each. A SIGNAL input reads the
    // channel at *_signal_idx; a MESSAGE input treats that same field as a
    // MESSAGE index and is true only on the pass the frame happened. Follow has
    // no kind — it reads a value, and a frame arriving has none.
    //
    // Free, and by the same accident the rate_hz note above describes: 31 bytes
    // and 32 both pad to a 32-byte slot, so the byte was already being written.
    // That slack is now spent; the next field costs 400 B.
    uint8_t input_kinds;
};

// Two bits per counter input, in input_kinds.
enum CounterSrc : uint8_t {
    COUNTER_SRC_SIGNAL = 0,
    COUNTER_SRC_MSG_RX = 1,
    COUNTER_SRC_MSG_TX = 2,
};
constexpr int kCounterSrcShiftUp = 0;
constexpr int kCounterSrcShiftDown = 2;
constexpr int kCounterSrcShiftReset = 4;
constexpr int kCounterSrcShiftEnable = 6;

// CMD_WRITE/READ_DEVICE_CHANNELS payload — one destination slot per device
// channel, SIG_MSG_NONE for the ones this configuration does not read.
// Indexed by the DEVCH_* ids below, which the channel catalogue also carries,
// so the mapper walks the catalogue instead of naming each channel.
//
// DEVCH_ONTIME is 0 and must stay there: the struct began as a bare
// `uint16_t ontime_signal_idx`, so keeping OnTime first makes the old 2-byte
// payload a valid PREFIX of this one, which is what lets device firmware accept
// a short write from an older GUI rather than NACKing it. Mirrors protocol.h.
enum DeviceChannelBusField {
    DEVCH_BUS_RX_ERRORS     = 0, // REC, 0..127
    DEVCH_BUS_TX_ERRORS     = 1, // TEC, 0..255
    DEVCH_BUS_WARNING       = 2, // 1 once either counter reaches 96
    DEVCH_BUS_ERROR_PASSIVE = 3, // 1 while the node is error-passive
    DEVCH_BUS_BUS_OFF       = 4, // 1 while the node is bus-off
    DEVCH_BUS_ERROR_FRAMES  = 5, // accumulated protocol errors since boot
    DEVCH_BUS_RX_COUNT      = 6, // frames received since boot
    DEVCH_BUS_TX_COUNT      = 7, // frames transmitted since boot
    DEVCH_BUS_LOAD          = 8, // estimated bus utilisation, 0..100 %
    // Times the firmware has RESTARTED this bus after bus-off — the attempt,
    // not the outcome, because a restart on a still-faulty bus is undone faster
    // than one sample. Reads with DEVCH_BUS_BUS_OFF, which carries the outcome:
    // off=1 with this climbing is a bus being retried and failing every time,
    // off=0 with this climbing is one that is flapping.
    DEVCH_BUS_OFF_RECOVERIES = 9,
    DEVCH_PER_BUS            = 10
};

// bus0 is 0-BASED (bus 1 is 0), unlike the 1-based bus_idx used on the wire.
constexpr int DEVCH_ONTIME = 0;
constexpr int DEVCH_BUS_BASE = 1;
constexpr int DEVCH_BUS_COUNT = 3;
// Store v9: the MCU health block, APPENDED after the bus blocks so every index
// above survives — the same rule that keeps OnTime at 0, applied at the other
// end. Temperature and VDDA come off the ADC's internal sensors with the
// factory calibration points applied; the MIN/MAX pair are the excursions
// since BOOT, not since config load — they survive CLEAR_CONFIG the way the
// CAN error totals do — and the reset reason is read once from the RCC flags
// at boot and latched.
constexpr int DEVCH_MCU_TEMP     = DEVCH_BUS_BASE + DEVCH_BUS_COUNT * DEVCH_PER_BUS; // 31
constexpr int DEVCH_MCU_VDDA     = DEVCH_MCU_TEMP + 1; // 32
constexpr int DEVCH_MCU_VDDA_MIN = DEVCH_MCU_TEMP + 2; // 33
constexpr int DEVCH_MCU_TEMP_MAX = DEVCH_MCU_TEMP + 3; // 34
constexpr int DEVCH_RESET_REASON = DEVCH_MCU_TEMP + 4; // 35
// Store v20 (firmware 1.0.13): the LOAD block — whether the unit is keeping up.
// Appended again, so every index above survives. Frames each bus received and
// the firmware lost before the engine saw them (one channel per bus, here and
// not in the per-bus block because widening DEVCH_PER_BUS would renumber
// everything after CAN1), the share of the last second the processor was busy,
// and the longest single turn of the main loop in that second.
constexpr int DEVCH_RX_DROPPED_BASE = DEVCH_MCU_TEMP + 5;                 // 36..38
constexpr int DEVCH_CPU_LOAD     = DEVCH_RX_DROPPED_BASE + DEVCH_BUS_COUNT; // 39
constexpr int DEVCH_LOOP_TIME    = DEVCH_CPU_LOAD + 1;                    // 40
constexpr int DEVCH_COUNT        = DEVCH_CPU_LOAD + 2;                    // 41
// Firmware 1.0.15: the extended device channels — ids past the header's list,
// carried by CMD_WRITE/READ_DEVICE_CHANNELS_EXT and stored in a record of their
// own, so adding them cost no store bump. First: frames each bus was asked to
// transmit that never reached the wire (its transmit ring was full, or the
// peripheral was holding them when the bus was stopped), counted frame by
// frame since boot.
constexpr int DEVCH_EXT_BASE        = DEVCH_COUNT;                            // 41
constexpr int DEVCH_TX_DROPPED_BASE = DEVCH_EXT_BASE;                         // 41..43
// The supply, measured by the CAN Triple 2.0 (HW_FEAT_SUPPLY_SENSE; a board
// without it publishes 0): the supply input, averaged over 100 ms; its lowest
// and highest single 10 ms reading since boot while a supply was connected; and
// the 5 V the USB port provides the unit.
constexpr int DEVCH_SUPPLY          = DEVCH_TX_DROPPED_BASE + DEVCH_BUS_COUNT; // 44
constexpr int DEVCH_SUPPLY_MIN      = DEVCH_SUPPLY + 1;                        // 45
constexpr int DEVCH_SUPPLY_MAX      = DEVCH_SUPPLY + 2;                        // 46
constexpr int DEVCH_USB_SUPPLY      = DEVCH_SUPPLY + 3;                        // 47
// VEHICLE SLEEP (a CAN Triple 2.0 from firmware 2.1.0): 1 while the unit is
// asleep (ControlCanPayload.idle_ms), and how long each bus has been quiet, in
// seconds, 0.01 s apart (it counts from boot on a bus never heard).
constexpr int DEVCH_ASLEEP          = DEVCH_SUPPLY + 4;                        // 48
constexpr int DEVCH_BUS_IDLE_BASE   = DEVCH_ASLEEP + 1;                        // 49..51
// DEVICE SCRIPT RUNNING (the same firmware): 1 while a device script is loaded,
// verified and has not faulted, 0 with none or once a fault has suspended it,
// so a User Condition can put the outputs it drives to safe values.
constexpr int DEVCH_SCRIPT_RUNNING  = DEVCH_BUS_IDLE_BASE + DEVCH_BUS_COUNT;   // 52
constexpr int DEVCH_EXT_END         = DEVCH_SCRIPT_RUNNING + 1;                // 53
constexpr int DEVCH_EXT_COUNT       = DEVCH_EXT_END - DEVCH_EXT_BASE;         // 12
// Every device channel id this build knows, both lists: what a Send allocates
// a slot for, one each.
constexpr int DEVCH_TOTAL           = DEVCH_EXT_END;                          // 53
constexpr int devChBus(int bus0, int field)
{
    return DEVCH_BUS_BASE + bus0 * DEVCH_PER_BUS + field;
}

// Why the last reset happened, for DEVCH_RESET_REASON. The numbering is WIRE
// CONTRACT, not implementation convenience: the channel catalogue carries these
// as the display enumeration for Device Last Reset Reason, so every label the
// GUI shows is only true if these values are. POWER_ON vs BROWNOUT: the RCC
// cannot tell them apart (a true power-on raises the brownout flag too), so the
// firmware disambiguates with a .noinit RAM magic — random garbage after a cold
// power-up, intact after a brownout-depth dip that reset the core but never
// drained the SRAM.
constexpr uint8_t RESET_REASON_UNKNOWN   = 0;
constexpr uint8_t RESET_REASON_POWER_ON  = 1;
constexpr uint8_t RESET_REASON_BROWNOUT  = 2;
constexpr uint8_t RESET_REASON_NRST      = 3; // the external reset pin
constexpr uint8_t RESET_REASON_SOFTWARE  = 4; // NVIC_SystemReset — CMD_RESET_DEVICE, a fault handler
constexpr uint8_t RESET_REASON_IWDG      = 5; // independent watchdog
constexpr uint8_t RESET_REASON_WWDG      = 6; // window watchdog
constexpr uint8_t RESET_REASON_LOW_POWER = 7;

struct DeviceChannelsConfig {
    uint16_t signal_idx[DEVCH_COUNT];
};

// A DeviceChannelsConfig with every channel marked unused.
//
// Use this instead of `DeviceChannelsConfig x{}` or `{SIG_MSG_NONE}`, and read
// the reason before replacing it with either: "unused" is 0xFFFF, but
// aggregate initialisation ZERO-fills whatever it does not name — and slot 0 is
// a perfectly valid destination. Both shorthands therefore produce a config
// that points 35 or 36 device channels at signal 0 and has the device overwrite
// it a hundred times a second. This was a one-field struct where `{SIG_MSG_NONE}`
// was correct; it is not one any more.
inline DeviceChannelsConfig unusedDeviceChannels()
{
    DeviceChannelsConfig c;
    for (int i = 0; i < DEVCH_COUNT; ++i)
        c.signal_idx[i] = SIG_MSG_NONE;
    return c;
}

// The extended list's destinations (CMD_WRITE/READ_DEVICE_CHANNELS_EXT), entry
// i for device channel DEVCH_EXT_BASE + i. The same zero-fill trap as above, so
// the same factory.
struct DeviceChannelsExtConfig {
    uint16_t signal_idx[DEVCH_EXT_COUNT];
};

inline DeviceChannelsExtConfig unusedDeviceChannelsExt()
{
    DeviceChannelsExtConfig c;
    for (int i = 0; i < DEVCH_EXT_COUNT; ++i)
        c.signal_idx[i] = SIG_MSG_NONE;
    return c;
}

// v3: timer â€” accumulates seconds while running, started/stopped on edges.
// v12: start and stop are CONDITION TERMS, the same 8-byte comparison record a
// User Condition is built from, so a timer can key off "RPM > 4000" or "this
// message was received" without a condition row standing in between. The edge is
// unchanged: the term yields a boolean and the timer triggers on its RISING
// edge, so the pre-v12 behaviour is exactly the term (channel NEQ 0).
//
// Field order matches the firmware exactly, which matters for the WIRE even
// though it does not affect the size: these structs are #pragma pack(1), so a
// record is the sum of its fields and 2*8 + 3*4 + 2 + 1 + 1 is 32 whatever the
// order. v12's comment claimed the order was what bought the 32; it was not.
struct TimerConfig {
    ConditionTerm start_term;
    ConditionTerm stop_term;
    float limit_value;
    float start_value;
    float stop_value;
    uint16_t dest_signal_idx;
    uint8_t flags;              // TIMERFLAG_*
    uint8_t reserved;
};

// A term half that is not in use. Out of range is how a term says "never", the
// same thing the old 0xFFFF in start_signal_idx said.
constexpr uint16_t kTimerTermUnused = 0xFFFFu;

// A User Condition's term slot it does not use, on a unit that sizes its
// memory by the configuration (a CAN Triple 2.0 from phase 4): out of range
// names no channel. A zeroed slot names channel 0, and that unit's engine makes
// a dependency reference for every slot that names a channel, used or not
// (device_mapper.cpp, mapToDevice).
constexpr uint16_t kConditionTermUnused = 0xFFFFu;

// v6: constant â€” writes a fixed value into a generated channel's slot.
struct ConstantConfig {
    uint16_t dest_signal_idx;
    float value;
    uint8_t is_active;
};

// v11: message relay â€” masked-ID gateway rule, checked on every received frame.
struct RelayConfig {
    uint32_t address;
    uint32_t bitmask;
    uint8_t flags;            // RELAYFLAG_*
    uint8_t src_bus;          // bus this rule listens on (1..3)
    uint8_t forward_bus_mask; // bit0=CAN1 bit1=CAN2 bit2=CAN3
    // The relay rule's NAME, on the same terms as CanMessageConfig::label: a
    // relay is a section in the list like any other, and a Get returning every
    // message's name but inventing "Relay 0x640" for these would be a hole with
    // no reason behind it. 32 slots going 16 -> 32 costs 512 B.
    char label[MESSAGE_LABEL_LEN];
};

// v13: 2x16 lookup table â€” one axis, up to 16 ascending sites (x_count active).
// Split across two records at the SAME index in two parallel tables. The reason
// given when it was written — a combined 134-byte record cannot fit the
// 112-byte payload cap — expired when the cap went to 496; 134 would fit a
// frame now. The split stays because of the OTHER limit, which did not move:
// the device pads every record to an 8-byte slot and MAX_PADDED_RECORD is 112,
// so a 134-byte record has nowhere to live in flash regardless of how it
// travels. The device evaluates table t only when both tables hold a record at
// index t.
struct Table2x16Def {
    uint16_t x_signal_idx;    // input axis channel
    uint16_t dest_signal_idx; // output value slot
    uint8_t flags;            // TABLEFLAG_ACTIVE | TABLEFLAG_X_INTERP
    uint8_t x_count;          // active sites, 1..16
    float x_sites[TABLE_2X16_SITES];
};

struct Table2x16Out {
    float outputs[TABLE_2X16_SITES];
};

// 8x8 lookup table — X and Y axes, up to 8 ascending sites each (x_count /
// y_count active), replacing the v12 4x4. Split like the 2x16, and for what is
// now the 2x16's surviving reason: a combined record is
// 2+2+2+1+1+1 + 8*4 + 8*4 + 64*4 = 329 bytes, which the 496-byte payload cap
// would carry but MAX_PADDED_RECORD (112) cannot store — PAD8(329) is 336.
//
// The split is Def + one record per grid ROW, NOT Def + one grid blob. Table t
// owns Def index t and Row indices t*8 .. t*8+7, and because PAD8(32) == 32
// those eight slots are byte-contiguous in the device's flash: the engine takes
// one pointer at row t*8 and reads grid[y*8 + x], exactly as the 4x4's
// outputs[y*4 + x] did. That property is the reason for this shape — any other
// chunking costs a reassembly buffer in RAM the device does not have.
//
// TORN-UPLOAD SAFETY, inherited from the 2x16 and equally load-bearing here:
// only the Def carries TABLEFLAG_ACTIVE, the Rows carry no flags of their own,
// and the device evaluates table t only once it holds a Def at t AND at least
// (t+1)*8 rows. Unprogrammed flash reads 0xFF, which as a float is NaN, so that
// guard is what stops a half-uploaded grid poisoning an output channel. The host
// side of the same guarantee is the write ORDER — rows before def — in
// config_transfer.cpp.
struct Table8x8Def {
    uint16_t x_signal_idx;
    uint16_t y_signal_idx;
    uint16_t dest_signal_idx;
    uint8_t flags;            // TABLEFLAG_ACTIVE | X_INTERP | Y_INTERP
    uint8_t x_count;          // active X sites, 1..8
    uint8_t y_count;          // active Y sites, 1..8
    float x_sites[TABLE_8X8_SITES];
    float y_sites[TABLE_8X8_SITES];
};

// ONE grid row: the outputs at a fixed y, x ascending. Record index t*8 + y.
//
// The firmware calls this struct Table8x8Row. The GUI cannot: ct::Table8x8Row is
// already the DOCUMENT row in comms_types.h — one whole table, one line in the
// Tables dialog — and device_mapper.h has both headers open at once, so the two
// meanings of "row" would collide in one namespace. GridRow says which row is
// meant. Same 32 bytes, same field, same order; test_firmware_link asserts the
// pair against the firmware header, which is where the names are reconciled.
struct Table8x8GridRow {
    float v[TABLE_8X8_SITES];
};

// LOOKUP TABLES of any shape (2.0 line, store v25), of one, two or three inputs,
// its axes. A 1-axis table maps an X input through x_count sites to as many
// values; a 2-axis one (TABLEFLAG_Y_AXIS) maps X and Y through a grid of
// x_count x y_count values; a 3-axis one (and TABLEFLAG_Z_AXIS) maps X, Y and Z
// through z_count such grids, one at each Z site, over the same X and Y sites.
// Each axis interpolates or holds the nearest site, exactly as the 2x16's and
// 8x8's do, and clamps at its ends.
//
// Every number is kept in the type it needs (TABLE_TYPE_*), with its own
// decimal places: a stored integer is the value times 10^dps, a float the value
// itself. The numbers are in TableChunk records, a table's CONSECUTIVE from
// first_chunk, read by the unit as one block: the X sites, then the Y sites,
// then the Z sites, then the values grid by grid and row by row
// (values[(zi * y_count + yi) * x_count + xi]), each part from a multiple of
// its element's size — tableLayout() below, the device's own arithmetic, from
// which chunk_count is sized. The same torn-upload rule as the
// 8x8's: the chunks are written before the Defs, only a Def carries
// TABLEFLAG_ACTIVE, and a table is evaluated only when its chunks are all there
// and hold what tableLayout() says it needs.
constexpr int TABLE_MAX_SITES = 64;   // per axis
constexpr int TABLE_CHUNK_BYTES = 32;
constexpr int TABLE_MAX_DPS = 9;      // decimal places an integer number may have
constexpr uint16_t TABLE_NO_INPUT = 0xFFFF; // the input of an axis a table does not have
constexpr uint8_t TABLE_TYPE_U8 = 0;
constexpr uint8_t TABLE_TYPE_S8 = 1;
constexpr uint8_t TABLE_TYPE_U16 = 2;
constexpr uint8_t TABLE_TYPE_S16 = 3;
constexpr uint8_t TABLE_TYPE_U32 = 4;
constexpr uint8_t TABLE_TYPE_S32 = 5;
constexpr uint8_t TABLE_TYPE_F32 = 6;
constexpr uint8_t TABLE_TYPE_COUNT = 7;

struct TableDef {
    uint16_t x_signal_idx;    // X axis input channel
    uint16_t y_signal_idx;    // Y axis input channel (Y_AXIS), else TABLE_NO_INPUT
    uint16_t z_signal_idx;    // Z axis input channel (Z_AXIS), else TABLE_NO_INPUT
    uint16_t dest_signal_idx; // output channel
    uint16_t first_chunk;     // the table's first TableChunk record
    uint16_t chunk_count;     // its TableChunk records, consecutive
    uint8_t flags;            // TABLEFLAG_ACTIVE | X/Y/Z_INTERP | Y_AXIS | Z_AXIS
    uint8_t x_count;          // X sites, 1..TABLE_MAX_SITES
    uint8_t y_count;          // Y sites with a Y axis; 1 without
    uint8_t z_count;          // Z sites with a Z axis; 1 without
    uint8_t x_type;           // TABLE_TYPE_* of each X site
    uint8_t y_type;           // of each Y site (Y axis)
    uint8_t z_type;           // of each Z site (Z axis)
    uint8_t value_type;       // of each value
    uint8_t x_dps;            // decimal places, 0..TABLE_MAX_DPS
    uint8_t y_dps;
    uint8_t z_dps;
    uint8_t value_dps;
};

struct TableChunk {
    uint8_t bytes[TABLE_CHUNK_BYTES];
};

// The bytes one number of a TABLE_TYPE_* takes; 0 for no such type.
inline uint32_t tableTypeBytes(uint8_t type)
{
    switch (type) {
    case TABLE_TYPE_U8: case TABLE_TYPE_S8: return 1;
    case TABLE_TYPE_U16: case TABLE_TYPE_S16: return 2;
    case TABLE_TYPE_U32: case TABLE_TYPE_S32: case TABLE_TYPE_F32: return 4;
    default: return 0;
    }
}

// Where a table's parts start in its block, and the bytes it needs in all (0
// when a count, a type or a dps is out of range, or a Z axis comes without a
// Y): the device's tableLayout (protocol.h), which test_firmware_v2 holds this
// one to. An axis the table does not have starts where its sites would have.
inline uint32_t tableLayout(const TableDef &d, uint32_t *x_off, uint32_t *y_off,
                            uint32_t *z_off, uint32_t *value_off)
{
    *x_off = *y_off = *z_off = *value_off = 0;
    const bool hasY = (d.flags & TABLEFLAG_Y_AXIS) != 0;
    const bool hasZ = (d.flags & TABLEFLAG_Z_AXIS) != 0;
    const uint32_t nx = d.x_count, ny = hasY ? d.y_count : 1u, nz = hasZ ? d.z_count : 1u;
    const uint32_t xb = tableTypeBytes(d.x_type), vb = tableTypeBytes(d.value_type);
    const uint32_t yb = hasY ? tableTypeBytes(d.y_type) : 1u;
    const uint32_t zb = hasZ ? tableTypeBytes(d.z_type) : 1u;
    const uint32_t most = uint32_t(TABLE_MAX_SITES);
    if ((hasZ && !hasY) || nx < 1 || nx > most || ny < 1 || ny > most || nz < 1 || nz > most
        || !xb || !yb || !zb || !vb || d.x_dps > TABLE_MAX_DPS || d.value_dps > TABLE_MAX_DPS
        || (hasY && d.y_dps > TABLE_MAX_DPS) || (hasZ && d.z_dps > TABLE_MAX_DPS))
        return 0;
    uint32_t off = nx * xb;
    if (hasY)
        off = (off + yb - 1) / yb * yb;
    *y_off = off;
    off += hasY ? ny * yb : 0u;
    if (hasZ)
        off = (off + zb - 1) / zb * zb;
    *z_off = off;
    off += hasZ ? nz * zb : 0u;
    off = (off + vb - 1) / vb * vb;
    *value_off = off;
    return off + nx * ny * nz * vb;
}

// --- Firmware update -------------------------------------------------------
// Mirrors protocol.h. See the CMD_FW_UPDATE_* block near the top of this file
// for the sequence.

struct FwUpdateBeginPayload {
    uint32_t image_size;   // total bytes, 8-byte aligned, <= staging_capacity
    uint32_t image_crc32;  // what the device checks the staged bytes against
    uint16_t product_id;   // FW_PRODUCT_CAN_TRIPLE; anything else is refused
    uint16_t version_major;
    uint16_t version_minor;
    uint16_t version_patch;
};

// One chunk of script bytecode. A bare byte array on purpose: the structure
// inside is the VM's business (script_vm.h), and 64 is load-bearing because
// PAD8(64) == 64 keeps chunks byte-contiguous in device flash.
struct ScriptChunk {
    uint8_t b[64];
};

// CMD_SCRIPT_STATUS reply — what the device made of the stored script.
struct ScriptStatus {
    uint8_t  present;
    uint8_t  verify_result;  // SCRIPT_OK, or why the script was rejected
    uint8_t  fault;          // SCRIPT_FAULT_* from the last run
    uint8_t  suspended;      // faulted; will not run again until reload
    uint32_t code_bytes;
    uint32_t last_cost;      // budget units spent in the most recent tick
    uint32_t peak_cost;      // highest single-tick spend since load
    uint16_t num_state;
    uint16_t budget;         // the device's SCRIPT_TICK_BUDGET
    // Appended after the first shipping VM — every field above keeps its
    // offset. Budget units bound execution; these say what the bound is worth
    // in time (a 10 ms tick is 1,700,000 cycles at the CAN Triple's 170 MHz,
    // 1,600,000 at the CAN Triple 2.0's 160 MHz). cycles_valid is 0
    // on a part with no usable counter, and the two counts must NOT then be
    // shown as a script that costs nothing.
    //
    // Read replies with >= not ==: firmware older than this answers 20 bytes.
    uint32_t last_cycles;
    uint32_t peak_cycles;
    uint8_t  cycles_valid;
};

struct FwUpdateStatus {
    uint8_t  bootloader_version;   // 0 = this unit has no bootloader
    uint8_t  state;                // FW_STATE_*
    uint8_t  attempts;             // commit attempts against the staged image
    uint8_t  last_result;          // FW_RESULT_* — why the last commit failed
    uint32_t staged_size;
    uint32_t staged_crc32;
    uint16_t running_major;
    uint16_t running_minor;
    uint16_t running_patch;
    uint16_t running_store_version; // FLASH_STORE_VERSION of the running image
    uint32_t app_base;
    uint32_t staging_capacity;     // largest image this unit can accept
    uint8_t  staged_valid;
    uint8_t  reserved[3];
};

// CAN Triple 2.0 line: appended to FwUpdateStatus in the STATUS reply, 52 bytes
// in all. A 1.x unit answers the 32 bytes above alone, so the reply is read
// with >= on length and a reply without these is a unit without copies.
// Versions are packed as the 2.0's fw_version_pack() packs them: major, minor
// and patch in bits 23-16, 15-8 and 7-0 (FirmwareImage::packedVersionText).
struct FwUpdateStatus2 {
    uint8_t  running_slot;    // FW_SLOT_*: the copy the running image came from
    uint8_t  previous_slot;   // where a rollback goes; FW_SLOT_NONE: the factory copy
    uint8_t  trial_boots;     // > 0: on trial, and started this many times
    uint8_t  slots_valid;     // bit per copy (A, B, factory): it holds an image
    uint32_t failed_version;  // the image last rolled back from; 0 = none
    uint32_t slot_version[3]; // the images in A, B and factory; 0 = none
};

// CMD_GET_CAPACITY reply: this header, then table_count CapacityEntry records.
// Self-describing — read table_count entries, never DEVICE_TABLE_COUNT — and
// parsed with >= on length, like ScriptStatus: a .ctf carries the same bytes
// followed by code. See protocol/capacity.h for the parser.
struct CapacityReportHeader {
    uint8_t  format;        // CAPACITY_REPORT_FORMAT; anything else = cannot read
    uint8_t  table_count;   // entries that follow
    uint16_t store_version; // FLASH_STORE_VERSION of the layout described
};
struct CapacityEntry {
    uint16_t capacity;      // records the table holds
    uint16_t item_size;     // bytes per record — the wire record size
};

// Format 2 (the 2.0 line), after the entries. Read with >= on `size`: a later
// firmware may lengthen it without another format. Not part of the layout
// identity, which covers the entries alone.
constexpr int CAPACITY_SCRIPT_OPS = 48; // opcodes 0x00..0x2F
constexpr int CAPACITY_SCRIPT_FRAME_OPS = 16; // opcodes 0x40..0x4F (firmware 2.0.12)
constexpr int SCRIPT_FRAME_OPCODE_FIRST = 0x40; // script_vm.h, SCRIPT_OP_FRAME_FIRST
// The first bytecode version with TABLE, a lookup table read at a script's own
// inputs (script_vm.h, SCRIPT_VERSION_TABLES; firmware 2.1.0).
constexpr int SCRIPT_VERSION_WITH_TABLES = 3;
// One slice of the 2.0 engine's RAM (its arena), as the report states it: what
// it scales with (ARENA_MEASURE_* in the 2.0 protocol.h), the alignment it
// starts on and the bytes an entry takes.
struct CapacitySlice {
    uint8_t  measure;
    uint8_t  align;
    uint16_t bytes;
};
constexpr int CAPACITY_MAX_TABLES = 16; // CapacityExtension.ceiling[]
constexpr int CAPACITY_MORE_TABLES = 2; // CapacityExtension.ceiling_more[] (store v25)
constexpr int CAPACITY_MAX_STAGES = 8;  // CapacityExtension.stage_table[]
constexpr int CAPACITY_MAX_SLICES = 40; // CapacityExtension.slice[]
// CapacitySlice.measure: how many entries a slice has for a plan, from the plan's
// capacities (the 2.0 protocol.h, "The plan's cost"). A report naming a measure
// past these is one this build cannot cost: DeviceCapacity::planCost says so.
constexpr uint8_t ARENA_MEASURE_CHANNEL       = 0;  // channels
constexpr uint8_t ARENA_MEASURE_CHANNEL_END   = 1;  // channels + 1
constexpr uint8_t ARENA_MEASURE_CHANNEL_BIT   = 2;  // ceil(channels / 8)
constexpr uint8_t ARENA_MEASURE_MESSAGE       = 3;  // messages
constexpr uint8_t ARENA_MEASURE_MESSAGE_BIT   = 4;  // ceil(messages / 32)
constexpr uint8_t ARENA_MEASURE_MESSAGE_WORD  = 5;  // ceil(ceil(messages / 32) / 32)
constexpr uint8_t ARENA_MEASURE_CONDITION     = 6;  // conditions
constexpr uint8_t ARENA_MEASURE_COUNTER       = 7;  // counters
constexpr uint8_t ARENA_MEASURE_TIMER         = 8;  // timers
constexpr uint8_t ARENA_MEASURE_INTEGRATOR    = 9;  // integrators
constexpr uint8_t ARENA_MEASURE_STAGE_ROW_BIT = 10; // stages x max(1, ceil(R / 32)), R the
                                                    // largest of the stage tables' capacities
constexpr uint8_t ARENA_MEASURE_MSG_OPTION    = 11; // message options (store v26)
constexpr uint8_t ARENA_MEASURE_MATH          = 12; // maths rows (store v26)
constexpr uint8_t ARENA_MEASURE_PID           = 13; // PID controllers (store v26)
constexpr uint8_t ARENA_MEASURE_COUNT         = 14;
struct CapacityExtension {
    uint16_t size;                 // bytes of this block, this field included
    uint16_t retained_values;      // retained (Preserve) values the unit keeps,
                                   // counters and integrators together
    uint16_t retained_interval_ms; // how often they are written while they change
    uint16_t retained_flags;       // CAPACITY_RETAINED_*
    // The script cost model: the unit's tick budget, and what opcodes
    // 0..script_op_count-1 cost. The first 2.0 builds end the block before
    // these (size 8), and charge as the CAN Triple 1.x does.
    uint16_t script_budget;
    uint8_t  script_op_count;
    uint8_t  reserved;
    uint8_t  script_op_costs[CAPACITY_SCRIPT_OPS];
    // Transmit CRC8 beyond the single bytes every firmware takes. The builds
    // before it end the block at the script model (size 60), and offer none.
    uint16_t crc8_features;        // CAPACITY_CRC8_*
    // What the unit's CAN buses do beyond the CAN Triple 1.x's. A reserved 0
    // before it had a meaning, so the builds before it state none.
    uint16_t can_features;         // CAPACITY_CAN_*
    // Where names live: LABEL_STORE_BYTES when they are in the label store and
    // the message, signal and relay records are the 2.0 ones without them; 0,
    // or a block that ends before this, when the records carry them.
    uint8_t  label_bytes;
    uint8_t  label_flags;          // LABEL_FLAG_*: units and value names (step 3b)
    // What kind of build the report comes from: CAPACITY_BUILD_*. A reserved 0
    // before it had a meaning, so an earlier build states none.
    uint16_t build_flags;
    // The stored project: PROJECT_BYTES when the unit keeps one with its
    // configuration (CMD_WRITE_PROJECT); 0, or a block that ends before this,
    // when it keeps none.
    uint32_t project_bytes;
    // The plan (2.0 line, phase 4): what a Send may declare (CMD_STAGE_PLAN)
    // and what it costs, worked out by the rules in the 2.0 protocol.h ("The
    // plan's cost") from these alone. A block that ends before this takes no
    // plan: every Send is laid out with the capacities in the entries.
    uint16_t plan_flags;           // CAPACITY_PLAN_*
    uint16_t plan_header_bytes;    // a configuration's header, ahead of its tables
    uint32_t plan_flash_bytes;     // the most its header and tables may take
    uint32_t arena_bytes;          // the engine's RAM for slices and references, and
                                   // (CAPACITY_PLAN_TX_QUEUES) the transmit queues
    uint32_t label_region_bytes;   // the room for names
    uint16_t label_align;          // a kind's run of names starts on a multiple
    uint16_t ref_bytes;            // a dependency reference
    uint16_t ceiling[CAPACITY_MAX_TABLES]; // the most a plan may declare, table order
    uint8_t  slice_count;          // slice[] in use
    uint8_t  measure_count;        // the measures slice[] may name: 0 .. count-1
    uint8_t  stage_count;          // stage_table[] in use
    uint8_t  plan_reserved;
    uint8_t  stage_table[CAPACITY_MAX_STAGES]; // the dependency stages' tables
    CapacitySlice slice[CAPACITY_MAX_SLICES];  // the engine's RAM, in carving order
    // The transmit queues (phase 4, step 4c): with CAPACITY_PLAN_TX_QUEUES, what
    // each bus's queue takes at least and what a queued frame takes beside its
    // data (the 2.0 protocol.h, "The transmit queues"). A block that ends
    // before this keeps its queues outside the engine's RAM.
    uint16_t tx_queue_floor;
    uint8_t  tx_queue_entry_overhead;
    uint8_t  tx_queue_reserved;
    // The ceilings of the tables past the sixteenth (store v25: the lookup
    // tables' Defs, then their chunks), appended because ceiling[] above was
    // sized for sixteen and moving what follows it would misread every older
    // report. A block that ends before this has no such tables.
    uint16_t ceiling_more[CAPACITY_MORE_TABLES];
    // --- appended: the maths ops (firmware 2.0.12) ---
    // The maths ops the unit runs, 0 .. math_op_count - 1 (MathOp). A block that
    // ends before this runs 0 .. MATH_OP_WRAP.
    uint8_t math_op_count;
    uint8_t math_reserved;  // 0
    uint16_t math_reserved2; // 0
    // --- appended: the device script's frame buffers (firmware 2.0.12) ---
    // The newest bytecode version the unit runs (script_vm.h) and, from version
    // 2, what a script's links may take: how many, the frames a receive buffer
    // may hold, the bytes of them all, the frames a tick's sends may queue, and
    // what each frame opcode 0x40.. costs. A block that ends before this runs
    // version 1 alone, and is given no message sent by the script
    // (MSGTX_SCRIPT_ONLY).
    uint8_t  script_version;
    uint8_t  script_max_links;
    uint8_t  script_max_depth;
    uint8_t  script_max_sends;
    uint16_t script_frame_pool;
    uint8_t  script_frame_op_count;
    uint8_t  script_frames_reserved; // 0
    uint8_t  script_frame_op_costs[CAPACITY_SCRIPT_FRAME_OPS];
    // --- appended: store v26 (firmware 2.1.0) ---
    // The ceiling of the nineteenth table, the message options (ceiling[] and
    // ceiling_more[] hold the first eighteen's), and what the unit does beside
    // its configuration's tables: CAPACITY_DEVICE_*. A block that ends before
    // this has no nineteenth table and none of them.
    uint16_t ceiling_options;
    uint16_t device_features;
    // And the twentieth's, the PID controllers (the same firmware). A block
    // that ends before this has no twentieth table.
    uint16_t ceiling_pid;
    uint16_t pid_reserved; // 0
};
// CapacityExtension.device_features (firmware 2.1.0): the unit keeps an event
// log in its FRAM (CMD_READ_EVENT_LOG).
constexpr uint16_t CAPACITY_DEVICE_EVENT_LOG = 0x0001;

// THE EVENT LOG (the 2.0 line's protocol.h, "THE EVENT LOG"; firmware 2.1.0):
// what happened to the unit, kept in its FRAM, newest over oldest.
// CMD_READ_EVENT_LOG takes u16 first, u8 count (1..EVLOG_READ_MAX) and answers
// an EventLogHeader and up to `count` records from the first'th oldest held;
// CMD_CLEAR_EVENT_LOG (gated as a Send is) leaves one EVLOG_CLEARED record.
constexpr int EVLOG_READ_MAX = 32;
constexpr uint8_t EVLOG_START = 1;           // detail: RESET_REASON_*
constexpr uint8_t EVLOG_CLEARED = 2;         // detail: the firmware's version (evlogVersion)
constexpr uint8_t EVLOG_FIRMWARE = 3;        // a new firmware's first start: its version
constexpr uint8_t EVLOG_CONFIG_SAVED = 4;    // detail: the configuration's version, low 16 bits
constexpr uint8_t EVLOG_CONFIG_REFUSED = 5;  // detail: CONFIG_STATUS_*
constexpr uint8_t EVLOG_BUS_OFF = 6;         // bus; detail: times since its last such record
constexpr uint8_t EVLOG_ERROR_PASSIVE = 7;   // bus; detail: TEC << 8 | REC
constexpr uint8_t EVLOG_SUPPLY_LOW = 8;      // detail: the supply, 10 mV
constexpr uint8_t EVLOG_SUPPLY_RESTORED = 9; // detail: the lowest it went, 10 mV
constexpr uint8_t EVLOG_SCRIPT_FAULT = 10;   // detail: SCRIPT_FAULT_*
constexpr uint8_t EVLOG_ASLEEP = 11;
constexpr uint8_t EVLOG_AWAKE = 12;
constexpr uint8_t EVLOG_KIND_COUNT = 13;
// A version in a record's 16 bits: major.minor.patch, minor and patch up to 63.
constexpr uint16_t evlogVersion(int major, int minor, int patch)
{
    return uint16_t(((major & 0xF) << 12) | ((minor & 0x3F) << 6) | (patch & 0x3F));
}
#pragma pack(push, 1)
struct EventLogHeader {
    uint16_t held;     // records held
    uint16_t capacity; // records the log holds
    uint16_t first;    // the index of the first record that follows
    uint16_t boot;     // this start's number
    uint32_t time_s;   // seconds since this start, now
};
struct EventRecord {
    uint32_t seq;     // 1.. since the log was cleared
    uint32_t time_s;  // seconds since the start it happened in
    uint16_t boot;    // that start's number
    uint8_t kind;     // EVLOG_*; 0: lost to a power cut in its write
    uint8_t bus;      // 1..3 for a bus's event, 0 otherwise
    uint16_t detail;  // by kind
    uint16_t check;   // the unit's CRC; not read here
};
#pragma pack(pop)
static_assert(sizeof(EventLogHeader) == 12 && sizeof(EventRecord) == 16,
              "must match the 2.0 line's protocol.h");
// Kept without a write limit (FRAM): writing them often costs nothing.
constexpr uint16_t CAPACITY_RETAINED_NO_WEAR = 0x0001;
// Any channel can be kept across power cycles (SIG_BITS_RETAIN), not only the
// outputs of counters and integrators set to Preserve; retained_values counts
// them all together (the CAN Triple 2.0, phase 4).
constexpr uint16_t CAPACITY_RETAINED_CHANNELS = 0x0002;
// CapacityExtension.crc8_features
constexpr uint16_t CAPACITY_CRC8_WHOLE_ID = 0x0001;  // CRC8_ELEM_ID_ALL
constexpr uint16_t CAPACITY_CRC8_DATA_RUNS = 0x0002; // CRC8_ELEM_DATA_RUN
constexpr uint16_t CAPACITY_CRC8_LONG_RULES = 0x0004; // records of 8, rules of up to 70
// THE CHECKSUM RULE (store v26, firmware 2.1.0): CRCs of 16 bits, SUM and XOR
// of 4..16 bits at any start bit, nibbles, NEGATE, and the LENGTH and DATAID
// elements (Crc8Config's last six bytes).
constexpr uint16_t CAPACITY_CRC8_ALGORITHMS = 0x0008;
// CapacityExtension.can_features: CAN FD data phases of 4, 5 and 8 Mbit/s (an
// 80 MHz CAN clock and transmitter delay compensation). Without it a unit
// runs data phases to 2 Mbit/s.
constexpr uint16_t CAPACITY_CAN_FAST_DATA = 0x0001;
// And: each CAN FD transmit message says whether it switches the bit rate
// (MSGTX_NO_BRS). Without it, every FD frame does.
constexpr uint16_t CAPACITY_CAN_BRS_PER_MESSAGE = 0x0002;
// The unit makes UDS requests as a tester (DeviceTable::Uds, UdsConfig).
constexpr uint16_t CAPACITY_CAN_UDS_REQUESTS = 0x0004;
// Compound identifiers and masks of 32 bits, of every message: a CAN Triple
// 2.0 from 2.0.6 (store v24), whose signal record ends with the two upper
// halves (V2_SIGNAL_HIGH_BYTES). Without it a unit compares 2 bytes.
constexpr uint16_t CAPACITY_CAN_SELECTOR_32 = 0x0008;
// Of RECEIVED messages only, the mask's upper half in whole hex digits: a CAN
// Triple (1.x) from 1.0.16, whose record keeps them in its spare room
// (SIG_FLAG_RX_MUXHI_*). Its report is format 2 from then, an extension of
// the 2.0's block as far as can_features.
constexpr uint16_t CAPACITY_CAN_SELECTOR_32_RX = 0x0010;
// A CAN Triple 2.0 from firmware 2.1.0 (store v26), the gateway's functions:
// messages sent on a change, on an event and on receipt (MessageOptionConfig
// tx_mode); alive counters (MSGOPT_COUNTER); received identifiers taken under a
// mask (MSGOPT_ID_MASK); vehicle sleep (ControlCanPayload.idle_ms and the
// device channels DEVCH_ASLEEP and DEVCH_BUS_IDLE_BASE); and a frame of more
// than 8 bytes for a classic bus dropped and counted in Tx Dropped, where the
// peripheral would have sent its first eight.
constexpr uint16_t CAPACITY_CAN_TX_MODES       = 0x0020;
constexpr uint16_t CAPACITY_CAN_ALIVE_COUNTERS = 0x0040;
constexpr uint16_t CAPACITY_CAN_RX_ID_MASK     = 0x0080;
constexpr uint16_t CAPACITY_CAN_BUS_SLEEP      = 0x0100;
constexpr uint16_t CAPACITY_CAN_FD_CLASSIC_DROP = 0x0200;
// The unit answers diagnostic requests as an ECU (UDSFLAG_RESPONDER,
// MSGRX_DIAG_REQUEST, MSGTX_DIAG_RESPONSE).
constexpr uint16_t CAPACITY_CAN_DIAG_RESPONDER = 0x0400;
// A UDS request message's channels are packed over its request's bytes as it
// comes due (live data in a request: a value to write, a computed key).
constexpr uint16_t CAPACITY_CAN_UDS_REQUEST_CHANNELS = 0x0800;
// CapacityExtension.build_flags: a PRODUCTION build, which sets the chip's
// readout protection the first time it starts, licensed or not. Clear: a
// development build, which leaves it alone unless the unit is licensed.
constexpr uint16_t CAPACITY_BUILD_PRODUCTION = 0x0001;
// CapacityExtension.plan_flags: the unit lays a Send out with the plan it
// declares, and answers the plan's ask.
constexpr uint16_t CAPACITY_PLAN_STAGE = 0x0001;
// The transmit queues are in the engine's working memory (phase 4, step 4c):
// each bus's takes at least tx_queue_floor, beside the slices and the
// references, and what is left goes to them too (first a frame of each of a
// bus's transmit messages, then a third each); a plan is declared, and a SAVE
// checked, with the three floors (DeviceCapacity::arenaWithReferences).
constexpr uint16_t CAPACITY_PLAN_TX_QUEUES = 0x0002;
// The most one bus's queue takes: a ring's counts are 16-bit.
constexpr int TX_QUEUE_MAX_BYTES = 65532;
// CapacityExtension.label_flags (phase 4, step 3b): what the label store keeps
// beside the names, which a plan's names pay for too (DeviceCapacity::planCost).
constexpr uint8_t LABEL_FLAG_UNITS       = 0x01; // LABEL_KIND_UNIT: a unit for each channel
constexpr uint8_t LABEL_FLAG_VALUE_NAMES = 0x02; // LABEL_KIND_VALUE_NAME: as many as a plan
                                                 // declares; never without LABEL_FLAG_UNITS
constexpr uint8_t LABEL_FLAG_NOTES       = 0x04; // LABEL_KIND_NOTE: the configuration's notes;
                                                 // never without LABEL_FLAG_VALUE_NAMES

// The plan's ask answered (CMD_STAGE_PLAN with STAGE_PLAN_FORMAT_ASK). Mirrored
// for the tests' model units; the Manager itself never asks.
struct PlanCost {
    uint8_t  format;      // STAGE_PLAN_FORMAT_ASK
    uint8_t  verdict;     // what a Send declaring it would be answered: 0 (ACK),
                          // ERR_OUT_OF_BOUNDS or ERR_NO_ROOM
    uint8_t  short_of;    // PLAN_SHORT_*: the rooms it overruns
    uint8_t  reserved;
    uint32_t flash_bytes; // its header and tables; 0 when it is not well formed
    uint32_t arena_bytes; // its slices; the references come at the SAVE
    uint32_t label_bytes; // its names, with its units and value names
};

// CMD_GET_USAGE reply: this header, then table_count UsageEntry.
struct UsageReportHeader {
    uint8_t  format;        // USAGE_REPORT_FORMAT
    uint8_t  table_count;   // UsageEntry records that follow
    uint8_t  config_status; // CONFIG_STATUS_*
    uint8_t  flags;         // USAGE_*
    uint32_t flash_bytes;   // the running plan's header and tables
    uint32_t arena_bytes;   // its slices
    uint32_t ref_bytes;     // its references, as last counted; 0 with USAGE_REFS_OVERFLOW
    uint32_t label_bytes;   // its names' room; 0 when the unit keeps none
    uint16_t retained_used; // retained values held now
    uint16_t retained_room; // the most it holds
    uint32_t project_bytes; // the stored project, as far as it was written; 0: none
};
struct UsageEntry {
    uint16_t capacity;      // records the running plan has room for
    uint16_t used;          // records the running configuration has
};
// After the entries (step 3b): u8 kinds, u8 reserved, then a u16 of slots for
// each kind the unit has (LABEL_KIND_COUNT on the 2.0 firmware), of which the
// first `kinds` are the running configuration's, in LABEL_KIND_* order.
struct UsageLabels {
    uint8_t  kinds;    // LABEL_KINDS_NAMES .. LABEL_KIND_COUNT; 0: the unit keeps no names
    uint8_t  reserved;
    uint16_t kind_slots[LABEL_KIND_COUNT]; // the firmware's `slots`, a Qt keyword here
};
// After the label trailer (step 4c): each bus's transmit queue as the running
// configuration has it, and what its transmit messages would like of it (a
// frame each), CAN1..CAN3.
struct UsageQueues {
    uint32_t bytes[3];
    uint32_t need[3];
};
// A LABEL_KIND_VALUE_NAME slot (step 3b): the hosts' format, which the unit keeps
// as written and never reads.
struct ValueNameLabel {
    uint16_t signal;                 // the channel: its record's index, as its name's slot
    int32_t  value;                  // the value it names
    char     name[VALUE_NAME_BYTES]; // UTF-8, zero-padded; no terminator when all are used
};

// CMD_GET_HARDWARE reply. Parsed with >= on length: a later format may use the
// reserved bytes without moving anything here. See protocol/hardware.h.
struct HardwareReport {
    uint8_t  format;             // HARDWARE_REPORT_FORMAT; anything else = cannot read
    uint8_t  family;             // HW_FAMILY_* the running firmware was built for
    uint16_t product_id;         // FW_PRODUCT_* in the running image's header
    uint8_t  board_rev_major;    // 2 for board 2.00; 0 when not known
    uint8_t  board_rev_minor;
    uint8_t  board_rev_source;   // HW_REV_SOURCE_*
    uint8_t  package;            // the package code, PKG[4:0]
    uint16_t flash_kb;           // the flash-size register
    uint16_t dev_id;             // debug ID code
    uint16_t rev_id;             // silicon revision
    uint16_t reserved0;
    uint32_t features;           // HW_FEAT_*
    uint32_t qspi_bytes;
    uint32_t fram_bytes;
    uint16_t fw_major;           // the running image
    uint16_t fw_minor;
    uint16_t fw_patch;
    uint16_t store_version;
    uint32_t build_id;
    uint8_t  bootloader_version; // 0 = no bootloader
    uint8_t  reserved[7];
};

// The FLASH_STORE_VERSION this build of the configurator speaks. Must equal the
// firmware's; test_firmware_link asserts the two are the same, because it is the
// one place that sees both headers.
//
// It exists so a Send can say "this device's firmware is older than this app"
// instead of letting the device answer "invalid length". The record sizes ARE
// version-checked on the wire — the device tests length == 4 + count*item_size
// and NACKs cleanly, which is what stops a mismatched write being MISREAD — but
// a clean NACK is only half the job. ERR_INVALID_LEN reaching a user as "invalid
// length" tells them nothing about what to do, and the answer ("update the
// firmware") is not something they can guess from it. v20 grew
// CanMessageConfig 10 -> 14 and made that gap real.
//
// 2.3.0 retired the per-message key WITHOUT moving this. `key[4]` became
// `reserved[4]` in place, so the record is still 14 bytes and no stored offset
// moves — a 2.2.1 unit keeps its configuration across the firmware update, and
// this build talks to 2.2.1 and 2.3.0 devices identically. See flash_store.h.
//
// 7: the CAN diagnostic device channels. DeviceChannelsConfig went 2 -> 62
// bytes and it lives in the config HEADER, so every record offset after it
// shifts — the hazard the version field exists for, and unlike the 2.3.0 case
// above it is not avoidable by keeping a size. A unit updated to this firmware
// reads its stored configuration as absent and runs bus defaults until one is
// sent again; the Send/Get paths already say so.
//
// 8: the transmit-CRC8 table. Appended after the script chunks, which moves no
// existing table's offset — but FLASH_NUM_TABLES grows the header's per-table
// counts array, which moves the record area wholesale. Same consequence as 7.
//
// 9: the MCU health device channels. DEVCH_COUNT 31 -> 36 grows
// DeviceChannelsConfig 62 -> 72 bytes, and that struct sits in the config
// HEADER — the v7 hazard exactly: ten extra bytes shove every table offset
// along, so a v8 image would be misread wholesale and is refused by version
// instead. Same consequence as ever: one re-Send after the update.
//
// 10: MAX_CONDITIONS 100 -> 250. Conditions are the fourth table, so the 6,000
// extra bytes shift counters, timers, constants, relays, the lookup tables,
// integrators, the script region and the CRC8 rules all down — a v9 image would
// be misread record-for-record. Triggered transmit shipped in the same release
// and needed no bump of its own: it claimed three retired bytes inside
// CanMessageConfig in place, so the record is still 14 bytes and nothing moved
// on its account. Same consequence as ever: one re-Send after the update.
// 11: the condition record grew a second expression (35 -> 56 bytes) and
// ConditionTerm shrank 10 -> 8 to pay for it. Both store hazards at once —
// the record size changed AND every table after conditions shifted — so a
// v10 image would be misread twice over. v10 was built but never released.
//
// 19: the LAYOUT IDENTITY (firmware 1.0.11). The configuration header gained
// a CRC32 over the capacity report's entries, so a firmware refuses an image
// written by another VARIANT of the same version — the same fifteen tables
// laid out at different offsets — before reading a record. The field moved
// the header's CRC span, hence the bump. From here on two capacities with
// the same store version may still be different layouts: compare reports
// (DeviceCapacity::sameLayout), never versions alone, when asking whether a
// stored configuration survives an update.
//
// 20: the load device channels (firmware 1.0.13). DEVCH_COUNT 36 -> 41 grows
// DeviceChannelsConfig 72 -> 82 bytes in the configuration header. No table
// moves and the layout identity is unchanged, but the header's CRC span is not
// what it was, so a v19 image is refused by version rather than by a checksum
// that happens to fail. One re-Send after the update, which Update Firmware
// backs up for and offers to do.
constexpr uint16_t EXPECTED_STORE_VERSION = 20;
// The CAN Triple 2.0 line's (its own flash_store.h, which test_firmware_v2
// holds this against). The 2.0's store left the 1.x's behind at 21 (phase 4):
// the plan in the configuration's header, the twelve-bit message index, and
// the layout identity over the records' sizes alone. A Send asks which line
// the unit is (its hardware report) and expects that line's number.
// 22 since its CRC8 record holds 8 elements (long rules, above); 23 since its
// sixteenth table, the UDS requests; 24 since compound identifiers of 4 bytes;
// 25 since lookup tables of any shape, its seventeenth and eighteenth tables;
// 26 since firmware 2.1.0's gateway functions: the message options, its
// nineteenth table, the checksum rule's 32-byte CRC8 record and the bus setup's
// idle time.
constexpr uint16_t EXPECTED_STORE_VERSION_2 = 26;

#pragma pack(pop)

static_assert(sizeof(CanMessageConfig) == 32, "must match firmware");
static_assert(sizeof(CanSignalConfig) == 64, "must match firmware"); // 32+20+8+4

// --- packed-field accessors -------------------------------------------------
// These MIRROR the static inline versions in firmware/include/protocol.h. The
// bit layout is the wire format, so the two implementations must agree exactly;
// test_firmware_link includes both headers and cross-checks them.
constexpr uint16_t SIG_MSG_IDX_MASK   = 0x1FF; // 0..510; 511 == SIG_MSG_NONE
constexpr uint32_t SIG_START_BIT_MASK = 0x1FF; // 0..511 (64-byte FD frame)
constexpr uint32_t SIG_BITLEN_MASK    = 0x3F;  // stored as length-1, so 1..64
constexpr uint32_t SIG_VALTYPE_MASK   = 0x3F;  // SignalDataType 0x01..0x38
constexpr uint32_t SIG_DECIMALS_MASK  = 0xF;   // 0..8
constexpr uint32_t SIG_MUXOFF_MASK    = 0x3F;  // 0..63
// msg_and_flags bit 11: on TRANSMIT, send the low bit_length bits of the
// converted value rather than clamping it to what the field can hold. Clear
// is the old behaviour AND the default, which is why the bit means WRAP and
// not CLAMP — every record written before it existed has a zero there and
// keeps clamping exactly as it did. Receive ignores it. See the firmware's
// protocol.h for why wrapping skips the channel-range clamp as well.
constexpr uint16_t SIG_FLAG_TX_WRAP   = 0x0800;
// msg_and_flags bit 12: declares its compound identifier and packs nothing, so
// a transmit variant with no channels of its own still reaches the wire. The
// device infers a compound message's variants by walking its signals, so an
// identifier with nothing bound to it used to infer nothing and never went out.
// See the firmware's protocol.h.
constexpr uint16_t SIG_FLAG_SELECTOR_ONLY = 0x1000;
// bits bit 31 (the CAN Triple 2.0, phase 4): KEEP THIS CHANNEL'S VALUE ACROSS
// POWER CYCLES. The unit writes it to its FRAM while it changes and puts it
// back when it starts with the configuration that wrote it: a received channel
// reads it until its message arrives, a Set/Reset User Condition comes back
// latched as it was. A unit takes it when its report says so
// (CAPACITY_RETAINED_CHANNELS); the 1.x reads none of it. See the 2.0
// protocol.h's SIG_BITS_RETAIN.
constexpr uint32_t SIG_BITS_RETAIN = 0x80000000u;
// A CAN Triple (1.x) from 1.0.16: A RECEIVED COMPOUND IDENTIFIER OF 32 BITS,
// with no store change. The identifier's upper half rides in tx_source, which
// a received signal never reads; the mask's upper half is set in whole hex
// digits by four bits no 1.x record has used — the same bits the 2.0 uses for
// a message index's top bits (msg_and_flags 13..15) and for SIG_BITS_RETAIN
// (bits 31), so these are read of a 1.x record only. A set bit makes that
// digit of the mask F, a clear one 0. See the firmware's protocol.h.
constexpr uint16_t SIG_FLAG_RX_MUXHI_D4 = 0x2000;     // mask bits 16..19
constexpr uint16_t SIG_FLAG_RX_MUXHI_D5 = 0x4000;     // mask bits 20..23
constexpr uint16_t SIG_FLAG_RX_MUXHI_D6 = 0x8000;     // mask bits 24..27
constexpr uint32_t SIG_BITS_RX_MUXHI_D7 = 0x80000000u; // mask bits 28..31

inline uint16_t sigMsgIdx(const CanSignalConfig &s)
{
    const uint16_t v = uint16_t(s.msg_and_flags & SIG_MSG_IDX_MASK);
    return v == SIG_MSG_IDX_MASK ? SIG_MSG_NONE : v;
}
inline uint8_t sigByteOrder(const CanSignalConfig &s) { return uint8_t((s.msg_and_flags >> 9) & 1); }
inline uint8_t sigIsActive(const CanSignalConfig &s)  { return uint8_t((s.msg_and_flags >> 10) & 1); }
inline bool sigTxWrap(const CanSignalConfig &s) { return (s.msg_and_flags & SIG_FLAG_TX_WRAP) != 0; }
inline bool sigSelectorOnly(const CanSignalConfig &s)
{ return (s.msg_and_flags & SIG_FLAG_SELECTOR_ONLY) != 0; }
inline uint16_t sigStartBit(const CanSignalConfig &s) { return uint16_t(s.bits & SIG_START_BIT_MASK); }
inline uint8_t sigBitLength(const CanSignalConfig &s)
{ return uint8_t(((s.bits >> 9) & SIG_BITLEN_MASK) + 1); }
inline uint8_t sigValueType(const CanSignalConfig &s)
{ return uint8_t((s.bits >> 15) & SIG_VALTYPE_MASK); }
inline int8_t sigDecimalPlaces(const CanSignalConfig &s)
{ return int8_t((s.bits >> 21) & SIG_DECIMALS_MASK); }
inline uint8_t sigMuxByteOffset(const CanSignalConfig &s)
{ return uint8_t((s.bits >> 25) & SIG_MUXOFF_MASK); }
inline bool sigRetain(const CanSignalConfig &s) { return (s.bits & SIG_BITS_RETAIN) != 0; }
// A 1.x record's received identifier: its mask's upper half, from the four
// digit bits (SIG_FLAG_RX_MUXHI_*).
inline uint16_t sigRxMuxMaskHi(const CanSignalConfig &s)
{
    uint16_t m = 0;
    if (s.msg_and_flags & SIG_FLAG_RX_MUXHI_D4)
        m |= 0x000F;
    if (s.msg_and_flags & SIG_FLAG_RX_MUXHI_D5)
        m |= 0x00F0;
    if (s.msg_and_flags & SIG_FLAG_RX_MUXHI_D6)
        m |= 0x0F00;
    if (s.bits & SIG_BITS_RX_MUXHI_D7)
        m |= 0xF000;
    return m;
}
// Whether a mask's upper half is whole hex digits, each 0 or F: what a 1.x
// record can say.
inline bool muxMaskHiByDigits(uint16_t hi)
{
    for (int d = 0; d < 4; ++d) {
        const uint16_t n = uint16_t((hi >> (4 * d)) & 0xF);
        if (n != 0 && n != 0xF)
            return false;
    }
    return true;
}
// Writes a received identifier's upper halves into a 1.x record (and clears
// them for an identifier of 2 bytes): the mask's must be whole digits
// (muxMaskHiByDigits), any digit that is not reads as 0.
inline void sigSetRxMuxHigh(CanSignalConfig &s, uint16_t idHi, uint16_t maskHi)
{
    const auto digit = [maskHi](int d) { return ((maskHi >> (4 * d)) & 0xF) == 0xF; };
    s.msg_and_flags = uint16_t(s.msg_and_flags
                               & ~(SIG_FLAG_RX_MUXHI_D4 | SIG_FLAG_RX_MUXHI_D5 | SIG_FLAG_RX_MUXHI_D6));
    s.bits &= ~SIG_BITS_RX_MUXHI_D7;
    if (digit(0))
        s.msg_and_flags |= SIG_FLAG_RX_MUXHI_D4;
    if (digit(1))
        s.msg_and_flags |= SIG_FLAG_RX_MUXHI_D5;
    if (digit(2))
        s.msg_and_flags |= SIG_FLAG_RX_MUXHI_D6;
    if (digit(3))
        s.bits |= SIG_BITS_RX_MUXHI_D7;
    s.tx_source = maskHi ? idHi : 0;
}

inline void sigSetHeader(CanSignalConfig &s, uint16_t msgIdx, uint8_t byteOrder, uint8_t isActive)
{
    const uint16_t m = msgIdx == SIG_MSG_NONE ? SIG_MSG_IDX_MASK
                                              : uint16_t(msgIdx & SIG_MSG_IDX_MASK);
    // Preserves the rest of the word so sigSetTxWrap may be called on either
    // side of this — mirroring the firmware, where assigning the whole word
    // made the two setters order-dependent.
    s.msg_and_flags = uint16_t((s.msg_and_flags & uint16_t(~0x07FF)) | m
                               | uint16_t((byteOrder & 1) << 9) | uint16_t((isActive & 1) << 10));
}
inline void sigSetTxWrap(CanSignalConfig &s, bool wrap)
{
    s.msg_and_flags = uint16_t(wrap ? (s.msg_and_flags | SIG_FLAG_TX_WRAP)
                                    : (s.msg_and_flags & uint16_t(~SIG_FLAG_TX_WRAP)));
}
inline void sigSetSelectorOnly(CanSignalConfig &s, bool on)
{
    s.msg_and_flags = uint16_t(on ? (s.msg_and_flags | SIG_FLAG_SELECTOR_ONLY)
                                  : (s.msg_and_flags & uint16_t(~SIG_FLAG_SELECTOR_ONLY)));
}
inline void sigSetBits(CanSignalConfig &s, uint16_t startBit, uint8_t bitLength, uint8_t valueType,
                       int8_t decimals, uint8_t muxByteOffset)
{
    const uint32_t len = uint32_t((bitLength ? bitLength : 1) - 1) & SIG_BITLEN_MASK;
    const uint32_t dp = uint32_t(decimals < 0 ? 0 : decimals) & SIG_DECIMALS_MASK;
    // SIG_BITS_RETAIN is kept, as the 2.0's sig_set_bits keeps it, so the two
    // setters may be called in either order.
    s.bits = (s.bits & SIG_BITS_RETAIN) | (uint32_t(startBit) & SIG_START_BIT_MASK) | (len << 9)
             | ((uint32_t(valueType) & SIG_VALTYPE_MASK) << 15) | (dp << 21)
             | ((uint32_t(muxByteOffset) & SIG_MUXOFF_MASK) << 25);
}
inline void sigSetRetain(CanSignalConfig &s, bool retain)
{
    s.bits = retain ? (s.bits | SIG_BITS_RETAIN) : (s.bits & ~SIG_BITS_RETAIN);
}

// Single-field updates, for the paths that stamp a type onto an already-built
// virtual slot without disturbing the rest of the packed word.
inline void sigSetValueType(CanSignalConfig &s, uint8_t valueType)
{
    s.bits = (s.bits & ~(SIG_VALTYPE_MASK << 15))
             | ((uint32_t(valueType) & SIG_VALTYPE_MASK) << 15);
}
inline void sigSetBitLength(CanSignalConfig &s, uint8_t bitLength)
{
    const uint32_t len = uint32_t((bitLength ? bitLength : 1) - 1) & SIG_BITLEN_MASK;
    s.bits = (s.bits & ~(SIG_BITLEN_MASK << 9)) | (len << 9);
}
inline void sigSetDecimalPlaces(CanSignalConfig &s, int8_t decimals)
{
    const uint32_t dp = uint32_t(decimals < 0 ? 0 : decimals) & SIG_DECIMALS_MASK;
    s.bits = (s.bits & ~(SIG_DECIMALS_MASK << 21)) | (dp << 21);
}
inline void sigSetMsgIdx(CanSignalConfig &s, uint16_t msgIdx)
{
    const uint16_t m = msgIdx == SIG_MSG_NONE ? SIG_MSG_IDX_MASK
                                              : uint16_t(msgIdx & SIG_MSG_IDX_MASK);
    s.msg_and_flags = uint16_t((s.msg_and_flags & ~SIG_MSG_IDX_MASK) | m);
}

// THE CAN TRIPLE 2.0'S MESSAGE INDEX IS TWELVE BITS (phase 4, store v21): the
// nine above and three more at the top of msg_and_flags (bits 13..15, free on
// every unit before), so a configuration may have up to SIG_MSG_MAX messages.
// All twelve set is "no message". A unit reads twelve bits when it takes a plan
// (DeviceCapacity::wideMessageIndex); the 1.x, and every 2.0 before phase 4,
// read nine, where 0x1FF is "no message". A twelve-bit unit reads a nine-bit
// 0x1FF as message 511, past the end of every table of 511 messages or fewer,
// so a record written the narrow way is still bound to nothing there — but a
// Send writes each unit's own form (tablesForUnit). These mirror the 2.0
// protocol.h's sig_msg_idx and sig_set_header; test_firmware_v2 holds the two
// against each other.
constexpr uint16_t SIG_MSG_HI_SHIFT   = 13;     // where the index's top three bits sit
constexpr uint16_t SIG_MSG_HI_MASK    = 0xE000;
constexpr uint16_t SIG_MSG_IDX12_NONE = 0xFFF;  // all twelve: no message
constexpr uint16_t SIG_MSG_MAX        = 4094;   // the most messages a configuration can have
constexpr int kSigMsgLowBits          = 9;      // the index's bits at the bottom of the word

inline uint16_t sigMsgIdx(const CanSignalConfig &s, bool wide)
{
    if (!wide)
        return sigMsgIdx(s);
    const uint16_t v = uint16_t((s.msg_and_flags & SIG_MSG_IDX_MASK)
                                | ((s.msg_and_flags & SIG_MSG_HI_MASK)
                                   >> (SIG_MSG_HI_SHIFT - kSigMsgLowBits)));
    return v == SIG_MSG_IDX12_NONE ? SIG_MSG_NONE : v;
}
// The index in a unit's form: twelve bits, or nine with the top three clear.
// Past SIG_MSG_MAX is no message, as on the unit, rather than a wrap onto a low
// index.
inline void sigSetMsgIdx(CanSignalConfig &s, uint16_t msgIdx, bool wide)
{
    if (!wide) {
        s.msg_and_flags = uint16_t(s.msg_and_flags & ~SIG_MSG_HI_MASK);
        sigSetMsgIdx(s, msgIdx);
        return;
    }
    const uint16_t m = (msgIdx == SIG_MSG_NONE || msgIdx > SIG_MSG_MAX) ? SIG_MSG_IDX12_NONE
                                                                         : msgIdx;
    s.msg_and_flags = uint16_t((s.msg_and_flags & uint16_t(~(SIG_MSG_IDX_MASK | SIG_MSG_HI_MASK)))
                               | (m & SIG_MSG_IDX_MASK)
                               | uint16_t((m >> kSigMsgLowBits) << SIG_MSG_HI_SHIFT));
}
inline void sigSetHeader(CanSignalConfig &s, uint16_t msgIdx, uint8_t byteOrder, uint8_t isActive,
                         bool wide)
{
    sigSetHeader(s, SIG_MSG_NONE, byteOrder, isActive);
    sigSetMsgIdx(s, msgIdx, wide);
}

static_assert(sizeof(PlanCost) == 16, "must match firmware (2.0 line)");
static_assert(sizeof(UsageReportHeader) == 28, "must match firmware (2.0 line)");
static_assert(sizeof(UsageEntry) == 4, "must match firmware (2.0 line)");
static_assert(sizeof(UsageLabels) == 14, "must match firmware (2.0 line)");
static_assert(sizeof(UsageQueues) == 24, "must match firmware (2.0 line)");
static_assert(sizeof(ValueNameLabel) == LABEL_STORE_BYTES, "a value name is one slot");
static_assert(sizeof(MathConfig) == 24, "must match firmware");
static_assert(sizeof(ConditionTerm) == 8, "must match firmware");
static_assert(sizeof(ConditionConfig) == 62, "must match firmware");
static_assert(sizeof(DeviceStatus) == 39, "must match firmware");
static_assert(sizeof(OverridePayload) == 7, "must match firmware");
static_assert(sizeof(InjectCanPayload) == 71, "must match firmware");
static_assert(sizeof(MonitorStreamPayload) == 76, "must match firmware");
// The wire length is built from this, so it has to BE the offset of data[]
// rather than agree with it by inspection: a field added ahead of data[] without
// moving this would truncate every payload by the size of the new field, and the
// result would still parse.
static_assert(offsetof(MonitorStreamPayload, data) == MONITOR_HEADER_BYTES,
              "MONITOR_HEADER_BYTES must equal offsetof(MonitorStreamPayload, data)");
static_assert(sizeof(SignalValueEntry) == 6, "must match firmware");
static_assert(sizeof(CounterConfig) == 32, "must match firmware");
static_assert(sizeof(DeviceChannelsConfig) == 82, "must match firmware"); // 41 * 2
static_assert(sizeof(DeviceChannelsExtConfig) == 24, "must match firmware"); // 12 * 2 (2.1.0)
static_assert(DEVCH_ONTIME == 0, "Device OnTime must stay at offset 0 — see above");
static_assert(sizeof(TimerConfig) == 32, "must match firmware");
static_assert(sizeof(ConstantConfig) == 7, "must match firmware");
static_assert(sizeof(RelayConfig) == 29, "must match firmware");
// The CAN Triple 2.0's records, where its names are in the label store: each is
// the 1.x record above with its label cut out, and these say where the bytes
// that remain sit in the 1.x struct. The message and relay labels are their
// records' LAST field and the signal label its FIRST, which is what makes each
// 2.0 record one contiguous run of the 1.x one.
constexpr int V2_MESSAGE_AT = 0, V2_MESSAGE_BYTES = 14;
constexpr int V2_SIGNAL_AT = 32, V2_SIGNAL_BYTES = 32;
// And from store v24 (CAPACITY_CAN_SELECTOR_32) the signal record goes on with
// its compound identifier's and mask's upper halves, u16 each, which ours does
// not have room for: DeviceTables::signalMuxHigh keeps them beside it.
constexpr int V2_SIGNAL_HIGH_BYTES = 4;
constexpr int V2_RELAY_AT = 0, V2_RELAY_BYTES = 11;
static_assert(offsetof(CanMessageConfig, label) == V2_MESSAGE_AT + V2_MESSAGE_BYTES,
              "the 2.0 message record is the 1.x one up to its label");
static_assert(offsetof(CanSignalConfig, label) == 0 && offsetof(CanSignalConfig, factor) == V2_SIGNAL_AT
                  && V2_SIGNAL_AT + V2_SIGNAL_BYTES == int(sizeof(CanSignalConfig)),
              "the 2.0 signal record is the 1.x one after its label");
static_assert(offsetof(RelayConfig, label) == V2_RELAY_AT + V2_RELAY_BYTES,
              "the 2.0 relay record is the 1.x one up to its label");
// The CAN Triple 2.0's CRC8 record from its store v22, 26 bytes: the 1.x
// record's fields and its first 8 element types, then its first 8 element
// values — two runs of the 1.x struct, where the label-store records are one.
constexpr int V2_CRC8_AT = 0, V2_CRC8_BYTES = 18;
constexpr int V2_CRC8_VALUES_AT = 25, V2_CRC8_VALUES_BYTES = 8;
static_assert(offsetof(Crc8Config, elem_type) + CRC8_V2_RECORD_ELEMENTS == V2_CRC8_AT + V2_CRC8_BYTES
                  && offsetof(Crc8Config, elem_value) == V2_CRC8_VALUES_AT
                  && V2_CRC8_VALUES_BYTES == CRC8_V2_RECORD_ELEMENTS,
              "the 2.0 CRC8 record is the 1.x one's fields, 8 types and 8 values");
// And from its store v26, 32 bytes: those two runs, then the checksum rule's six
// bytes, which ours keeps after the 1.x record.
constexpr int V2_CRC8_RULE_AT = CRC8_1X_RECORD_BYTES, V2_CRC8_RULE_BYTES = 6;
static_assert(offsetof(Crc8Config, algo_width) == V2_CRC8_RULE_AT
                  && offsetof(Crc8Config, start_bit) + 2 == V2_CRC8_RULE_AT + V2_CRC8_RULE_BYTES
                  && V2_CRC8_RULE_AT + V2_CRC8_RULE_BYTES == int(sizeof(Crc8Config)),
              "the checksum rule's six bytes follow the 1.x record");
constexpr int V2_CRC8_V26_BYTES = V2_CRC8_BYTES + V2_CRC8_VALUES_BYTES + V2_CRC8_RULE_BYTES; // 32
static_assert(sizeof(Table2x16Def) == 70, "must match firmware");
static_assert(sizeof(Table2x16Out) == 64, "must match firmware");
// 6 indices + 3 counts + 8*4 X sites + 8*4 Y sites = 73 (padded slot 80), and
// 8*4 = 32 (padded slot 32 — the contiguity the row split exists for).
static_assert(sizeof(Table8x8Def) == 73, "must match firmware");
static_assert(sizeof(Table8x8GridRow) == 32, "must match firmware Table8x8Row");
static_assert(sizeof(IntegratorConfig) == 30, "must match firmware");
static_assert(sizeof(Crc8Config) == 46 && CRC8_1X_RECORD_BYTES == 40,
              "must match firmware: the 1.x record, then the 2.0's six bytes of store v26");
static_assert(sizeof(UdsConfig) == 82, "must match firmware (2.0 line, store v23)");
static_assert(sizeof(MessageOptionConfig) == 24, "must match firmware (2.0 line, store v26)");
static_assert(sizeof(PidConfig) == 64 && offsetof(PidConfig, setpoint) == 20
                  && offsetof(PidConfig, flags) == 60,
              "must match firmware (2.0 line, store v26)");
static_assert(sizeof(TableDef) == 24, "must match firmware (2.0 line, store v25)");
static_assert(sizeof(TableChunk) == TABLE_CHUNK_BYTES && TABLE_CHUNK_BYTES == 32,
              "must match firmware (2.0 line, store v25)");
static_assert(sizeof(ControlCanPayload) == 13
                  && offsetof(ControlCanPayload, idle_ms) == CONTROL_CAN_V1_BYTES,
              "must match firmware: the 11 bytes every unit takes, then the 2.0's idle time");
static_assert(sizeof(FwUpdateBeginPayload) == 16, "must match firmware");
static_assert(sizeof(FwUpdateStatus) == 32, "must match firmware");
static_assert(sizeof(FwUpdateStatus2) == 20, "must match the 2.0 firmware");
static_assert(sizeof(ScriptChunk) == 64, "must match firmware");
static_assert(sizeof(ScriptStatus) == 29, "must match firmware");
static_assert(sizeof(CapacityReportHeader) == 4, "must match firmware");
static_assert(sizeof(CapacityEntry) == 4, "must match firmware");
static_assert(sizeof(CapacitySlice) == 4, "must match the 2.0 firmware");
static_assert(sizeof(CapacityExtension) == 340, "must match the 2.0 firmware (2.1.0; 332 on 2.0.12)");
static_assert(sizeof(HardwareReport) == 48, "must match firmware");

// Host->device wire frame limit. This was 127 for years because the firmware's
// v1 UART RX DMA mangled bursts of 128 bytes or more (FIRMWARE-NOTES.md #5).
// That bug is FIXED, and the 127 outlived it — every Send was paying four times
// the round trips for a hardware defect that no longer existed. Raising it is
// not a one-line change though, and #5 is the authority on what moves with it:
// the firmware's rxBuffer goes 256 -> 1024 in main.c (a frame bigger than that
// buffer can be lapped before the callback copies it out; 1024 is >= 2 frames of
// slack, 512 would be exactly one and is not enough), while MAX_RAW_PACKET, the
// decode/accumulate buffers and the 2 KB serial ring were already 2048 and need
// nothing. 512 rather than 2048 here because the win is nearly all in the first
// step — 7 signals per frame instead of 2 — and a smaller ceiling keeps a single
// corrupted frame cheap to retransmit.
constexpr int MAX_TX_WIRE_BYTES = 512;
// 512 wire - 2 delimiters - COBS overhead (1 code byte + 1 per 254 raw bytes)
// - 4 header - 2 CRC  =>  payload cap used for chunking. 496 keeps the encoded
// worst case at 506, which is what the assertion below actually proves:
constexpr int MAX_TX_PAYLOAD = 496;

// Prove the cap actually holds, at compile time, rather than trusting the
// arithmetic in the comment above. A frame is:
//     1 delimiter + COBS(4 header + payload + 2 CRC) + 1 delimiter
// and COBS adds at most one code byte per block plus one per 254 bytes. Every
// WRITE_CHUNK_* below is sized against MAX_TX_PAYLOAD, so this one assertion
// covers all of them — and it fires at build time if someone raises the cap
// without re-checking, which is the only moment the mistake is cheap. Getting
// this wrong does not look like a size error at run time: the firmware's RX DMA
// mangles the burst and the device answers ERR_INVALID_CRC.
constexpr int kMaxRawFrameBytes = 4 + MAX_TX_PAYLOAD + 2;
constexpr int kMaxCobsFrameBytes =
    kMaxRawFrameBytes + 1 + kMaxRawFrameBytes / 254 + 2 /* both delimiters */;
static_assert(kMaxCobsFrameBytes <= MAX_TX_WIRE_BYTES,
              "a full-size frame would exceed the firmware's safe RX burst");

// Write chunk sizes (items per WRITE_* command): the largest n satisfying
// 4 + n*item_size <= MAX_TX_PAYLOAD, the 4 being the start/count prefix. Every
// one of these was recomputed when the cap went 112 -> 496; the "next n would
// be" figure is written out so the next record-size change can be checked
// against it without redoing the division.
constexpr int WRITE_CHUNK_MESSAGES   = 15; // 4 + 15*32 = 484 (16 -> 516 > 496).
                                           // Was 35 at 14 bytes and 49 at 10; store
                                           // v18 added the 18-byte label. A stale
                                           // value here is not a size error at run
                                           // time - it overruns the frame buffer.
constexpr int WRITE_CHUNK_SIGNALS    = 7;  // 4 + 7*64  = 452 (64 B signal; 8 -> 516).
                                           // 2/frame at the old 112-byte cap, so a
                                           // full-table Send is 3.5x fewer round trips
constexpr int WRITE_CHUNK_MATH       = 20; // 4 + 20*24 = 484 (21 -> 508)
// 14 -> 8 with the record's growth to 56 bytes: 4 + 8*56 = 452, where 9 would
// be 508 and overrun MAX_TX_PAYLOAD. Not a free choice, and the device would
// NACK ERR_INVALID_LEN rather than misread it — but a Send that cannot deliver
// a condition table is not a failure mode worth discovering in the field.
constexpr int WRITE_CHUNK_CONDITIONS = 7;  // 4 + 7*62 = 438 (8 -> 500), store v14
constexpr int WRITE_CHUNK_COUNTERS   = 15; // 4 + 15*32 = 484 (16 -> 516), store v15
constexpr int WRITE_CHUNK_TIMERS     = 15; // 4 + 15*32 = 484 (16 -> 516), store v12
constexpr int WRITE_CHUNK_CONSTANTS  = 70; // 4 + 70*7  = 494 (71 -> 501)
constexpr int WRITE_CHUNK_RELAYS     = 16; // 4 + 16*29 = 468 (17 -> 497 > 496).
                                           // Was 44 at 11 bytes; store v18's label.
constexpr int WRITE_CHUNK_TABLES_2X16_DEF = 7; // 4 + 7*70 = 494 (8 -> 564)
constexpr int WRITE_CHUNK_TABLES_2X16_OUT = 7; // 4 + 7*64 = 452 (8 -> 516)
constexpr int WRITE_CHUNK_TABLES_8X8_DEF  = 6; // 4 + 6*73 = 442 (7 -> 515)
constexpr int WRITE_CHUNK_TABLES_8X8_ROW  = 15; // 4 + 15*32 = 484 (16 -> 516).
                                           // Rows are NOT grouped by table: the
                                           // range is flat 0..63 and a chunk may
                                           // straddle two tables, which is fine
                                           // because a table only goes live when
                                           // its Def lands and that is sent last
constexpr int WRITE_CHUNK_INTEGRATORS = 16; // 4 + 16*30 = 484 (17 -> 514)
constexpr int WRITE_CHUNK_SCRIPT      = 7;  // 4 + 7*64  = 452 (8 -> 516)

// Read chunk sizes (items per READ_* request) bounded by the firmware's
// ~2030-byte response cap (FIRMWARE-NOTES: TX COBS buffer overflow margin).
// MAX_RESPONSE_PAYLOAD did NOT move with the host->device cap — the device's TX
// path was never the constrained one — so these are 4 + n*item_size <= 2030,
// further capped by the table's own capacity where a whole table fits in one
// request.
constexpr int READ_CHUNK_MESSAGES   = 50;  // 4 + 50*32 = 1604; the cap allows 63,
                                           // 50 splits MAX_MESSAGES exactly 10 ways.
                                           // Was 125 at 14 bytes and 200 at 10;
                                           // store v18 added the label.
constexpr int READ_CHUNK_SIGNALS    = 31;  // 4 + 31*64  = 1988 (64 B signal;
                                           // 32 -> 2052 > 2030)
constexpr int READ_CHUNK_MATH       = 84;  // 4 + 84*24  = 2020 (24 B with operand C)
// 50 -> 36 for the same reason: 4 + 36*56 = 2020 against the device's
// MAX_RESPONSE_PAYLOAD of 2030, where 37 would be 2076 and be refused.
constexpr int READ_CHUNK_CONDITIONS = 32;  // 4 + 32*62 = 1988 (33 -> 2050), store v14
constexpr int READ_CHUNK_COUNTERS   = 50;  // 4 + 50*32  = 1604 (the whole table)
constexpr int READ_CHUNK_TIMERS     = 50;  // 4 + 50*32  = 1604 (the whole table now
                                           // that MAX_TIMERS is 50)
constexpr int READ_CHUNK_CONSTANTS  = 100; // 4 + 100*7  = 704 (the whole table)
constexpr int READ_CHUNK_RELAYS     = 32;  // 4 + 32*29  = 932 (still the whole
                                           // table at store v18's 29 bytes)
constexpr int READ_CHUNK_TABLES_2X16_DEF = 8; // 4 + 8*70 = 564
constexpr int READ_CHUNK_TABLES_2X16_OUT = 8; // 4 + 8*64 = 516
constexpr int READ_CHUNK_TABLES_8X8_DEF  = 8; // 4 + 8*73 = 588 (the whole table)
constexpr int READ_CHUNK_TABLES_8X8_ROW  = 32; // 4 + 32*32 = 1028. All 64 rows would
                                           // be 2052 > 2030, so this is two even
                                           // halves rather than the arithmetic
                                           // maximum of 63 plus a stray 1
constexpr int READ_CHUNK_INTEGRATORS = 8;     // 4 + 8*30 = 244
constexpr int READ_CHUNK_SCRIPT      = 31;    // 4 + 31*64 = 1988 (32 -> 2052 > 2030)

} // namespace ct
