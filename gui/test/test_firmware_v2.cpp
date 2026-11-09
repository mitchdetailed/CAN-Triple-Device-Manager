// The Device Manager against the CAN Triple 2.0 firmware line's update scheme.
//
// The Manager compiles the 1.x firmware tree (its image validator, its wire
// structs), and the 2.0 line changed what an update is: the image goes into a
// copy the unit keeps, starts on trial, and is confirmed or rolled back. So the
// items the Manager mirrors of the 2.0 line are held here against that line's
// own headers, through v2_wire_values.c, which can see them:
//   - CMD_FW_CONFIRM, the trial state, the three new results, the copies and
//     FwUpdateStatus2, byte for byte;
//   - the 2.0's image limit, bootloader version and oldest acceptable image,
//     as FirmwareImage applies them;
//   - the packed versions the status carries, decoded as the firmware packs.
// Then what the Manager does with them: the 52-byte status read, the confirm
// (tolerated by 1.x firmware), and which 2.0 files it takes.
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtEndian>

#include <cstddef>
#include <cstdio>
#include <cstring>

#include "fake_device_link.h"
#include "../src/protocol/capacity.h"
#include "../src/protocol/device_link.h"
#include "../src/protocol/firmware_image.h"
#include "../src/protocol/firmware_update.h"
#include "../src/protocol/wire_structs.h"
#include "../src/scripting/script_simulator.h"
#include "script_vm.h"

extern "C" {
extern const unsigned v2_cmd_fw_confirm;
extern const unsigned v2_cmd_fw_update_status;
extern const unsigned v2_err_invalid_cmd;
extern const unsigned v2_state[3];
extern const unsigned v2_result[14];
extern const unsigned v2_slot[4];
extern const unsigned v2_slot_count;
extern const unsigned v2_status_size;
extern const unsigned v2_status2_size;
extern const unsigned v2_status2_offsets[6];
extern const unsigned v2_app_max_size;
extern const unsigned v2_bootloader_version;
extern const unsigned v2_oldest_image_bootloader;
extern const unsigned v2_product;
extern const unsigned v2_hw_rev_source_record;
unsigned v2_version_pack(unsigned major, unsigned minor, unsigned patch);
extern const unsigned char *const v2_capacity_report;
extern const unsigned v2_capacity_report_size;
extern const unsigned v2_capacity_format;
extern const unsigned v2_num_tables;
extern const unsigned v2_capacity_ext_size;
extern const unsigned v2_capacity_ext_offsets[9];
extern const unsigned v2_capacity_plan_offsets[13];
extern const unsigned v2_capacity_plan_sizes[5];
extern const unsigned v2_can_fast_data;
extern const unsigned v2_can_brs_per_message;
extern const unsigned v2_msgtx_no_brs;
extern const unsigned v2_uds[9];
extern const unsigned v2_label_cmds[2];
extern const unsigned v2_label_kinds[3];
extern const unsigned v2_label_kinds_3b[5];
extern const unsigned v2_label_flags[3];
extern const unsigned v2_label_notes[3];
extern const unsigned v2_value_name_layout[4];
extern const unsigned v2_usage_labels[3];
extern const unsigned v2_capacity_queue_at[2];
extern const unsigned v2_tx_queue[4];
extern const unsigned v2_usage_queues[3];
extern const unsigned v2_capacity_label_flags_at;
extern const unsigned v2_label_bytes;
extern const unsigned v2_capacity_label_at;
extern const unsigned v2_record_sizes[3];
extern const unsigned v2_selector32[5];
extern const unsigned v2_message_offsets[9];
extern const unsigned v2_signal_offsets[10];
extern const unsigned v2_relay_offsets[5];
extern const unsigned v2_settings_cmds[2];
extern const unsigned v2_settings_format;
extern const unsigned v2_led_brightness_range[2];
extern const unsigned v2_settings_size;
extern const unsigned v2_settings_offsets[3];
extern const unsigned v2_usb_mode_cmds[2];
extern const unsigned v2_usb_modes[2];
extern const unsigned v2_usb_mode_fell_back;
extern const unsigned v2_usb_req[2];
extern const unsigned v2_usb_mode_size;
extern const unsigned v2_usb_mode_offsets[3];
extern const unsigned v2_crc8_features;
extern const unsigned v2_crc8_whole_id;
extern const unsigned v2_crc8_data_runs;
extern const unsigned v2_crc8_elem[4];
extern const unsigned v2_crc8_run[3];
extern const unsigned v2_crc8_idall[2];
extern const unsigned v2_crc8_first_of_0x7f;
extern const unsigned v2_crc8_long_rules;
extern const unsigned v2_crc8_record_elements;
extern const unsigned v2_crc8_max_rule_elements;
extern const unsigned v2_crc8_continuation;
extern const unsigned v2_max_crc8;
extern const unsigned v2_crc8_record_size;
extern const unsigned v2_script_budget;
extern const unsigned v2_script_op_count;
extern const unsigned char *const v2_script_costs;
extern const unsigned v2_script_version;
extern const unsigned v2_script_frame_first;
extern const unsigned v2_script_frame_op_count;
extern const unsigned char *const v2_script_frame_costs;
extern const unsigned v2_script_frame_limits[4];
extern const unsigned v2_retained_no_wear;
extern const unsigned v2_retained_max;
extern const unsigned v2_retained_interval_ms;
extern const unsigned v2_max_counters;
extern const unsigned v2_max_integrators;
extern const unsigned v2_project_cmds[2];
extern const unsigned v2_project_bytes;
extern const unsigned v2_project_read_max;
extern const unsigned v2_capacity_project_at;
extern const unsigned v2_capacity_build_production;
extern const unsigned v2_capacity_build_at;
extern const unsigned v2_store_version;
extern const unsigned v2_plan_cmds[5];
extern const unsigned v2_plan_codes[2];
extern const unsigned v2_plan_short[3];
extern const unsigned v2_usage_flags[3];
extern const unsigned v2_plan_cost_size;
extern const unsigned v2_plan_cost_offsets[7];
extern const unsigned v2_usage_header_size;
extern const unsigned v2_usage_header_offsets[11];
extern const unsigned v2_usage_entry_size;
extern const unsigned v2_usage_entry_offsets[2];
extern const unsigned v2_measures[12];
extern const unsigned v2_sig_msg[4];
unsigned v2_sig_set_header(unsigned msg_and_flags, unsigned msg_idx, unsigned byte_order,
                           unsigned is_active);
unsigned v2_sig_msg_idx(unsigned msg_and_flags);
extern const unsigned v2_retain_bits[2];
unsigned v2_sig_set_bits_on(unsigned bits);
extern const unsigned v2_lookup_cmds[4];
extern const unsigned v2_lookup_tables[5];
extern const unsigned v2_lookup_limits[4];
extern const unsigned v2_lookup_types[8];
extern const unsigned v2_lookup_flags[6];
extern const unsigned v2_table_def_size;
extern const unsigned v2_table_def_offsets[18];
extern const unsigned v2_table_chunk_size;
extern const unsigned v2_capacity_more_at;
extern const unsigned v2_lookup_ceilings[2];
extern const unsigned v2_capacity_math_at;
extern const unsigned v2_math_ops[3];
extern const unsigned v2_msgopt_cmds[2];
extern const unsigned v2_msgopt_table[3];
extern const unsigned v2_msgopt_flags[6];
extern const unsigned v2_txmodes[4];
extern const unsigned v2_msgopt_size;
extern const unsigned v2_msgopt_offsets[14];
extern const unsigned v2_chk[7];
extern const unsigned v2_chk_elems[4];
extern const unsigned v2_crc8_rule_offsets[5];
unsigned v2_chk_algo_width(unsigned algo, unsigned bits);
unsigned v2_chk_width(unsigned algo_width);
extern const unsigned v2_control_can[2];
extern const unsigned v2_sleep_devch[5];
extern const unsigned v2_pid_cmds[2];
extern const unsigned v2_pid_table[3];
extern const unsigned v2_pid_flags[2];
extern const unsigned v2_pid_size;
extern const unsigned v2_pid_offsets[21];
extern const unsigned v2_pid_report[4];
extern const unsigned v2_script_table[3];
extern const unsigned v2_gateway_can[5];
extern const unsigned v2_crc8_algorithms;
extern const unsigned v2_device_event_log;
extern const unsigned v2_capacity_gateway_at[2];
extern const unsigned v2_gateway_measures[3];
extern const unsigned v2_memory_ops[5];
extern const unsigned v2_diag[4];
extern const unsigned v2_diag_functional_at;
extern const unsigned v2_diag_pending_at;
extern const unsigned v2_uds_request_channels;
extern const unsigned v2_evlog_cmds[3];
extern const unsigned v2_evlog_kinds[13];
unsigned v2_evlog_version(unsigned major, unsigned minor, unsigned patch);
extern const unsigned v2_evlog_header[6];
extern const unsigned v2_evlog_record[8];
unsigned v2_table_layout(const void *def, unsigned *x_off, unsigned *y_off, unsigned *z_off,
                         unsigned *value_off);
}

namespace {

int fails = 0;

#define CHECK(cond, what)                                                        \
    do {                                                                         \
        if (cond) {                                                              \
            std::printf("  PASS  %s\n", what);                                   \
        } else {                                                                 \
            std::printf("  FAIL  %s  (%s:%d)\n", what, __FILE__, __LINE__);      \
            ++fails;                                                             \
        }                                                                        \
    } while (0)

// What a CAN Triple 2.0 answers to STATUS: the 1.x fields, then its copies.
QByteArray v2Status(quint8 state, quint8 lastResult, const ct::FwUpdateStatus2 &copies)
{
    ct::FwUpdateStatus s{};
    s.bootloader_version = 3;
    s.state = state;
    s.last_result = lastResult;
    s.running_major = 2;
    s.running_store_version = 20;
    s.staging_capacity = 224u * 1024u;
    QByteArray out(reinterpret_cast<const char *>(&s), int(sizeof(s)));
    out.append(reinterpret_cast<const char *>(&copies), int(sizeof(copies)));
    return out;
}

// A .ctf for `product` asking for bootloader `minBootloader`, of `size` bytes:
// the header and the CRC the bootloader checks, over recognisable filler.
QString writeImage(const QTemporaryDir &dir, const QString &name, quint16 product,
                   quint16 minBootloader, quint32 size = 8192)
{
    QByteArray img(int(size), char(0));
    for (int i = 0; i < img.size(); ++i)
        img[i] = char((i * 7 + 11) & 0xFF);
    FwImageHeader hdr{};
    hdr.magic = FW_IMAGE_MAGIC;
    hdr.header_version = FW_IMAGE_HDR_VERSION;
    hdr.product_id = product;
    hdr.image_size = size;
    hdr.fw_version_major = 2;
    hdr.fw_version_minor = 0;
    hdr.fw_version_patch = 1;
    hdr.flash_store_version = 20;
    hdr.min_bootloader_version = minBootloader;
    std::memcpy(img.data() + FW_IMAGE_HEADER_OFFSET, &hdr, sizeof(hdr));
    quint32 crc = fw_crc32_update(FW_CRC32_INIT, img.constData(), FW_IMAGE_CRC_OFFSET);
    crc = fw_crc32_update(crc, img.constData() + FW_IMAGE_CRC_OFFSET + 4,
                          size - FW_IMAGE_CRC_OFFSET - 4);
    crc = fw_crc32_final(crc);
    std::memcpy(img.data() + FW_IMAGE_CRC_OFFSET, &crc, sizeof(crc));
    const QString path = QDir(dir.path()).filePath(name);
    QFile f(path);
    if (f.open(QIODevice::WriteOnly))
        f.write(img);
    return path;
}

void testMirror()
{
    std::printf("the Manager's copies of the 2.0 update items match the 2.0 headers\n");
    CHECK(ct::CMD_FW_CONFIRM == v2_cmd_fw_confirm, "CMD_FW_CONFIRM");
    CHECK(ct::CMD_FW_UPDATE_STATUS == v2_cmd_fw_update_status, "CMD_FW_UPDATE_STATUS");
    CHECK(ct::ERR_INVALID_CMD == v2_err_invalid_cmd, "ERR_INVALID_CMD");

    CHECK(ct::FW_STATE_IDLE == v2_state[0] && ct::FW_STATE_PENDING == v2_state[1]
              && ct::FW_STATE_TRIAL == v2_state[2],
          "FW_STATE_IDLE, PENDING, TRIAL");
    const unsigned mine[14] = {
        ct::FW_RESULT_NONE,          ct::FW_RESULT_OK,           ct::FW_RESULT_BAD_MAGIC,
        ct::FW_RESULT_WRONG_PRODUCT, ct::FW_RESULT_BAD_SIZE,     ct::FW_RESULT_BAD_CRC,
        ct::FW_RESULT_BL_TOO_OLD,    ct::FW_RESULT_ERASE_FAILED, ct::FW_RESULT_PROGRAM_FAILED,
        ct::FW_RESULT_VERIFY_FAILED, ct::FW_RESULT_GAVE_UP,      ct::FW_RESULT_ROLLED_BACK,
        ct::FW_RESULT_RECOVERED,     ct::FW_RESULT_NO_IMAGE,
    };
    CHECK(std::memcmp(mine, v2_result, sizeof(mine)) == 0, "FW_RESULT_* 0..13");
    CHECK(ct::FW_SLOT_A == v2_slot[0] && ct::FW_SLOT_B == v2_slot[1]
              && ct::FW_SLOT_FACTORY == v2_slot[2] && ct::FW_SLOT_NONE == v2_slot[3]
              && unsigned(ct::FW_SLOT_COUNT) == v2_slot_count,
          "FW_SLOT_A, B, FACTORY, NONE, COUNT");

    CHECK(sizeof(ct::FwUpdateStatus) == v2_status_size, "sizeof(FwUpdateStatus)");
    CHECK(sizeof(ct::FwUpdateStatus2) == v2_status2_size, "sizeof(FwUpdateStatus2)");
    const unsigned offsets[6] = {
        unsigned(offsetof(ct::FwUpdateStatus2, running_slot)),
        unsigned(offsetof(ct::FwUpdateStatus2, previous_slot)),
        unsigned(offsetof(ct::FwUpdateStatus2, trial_boots)),
        unsigned(offsetof(ct::FwUpdateStatus2, slots_valid)),
        unsigned(offsetof(ct::FwUpdateStatus2, failed_version)),
        unsigned(offsetof(ct::FwUpdateStatus2, slot_version)),
    };
    CHECK(std::memcmp(offsets, v2_status2_offsets, sizeof(offsets)) == 0,
          "every FwUpdateStatus2 field at the firmware's offset");

    // Confirm is answered with an ACK, never with data: listing it as a read
    // would leave requestSync waiting for a payload that never comes.
    CHECK(!ct::DeviceLink::isReadResponse(ct::CMD_FW_CONFIRM), "FW_CONFIRM is ACK-only");
    CHECK(ct::DeviceLink::isReadResponse(ct::CMD_FW_UPDATE_STATUS), "STATUS is a read");

    CHECK(ct::FirmwareImage::appSlotSize(ct::BoardFamily::CanTriple2) == v2_app_max_size,
          "the 2.0's image limit");
    CHECK(ct::FirmwareImage::newestBootloader(ct::BoardFamily::CanTriple2)
              == v2_bootloader_version,
          "the 2.0's bootloader version");
    CHECK(ct::FirmwareImage::oldestImageBootloader(ct::BoardFamily::CanTriple2)
              == v2_oldest_image_bootloader,
          "the oldest 2.0 image the unit takes");
    CHECK(unsigned(FW_PRODUCT_CAN_TRIPLE_2) == v2_product, "the 2.0's product id");
    CHECK(unsigned(ct::HW_REV_SOURCE_RECORD) == v2_hw_rev_source_record,
          "a board revision read from the OTP record's HW Version");

    CHECK(ct::FirmwareImage::packedVersionText(v2_version_pack(2, 0, 1))
              == QStringLiteral("2.0.1"),
          "a packed version reads back as the firmware packed it");
    CHECK(ct::FirmwareImage::packedVersionText(v2_version_pack(12, 34, 56))
              == QStringLiteral("12.34.56"),
          "every field in its own place");
    CHECK(ct::FirmwareImage::packedVersionText(0).isEmpty(), "0 is no version");
}

void testStatusRead()
{
    std::printf("the status read takes a 2.0's 52 bytes and a 1.x unit's 32\n");
    ct::FwUpdateStatus2 copies{};
    copies.running_slot = ct::FW_SLOT_B;
    copies.previous_slot = ct::FW_SLOT_A;
    copies.trial_boots = 1;
    copies.slots_valid = 0x7;
    copies.failed_version = v2_version_pack(2, 0, 2);
    copies.slot_version[0] = v2_version_pack(2, 0, 0);
    copies.slot_version[1] = v2_version_pack(2, 0, 1);
    copies.slot_version[2] = v2_version_pack(2, 0, 0);

    QByteArray reply = v2Status(ct::FW_STATE_TRIAL, ct::FW_RESULT_NONE, copies);
    ct::FakeDeviceLink link([&reply](quint8 cmd, const QByteArray &) {
        return cmd == ct::CMD_FW_UPDATE_STATUS ? ct::FakeDeviceLink::Reply::ack(reply)
                                               : ct::FakeDeviceLink::Reply::nack(
                                                     ct::ERR_INVALID_CMD);
    });
    ct::FirmwareUpdater updater(&link);

    ct::FwUpdateStatus st{};
    std::optional<ct::FwUpdateStatus2> got;
    QString error;
    CHECK(reply.size() == 52, "a 2.0 status is 52 bytes");
    CHECK(updater.readStatus(&st, &error, &got), "a 52-byte status is read");
    CHECK(st.state == ct::FW_STATE_TRIAL && st.bootloader_version == 3, "its 1.x fields");
    CHECK(got && got->running_slot == ct::FW_SLOT_B && got->trial_boots == 1
              && got->slot_version[1] == v2_version_pack(2, 0, 1)
              && got->failed_version == v2_version_pack(2, 0, 2),
          "and its copies");
    CHECK(updater.readStatus(&st, &error), "a caller that does not ask for copies still reads");

    reply = reply.left(int(sizeof(ct::FwUpdateStatus)));
    CHECK(updater.readStatus(&st, &error, &got), "a 32-byte status is read");
    CHECK(!got.has_value(), "and says the unit has no copies");

    got = copies;
    reply = reply.left(20);
    CHECK(!updater.readStatus(&st, &error, &got), "a short status is refused");
    CHECK(error.contains(QStringLiteral("Unexpected status reply")), "with the reason");
    CHECK(!got.has_value(), "and leaves no copies from an earlier read");
}

void testConfirm()
{
    std::printf("confirm sends FW_CONFIRM and tolerates firmware without it\n");
    {
        ct::FakeDeviceLink link([](quint8, const QByteArray &) {
            return ct::FakeDeviceLink::Reply::ack();
        });
        ct::FirmwareUpdater updater(&link);
        QString error;
        CHECK(updater.confirm(&error), "an ACK is a confirmation");
        CHECK(link.countOf(ct::CMD_FW_CONFIRM) == 1 && link.sent.first().second.isEmpty(),
              "one FW_CONFIRM, empty");
    }
    {
        ct::FakeDeviceLink link([](quint8, const QByteArray &) {
            return ct::FakeDeviceLink::Reply::nack(ct::ERR_INVALID_CMD);
        });
        ct::FirmwareUpdater updater(&link);
        QString error;
        CHECK(updater.confirm(&error), "ERR_INVALID_CMD (1.x firmware) is nothing to confirm");
    }
    {
        ct::FakeDeviceLink link([](quint8, const QByteArray &) {
            return ct::FakeDeviceLink::Reply::nack(ct::ERR_FLASH_WRITE);
        });
        ct::FirmwareUpdater updater(&link);
        QString error;
        CHECK(!updater.confirm(&error), "a refusal is not a confirmation");
        CHECK(!error.isEmpty(), "and says why");
    }
    {
        ct::FakeDeviceLink link([](quint8, const QByteArray &) {
            return ct::FakeDeviceLink::Reply::lost();
        });
        ct::FirmwareUpdater updater(&link);
        QString error;
        CHECK(!updater.confirm(&error), "no answer is not a confirmation");
    }
}

void testImages()
{
    std::printf("which 2.0 files the Manager takes\n");
    QTemporaryDir dir;
    QString err;

    auto img = ct::FirmwareImage::load(
        writeImage(dir, QStringLiteral("v2.ctf"), FW_PRODUCT_CAN_TRIPLE_2, 3), &err);
    CHECK(img && img->family() == ct::BoardFamily::CanTriple2, "a 2.0.x file loads");

    img = ct::FirmwareImage::load(writeImage(dir, QStringLiteral("big.ctf"),
                                             FW_PRODUCT_CAN_TRIPLE_2, 3, 200u * 1024u),
                                  &err);
    CHECK(img.has_value(), "a 200 KB 2.0 file loads (larger than a CAN Triple's slot)");

    err.clear();
    img = ct::FirmwareImage::load(writeImage(dir, QStringLiteral("huge.ctf"),
                                             FW_PRODUCT_CAN_TRIPLE_2, 3, 232u * 1024u),
                                  &err);
    CHECK(!img && err.contains(QStringLiteral("larger than that board's")),
          "one past the 2.0's limit is refused, naming the board");

    err.clear();
    img = ct::FirmwareImage::load(
        writeImage(dir, QStringLiteral("early.ctf"), FW_PRODUCT_CAN_TRIPLE_2, 2), &err);
    CHECK(!img && err.contains(QStringLiteral("early CAN Triple 2.0 firmware (2.0.1)")),
          "a file from before the 2.0 line is refused by name");

    err.clear();
    img = ct::FirmwareImage::load(
        writeImage(dir, QStringLiteral("future.ctf"), FW_PRODUCT_CAN_TRIPLE_2, 4), &err);
    CHECK(!img && err.contains(QStringLiteral("needs a newer bootloader")),
          "a file for a bootloader no 2.0 has is refused");

    err.clear();
    img = ct::FirmwareImage::load(
        writeImage(dir, QStringLiteral("one.ctf"), FW_PRODUCT_CAN_TRIPLE, 1), &err);
    CHECK(img && img->family() == ct::BoardFamily::CanTriple,
          "a CAN Triple file is held to nothing new");
    err.clear();
    img = ct::FirmwareImage::load(
        writeImage(dir, QStringLiteral("one-bl3.ctf"), FW_PRODUCT_CAN_TRIPLE, 3), &err);
    CHECK(!img && err.contains(QStringLiteral("needs a newer bootloader")),
          "and one asking for the 2.0's bootloader is refused");

    for (quint8 r : {ct::FW_RESULT_ROLLED_BACK, ct::FW_RESULT_RECOVERED, ct::FW_RESULT_NO_IMAGE})
        CHECK(!ct::FirmwareImage::resultText(r).startsWith(QStringLiteral("unknown")),
              "the 2.0's results have words");
}

void testCapacityReport()
{
    std::printf("the 2.0 firmware's capacity report states its retained values, and is read\n");
    CHECK(ct::CAPACITY_REPORT_FORMAT_EXT == v2_capacity_format, "format 2 on the 2.0 line");
    CHECK(sizeof(ct::CapacityExtension) == v2_capacity_ext_size, "sizeof(CapacityExtension)");
    const unsigned offsets[9] = {
        unsigned(offsetof(ct::CapacityExtension, size)),
        unsigned(offsetof(ct::CapacityExtension, retained_values)),
        unsigned(offsetof(ct::CapacityExtension, retained_interval_ms)),
        unsigned(offsetof(ct::CapacityExtension, retained_flags)),
        unsigned(offsetof(ct::CapacityExtension, script_budget)),
        unsigned(offsetof(ct::CapacityExtension, script_op_count)),
        unsigned(offsetof(ct::CapacityExtension, script_op_costs)),
        unsigned(offsetof(ct::CapacityExtension, crc8_features)),
        unsigned(offsetof(ct::CapacityExtension, can_features)),
    };
    CHECK(std::memcmp(offsets, v2_capacity_ext_offsets, sizeof(offsets)) == 0,
          "every CapacityExtension field at the firmware's offset");
    const unsigned plan[13] = {
        unsigned(offsetof(ct::CapacityExtension, plan_flags)),
        unsigned(offsetof(ct::CapacityExtension, plan_header_bytes)),
        unsigned(offsetof(ct::CapacityExtension, plan_flash_bytes)),
        unsigned(offsetof(ct::CapacityExtension, arena_bytes)),
        unsigned(offsetof(ct::CapacityExtension, label_region_bytes)),
        unsigned(offsetof(ct::CapacityExtension, label_align)),
        unsigned(offsetof(ct::CapacityExtension, ref_bytes)),
        unsigned(offsetof(ct::CapacityExtension, ceiling)),
        unsigned(offsetof(ct::CapacityExtension, slice_count)),
        unsigned(offsetof(ct::CapacityExtension, measure_count)),
        unsigned(offsetof(ct::CapacityExtension, stage_count)),
        unsigned(offsetof(ct::CapacityExtension, stage_table)),
        unsigned(offsetof(ct::CapacityExtension, slice)),
    };
    CHECK(std::memcmp(plan, v2_capacity_plan_offsets, sizeof(plan)) == 0,
          "every field of the plan block at the firmware's offset");
    CHECK(ct::CAPACITY_PLAN_STAGE == v2_capacity_plan_sizes[0]
              && unsigned(ct::CAPACITY_MAX_TABLES) == v2_capacity_plan_sizes[1]
              && unsigned(ct::CAPACITY_MAX_STAGES) == v2_capacity_plan_sizes[2]
              && unsigned(ct::CAPACITY_MAX_SLICES) == v2_capacity_plan_sizes[3]
              && sizeof(ct::CapacitySlice) == v2_capacity_plan_sizes[4],
          "the plan block's flag and array sizes");
    CHECK(ct::CAPACITY_RETAINED_NO_WEAR == v2_retained_no_wear, "CAPACITY_RETAINED_NO_WEAR");
    CHECK(unsigned(ct::MAX_COUNTERS) == v2_max_counters
              && unsigned(ct::MAX_INTEGRATORS) == v2_max_integrators,
          "the counter and integrator tables");
    CHECK(v2_retained_max >= v2_max_counters + v2_max_integrators && v2_retained_max == 349,
          "every counter and integrator of the default plan is kept, and channels beside them: 349");

    const QByteArray bytes(reinterpret_cast<const char *>(v2_capacity_report),
                           int(v2_capacity_report_size));
    ct::DeviceCapacity cap;
    CHECK(ct::parseCapacityReport(bytes, &cap), "the unit's report parses");
    CHECK(cap.tables.size() == int(v2_num_tables), "with every table");
    CHECK(cap.retainedValues == int(v2_retained_max)
              && cap.retainedIntervalMs == int(v2_retained_interval_ms) && cap.retainedNoWear,
          "and the retained figures the firmware states");
    CHECK(cap.retainedLimit() == int(v2_retained_max) && !cap.retainedWearLimited(),
          "which the Manager's limits then use");
    CHECK(ct::retainedIntervalText(cap.retainedEveryMs()) == QStringLiteral("0.1 s"),
          "said as a user reads it");

    ct::DeviceCapacity again;
    CHECK(ct::parseCapacityReport(bytes + QByteArray(64, '\x5A'), &again)
              && again.retainedValues == int(v2_retained_max),
          "code after the block, as in a .ctf, is left alone");
    CHECK(!ct::parseCapacityReport(bytes.left(bytes.size() - 2), &again),
          "an extension cut short is refused");
    QByteArray longer = bytes;
    const int extAt = 4 + 4 * int(v2_num_tables);
    qToLittleEndian<quint16>(quint16(sizeof(ct::CapacityExtension) + 4), longer.data() + extAt);
    longer.append(QByteArray(4, '\x01'));
    CHECK(ct::parseCapacityReport(longer, &again) && again.retainedValues == int(v2_retained_max)
              && again.scriptCosts == cap.scriptCosts,
          "a longer extension from a later firmware is read for what this build knows");
    QByteArray first = bytes.left(extAt + 8);
    qToLittleEndian<quint16>(quint16(8), first.data() + extAt);
    CHECK(ct::parseCapacityReport(first, &again) && again.retainedValues == int(v2_retained_max)
              && again.scriptBudget == 0 && again.scriptCosts.isEmpty(),
          "the first 2.0 builds' 8-byte extension is read, and states no script model");
    QByteArray shortSize = bytes;
    qToLittleEndian<quint16>(quint16(6), shortSize.data() + extAt);
    CHECK(!ct::parseCapacityReport(shortSize, &again), "an extension shorter than 8 is refused");
    QByteArray formatOne = bytes.left(extAt);
    formatOne[0] = char(ct::CAPACITY_REPORT_FORMAT);
    CHECK(ct::parseCapacityReport(formatOne, &again) && again.retainedValues == 0
              && again.retainedLimit() == ct::kRetainedValuesBuiltIn
              && again.retainedWearLimited() && again.scriptCosts.isEmpty(),
          "a format-1 report (the CAN Triple) states nothing: 20, once a minute, in flash");
}

void testCrc8Features()
{
    std::printf("a 2.0 unit states its CRC8 elements and 100 rules, and a 1.x states none\n");
    CHECK(ct::CAPACITY_CRC8_WHOLE_ID == v2_crc8_whole_id
              && ct::CAPACITY_CRC8_DATA_RUNS == v2_crc8_data_runs
              && ct::CAPACITY_CRC8_LONG_RULES == v2_crc8_long_rules,
          "CAPACITY_CRC8_*");
    CHECK(ct::CRC8_ELEM_ID == v2_crc8_elem[0] && ct::CRC8_ELEM_DATA == v2_crc8_elem[1]
              && ct::CRC8_ELEM_RAW == v2_crc8_elem[2] && ct::CRC8_ELEM_ID_ALL == v2_crc8_elem[3],
          "CRC8_ELEM_* as the firmware spells them");
    CHECK(ct::CRC8_ELEM_DATA_RUN == v2_crc8_run[0] && ct::CRC8_ELEM_RUN_MASK == v2_crc8_run[1]
              && ct::CRC8_RUN_LAST_MASK == v2_crc8_run[2]
              && (0x7Fu & ct::CRC8_RUN_FIRST_MASK) == v2_crc8_first_of_0x7f,
          "a run's spelling");
    CHECK(ct::CRC8_IDALL_BYTES_MASK == v2_crc8_idall[0]
              && ct::CRC8_IDALL_LSB_FIRST == v2_crc8_idall[1],
          "the whole identifier's spelling");
    CHECK(unsigned(ct::CRC8_V2_RECORD_ELEMENTS) == v2_crc8_record_elements
              && unsigned(ct::V2_CRC8_V26_BYTES) == v2_crc8_record_size
              && unsigned(ct::CRC8_MAX_RULE_ELEMENTS) == v2_crc8_max_rule_elements
              && unsigned(ct::CRC8FLAG_CONTINUATION) == v2_crc8_continuation,
          "the 2.0's CRC8 record: 8 elements in 32 bytes, three runs of the Manager's (two of "
          "the 1.x one, then the checksum rule's six), and rules of up to 70 in continuation "
          "records");

    const QByteArray bytes(reinterpret_cast<const char *>(v2_capacity_report),
                           int(v2_capacity_report_size));
    ct::DeviceCapacity cap;
    CHECK(ct::parseCapacityReport(bytes, &cap), "the unit's report parses");
    CHECK(cap.crc8Features == int(v2_crc8_features) && cap.crc8WholeId() && cap.crc8DataRuns()
              && cap.crc8LongRules() && cap.crc8MaxElements() == 70
              && cap.itemSizeOf(ct::DeviceTable::Crc8) == int(v2_crc8_record_size),
          "with the CRC8 elements the firmware states");
    CHECK(cap.crc8MaxByte() == 63, "and byte positions to 63");
    CHECK(cap.capacityOf(ct::DeviceTable::Crc8) == int(v2_max_crc8) && v2_max_crc8 == 100,
          "100 CRC8 rules, where the 1.x holds 20");
    ct::DeviceCapacity back;
    CHECK(ct::DeviceCapacity::fromJson(cap.toJson(), &back) && back.sameCrc8(cap),
          "a document records the features");
    const ct::DeviceCapacity old = ct::DeviceCapacity::builtIn();
    CHECK(old.crc8Features == 0 && old.crc8MaxByte() == 7 && !cap.sameCrc8(old),
          "which a 1.x target does not share");

    // The builds before the field end the block at the script model (60).
    const int extAt = 4 + 4 * int(v2_num_tables);
    QByteArray sixty = bytes.left(extAt + 60);
    qToLittleEndian<quint16>(quint16(60), sixty.data() + extAt);
    ct::DeviceCapacity earlier;
    CHECK(ct::parseCapacityReport(sixty, &earlier) && earlier.crc8Features == 0
              && earlier.scriptCosts == cap.scriptCosts.left(ct::CAPACITY_SCRIPT_OPS)
              && earlier.scriptVersion == 1,
          "a 60-byte extension states the script model, no frame opcodes and no CRC8 elements");
}

void testDeviceSettings()
{
    std::printf("the unit's own settings: commands, format, brightness range, record\n");
    CHECK(ct::CMD_READ_DEVICE_SETTINGS == v2_settings_cmds[0]
              && ct::CMD_WRITE_DEVICE_SETTINGS == v2_settings_cmds[1],
          "CMD_READ_DEVICE_SETTINGS / CMD_WRITE_DEVICE_SETTINGS");
    CHECK(ct::DEVICE_SETTINGS_FORMAT == v2_settings_format, "DEVICE_SETTINGS_FORMAT");
    CHECK(unsigned(ct::LED_BRIGHTNESS_MIN) == v2_led_brightness_range[0]
              && unsigned(ct::LED_BRIGHTNESS_MAX) == v2_led_brightness_range[1],
          "5 % to 100 %");
    CHECK(unsigned(sizeof(ct::DeviceSettings)) == v2_settings_size
              && unsigned(offsetof(ct::DeviceSettings, format)) == v2_settings_offsets[0]
              && unsigned(offsetof(ct::DeviceSettings, led_brightness)) == v2_settings_offsets[1]
              && unsigned(offsetof(ct::DeviceSettings, reserved)) == v2_settings_offsets[2],
          "DeviceSettings, field by field");
}

void testUsbMode()
{
    std::printf("which USB device the unit is: commands, modes, flag, request, state\n");
    CHECK(ct::CMD_SET_USB_MODE == v2_usb_mode_cmds[0] && ct::CMD_GET_USB_MODE == v2_usb_mode_cmds[1],
          "CMD_SET_USB_MODE / CMD_GET_USB_MODE");
    CHECK(ct::USB_MODE_MANAGER == v2_usb_modes[0] && ct::USB_MODE_GS_USB == v2_usb_modes[1],
          "USB_MODE_MANAGER / USB_MODE_GS_USB");
    CHECK(ct::USB_MODE_FELL_BACK == v2_usb_mode_fell_back, "USB_MODE_FELL_BACK");
    CHECK(ct::CT_USB_REQ_SET_MODE == v2_usb_req[0] && ct::CT_USB_REQ_STORE == v2_usb_req[1],
          "the vendor request back and its keep bit");
    CHECK(unsigned(sizeof(ct::UsbModeState)) == v2_usb_mode_size
              && unsigned(offsetof(ct::UsbModeState, current)) == v2_usb_mode_offsets[0]
              && unsigned(offsetof(ct::UsbModeState, stored)) == v2_usb_mode_offsets[1]
              && unsigned(offsetof(ct::UsbModeState, flags)) == v2_usb_mode_offsets[2],
          "UsbModeState, field by field");
}

void testLabelStore()
{
    std::printf("a 2.0 unit keeps names apart: its records are the 1.x ones without labels\n");
    CHECK(ct::CMD_WRITE_LABELS == v2_label_cmds[0] && ct::CMD_READ_LABELS == v2_label_cmds[1],
          "CMD_WRITE_LABELS / CMD_READ_LABELS");
    CHECK(ct::LABEL_KIND_MESSAGE == v2_label_kinds[0] && ct::LABEL_KIND_SIGNAL == v2_label_kinds[1]
              && ct::LABEL_KIND_RELAY == v2_label_kinds[2],
          "LABEL_KIND_*");
    CHECK(unsigned(ct::LABEL_STORE_BYTES) == v2_label_bytes && v2_label_bytes == 32,
          "32-byte names");
    CHECK(unsigned(offsetof(ct::CapacityExtension, label_bytes)) == v2_capacity_label_at,
          "where the capacity report says so");
    CHECK(unsigned(ct::V2_MESSAGE_BYTES) == v2_record_sizes[0]
              && unsigned(ct::V2_SIGNAL_BYTES + ct::V2_SIGNAL_HIGH_BYTES) == v2_record_sizes[1]
              && unsigned(ct::V2_RELAY_BYTES) == v2_record_sizes[2],
          "the 2.0's message, signal and relay records are the Manager's slices "
          "(the signal's, from store v24, then its identifier's upper halves)");
    CHECK(ct::CAPACITY_CAN_SELECTOR_32 == v2_selector32[0]
              && ct::CAPACITY_CAN_SELECTOR_32_RX == v2_selector32[1]
              && v2_selector32[2] == unsigned(ct::V2_SIGNAL_BYTES + ct::V2_SIGNAL_HIGH_BYTES)
              && v2_selector32[3] == unsigned(ct::V2_SIGNAL_BYTES)
              && v2_selector32[4] == unsigned(ct::V2_SIGNAL_BYTES) + 2u,
          "32-bit compound identifiers: the bits, and the upper halves after the 1.x run");
    // Field by field: each 2.0 record is one run of the 1.x struct, starting at
    // V2_*_AT, so every field sits where the 1.x one does, less that start.
    const unsigned msg[9] = {
        unsigned(offsetof(ct::CanMessageConfig, can_id)),
        unsigned(offsetof(ct::CanMessageConfig, flags)),
        unsigned(offsetof(ct::CanMessageConfig, src_bus)),
        unsigned(offsetof(ct::CanMessageConfig, route_bus_mask)),
        unsigned(offsetof(ct::CanMessageConfig, dlc)),
        unsigned(offsetof(ct::CanMessageConfig, period_ms)),
        unsigned(offsetof(ct::CanMessageConfig, tx_trigger_cond)),
        unsigned(offsetof(ct::CanMessageConfig, tx_trigger_flags)),
        unsigned(offsetof(ct::CanMessageConfig, password_slot)),
    };
    bool msgOk = true;
    for (int i = 0; i < 9; ++i)
        msgOk &= msg[i] - unsigned(ct::V2_MESSAGE_AT) == v2_message_offsets[i];
    CHECK(msgOk, "every message field where the 2.0 has it");
    const unsigned sig[10] = {
        unsigned(offsetof(ct::CanSignalConfig, factor)),
        unsigned(offsetof(ct::CanSignalConfig, offset)),
        unsigned(offsetof(ct::CanSignalConfig, min_val)),
        unsigned(offsetof(ct::CanSignalConfig, max_val)),
        unsigned(offsetof(ct::CanSignalConfig, default_value)),
        unsigned(offsetof(ct::CanSignalConfig, mux_id)),
        unsigned(offsetof(ct::CanSignalConfig, mux_mask)),
        unsigned(offsetof(ct::CanSignalConfig, msg_and_flags)),
        unsigned(offsetof(ct::CanSignalConfig, tx_source)),
        unsigned(offsetof(ct::CanSignalConfig, bits)),
    };
    bool sigOk = true;
    for (int i = 0; i < 10; ++i)
        sigOk &= sig[i] - unsigned(ct::V2_SIGNAL_AT) == v2_signal_offsets[i];
    CHECK(sigOk, "every signal field where the 2.0 has it");
    const unsigned rel[5] = {
        unsigned(offsetof(ct::RelayConfig, address)),
        unsigned(offsetof(ct::RelayConfig, bitmask)),
        unsigned(offsetof(ct::RelayConfig, flags)),
        unsigned(offsetof(ct::RelayConfig, src_bus)),
        unsigned(offsetof(ct::RelayConfig, forward_bus_mask)),
    };
    bool relOk = true;
    for (int i = 0; i < 5; ++i)
        relOk &= rel[i] - unsigned(ct::V2_RELAY_AT) == v2_relay_offsets[i];
    CHECK(relOk, "every relay field where the 2.0 has it");

    const QByteArray bytes(reinterpret_cast<const char *>(v2_capacity_report),
                           int(v2_capacity_report_size));
    ct::DeviceCapacity cap;
    CHECK(ct::parseCapacityReport(bytes, &cap) && cap.labelsApart() && cap.labelBytes == 32
              && cap.channelNameBytes() == 32 && cap.messageNameBytes() == 32,
          "the unit's report: names apart, 32 bytes of each kept");
    CHECK(cap.itemSizeOf(ct::DeviceTable::Messages) == ct::V2_MESSAGE_BYTES
              && cap.itemSizeOf(ct::DeviceTable::Signals)
                     == ct::V2_SIGNAL_BYTES + ct::V2_SIGNAL_HIGH_BYTES
              && cap.itemSizeOf(ct::DeviceTable::Relays) == ct::V2_RELAY_BYTES,
          "and its message, signal and relay record sizes are the 2.0's");
    CHECK(cap.selector32() && cap.selector32Receive(),
          "the unit's report says it compares 32-bit compound identifiers both ways");
    ct::DeviceCapacity back;
    CHECK(ct::DeviceCapacity::fromJson(cap.toJson(), &back) && back.sameLabels(cap)
              && back.labelsApart(),
          "a document records where its target keeps names");
    const ct::DeviceCapacity old = ct::DeviceCapacity::builtIn();
    CHECK(!old.labelsApart() && old.channelNameBytes() == 31 && old.messageNameBytes() == 17,
          "a 1.x target keeps them in the records: 31 and 17 bytes");
    // The CAN FD build's report ended at 64 bytes, with names in the records.
    const int extAt = 4 + 4 * int(v2_num_tables);
    QByteArray sixtyFour = bytes.left(extAt + 64);
    qToLittleEndian<quint16>(quint16(64), sixtyFour.data() + extAt);
    ct::DeviceCapacity canFd;
    CHECK(ct::parseCapacityReport(sixtyFour, &canFd) && !canFd.labelsApart() && canFd.fastData(),
          "a 64-byte extension states fast data phases and names in the records");
}

void testStoredProject()
{
    std::printf("a 2.0 unit keeps the project a configuration was sent from\n");
    CHECK(ct::CMD_WRITE_PROJECT == v2_project_cmds[0] && ct::CMD_READ_PROJECT == v2_project_cmds[1],
          "CMD_WRITE_PROJECT / CMD_READ_PROJECT");
    CHECK(unsigned(ct::PROJECT_BYTES) == v2_project_bytes && v2_project_bytes == 1024u * 1024u,
          "a project of up to 1 MB");
    CHECK(unsigned(ct::PROJECT_READ_MAX) == v2_project_read_max,
          "the most one read answers");
    CHECK(unsigned(offsetof(ct::CapacityExtension, project_bytes)) == v2_capacity_project_at,
          "where the capacity report says so");
    // A read's reply (the six bytes echoed, then the bytes) fits what the
    // Manager takes in one reply, and a write's chunk fits one request.
    CHECK(6 + ct::PROJECT_READ_MAX <= 2030, "a read's reply fits the response cap");
    CHECK(ct::MAX_TX_PAYLOAD - 4 > 0, "a write carries bytes");

    const QByteArray bytes(reinterpret_cast<const char *>(v2_capacity_report),
                           int(v2_capacity_report_size));
    ct::DeviceCapacity cap;
    CHECK(ct::parseCapacityReport(bytes, &cap) && cap.keepsProject()
              && cap.projectBytes == ct::PROJECT_BYTES,
          "the unit's report: a project of 1 MB kept");
    // Not part of the target: two units that differ only in it run the same
    // configurations, and a document does not record it.
    ct::DeviceCapacity none = cap;
    none.projectBytes = 0;
    CHECK(cap.sameTarget(none), "keeping a project is no part of the target");
    ct::DeviceCapacity back;
    CHECK(ct::DeviceCapacity::fromJson(cap.toJson(), &back) && !back.keepsProject(),
          "a document's target does not record it");
    CHECK(!ct::DeviceCapacity::builtIn().keepsProject(), "a 1.x unit keeps none");
    // The label-store build's report ended at 68 bytes: no project.
    const int extAt = 4 + 4 * int(v2_num_tables);
    QByteArray sixtyEight = bytes.left(extAt + 68);
    qToLittleEndian<quint16>(quint16(68), sixtyEight.data() + extAt);
    ct::DeviceCapacity labels;
    CHECK(ct::parseCapacityReport(sixtyEight, &labels) && labels.labelsApart()
              && !labels.keepsProject(),
          "a 68-byte extension keeps names apart and no project");
}

void testBuildFlags()
{
    std::printf("a 2.0 image says whether it is a production build\n");
    CHECK(unsigned(ct::CAPACITY_BUILD_PRODUCTION) == v2_capacity_build_production,
          "CAPACITY_BUILD_PRODUCTION");
    CHECK(unsigned(offsetof(ct::CapacityExtension, build_flags)) == v2_capacity_build_at,
          "where the capacity report says so");
    const QByteArray bytes(reinterpret_cast<const char *>(v2_capacity_report),
                           int(v2_capacity_report_size));
    ct::DeviceCapacity dev;
    CHECK(ct::parseCapacityReport(bytes, &dev) && !dev.productionBuild() && dev.buildFlags == 0,
          "a development build's report states none");
    QByteArray production = bytes;
    const int at = 4 + 4 * int(v2_num_tables) + int(v2_capacity_build_at);
    qToLittleEndian<quint16>(quint16(v2_capacity_build_production), production.data() + at);
    ct::DeviceCapacity prod;
    CHECK(ct::parseCapacityReport(production, &prod) && prod.productionBuild(),
          "a production build's report states it");
    CHECK(prod.sameTarget(dev), "and runs the same configurations: no part of the target");
}

void testCanFeatures()
{
    std::printf("a 2.0 unit states fast CAN FD data phases, and a 1.x or an earlier 2.0 none\n");
    CHECK(ct::CAPACITY_CAN_FAST_DATA == v2_can_fast_data, "CAPACITY_CAN_FAST_DATA");
    const QByteArray bytes(reinterpret_cast<const char *>(v2_capacity_report),
                           int(v2_capacity_report_size));
    ct::DeviceCapacity cap;
    CHECK(ct::parseCapacityReport(bytes, &cap) && cap.fastData(),
          "the unit's report states 4, 5 and 8 Mbit/s data phases");
    CHECK(ct::CAPACITY_CAN_BRS_PER_MESSAGE == v2_can_brs_per_message
              && ct::MSGTX_NO_BRS == v2_msgtx_no_brs,
          "the bit rate switch, per message: the flag and the bit");
    CHECK(cap.brsPerMessage() && !ct::DeviceCapacity::builtIn().brsPerMessage(),
          "the unit's report states it, a 1.x target does not");
    CHECK(ct::CMD_WRITE_UDS_CFG == v2_uds[0] && ct::CMD_READ_UDS_CFG == v2_uds[1]
              && sizeof(ct::UdsConfig) == v2_uds[2] && ct::MSGTX_UDS_REQUEST == v2_uds[3]
              && ct::MSGRX_UDS_RESPONSE == v2_uds[4] && ct::CAPACITY_CAN_UDS_REQUESTS == v2_uds[5]
              && unsigned(ct::UDS_REQUEST_MAX) == v2_uds[6]
              && unsigned(ct::DeviceTable::Uds) == v2_uds[8]
              && ct::DEVICE_TABLE_COUNT == int(v2_num_tables),
          "UDS requests: the commands, the record, the flags and the table");
    CHECK(cap.udsRequests() && cap.tables.size() > int(ct::DeviceTable::Uds)
              && cap.tables[int(ct::DeviceTable::Uds)].capacity == int(v2_uds[7])
              && cap.tables[int(ct::DeviceTable::Uds)].itemSize == int(sizeof(ct::UdsConfig))
              && !ct::DeviceCapacity::builtIn().udsRequests(),
          "the unit's report states them with the sixteenth table, a 1.x target has none");
    ct::DeviceCapacity back;
    CHECK(ct::DeviceCapacity::fromJson(cap.toJson(), &back) && back.sameCan(cap) && back.fastData(),
          "a document records them");
    CHECK(!ct::DeviceCapacity::builtIn().fastData() && !cap.sameCan(ct::DeviceCapacity::builtIn()),
          "which a 1.x target does not share");
    // The CRC8 builds sent the same 64 bytes with the field a reserved 0.
    const int extAt = 4 + 4 * int(v2_num_tables);
    QByteArray reserved = bytes;
    qToLittleEndian<quint16>(quint16(0), reserved.data() + extAt + 62);
    ct::DeviceCapacity crc8Build;
    CHECK(ct::parseCapacityReport(reserved, &crc8Build) && !crc8Build.fastData()
              && !crc8Build.brsPerMessage() && crc8Build.crc8Features == cap.crc8Features,
          "an earlier 2.0 build, whose word was reserved, states no fast data phases");
}

void testScriptCostModel()
{
    std::printf("a 2.0 unit's script cost model is read from its report and charged\n");
    CHECK(unsigned(ct::CAPACITY_SCRIPT_OPS) == v2_script_op_count, "CAPACITY_SCRIPT_OPS");
    const QByteArray bytes(reinterpret_cast<const char *>(v2_capacity_report),
                           int(v2_capacity_report_size));
    ct::DeviceCapacity cap;
    CHECK(ct::parseCapacityReport(bytes, &cap), "the unit's report parses");
    // The table the report states (0x00..0x2F), 1s up to the frame opcodes,
    // and theirs (0x40.., bytecode version 2), at their opcodes.
    QByteArray table(reinterpret_cast<const char *>(v2_script_costs), int(v2_script_op_count));
    table.append(QByteArray(int(v2_script_frame_first) - table.size(), char(1)));
    table.append(reinterpret_cast<const char *>(v2_script_frame_costs),
                 int(v2_script_frame_op_count));
    CHECK(cap.scriptBudget == int(v2_script_budget), "the budget the firmware states");
    CHECK(cap.scriptCosts == table, "every opcode's cost, as script_vm.h has it");
    CHECK(cap.scriptVersion == int(v2_script_version) && v2_script_version == 3
              && cap.scriptFrames() && cap.scriptTables()
              && cap.scriptMaxLinks == int(v2_script_frame_limits[0])
              && cap.scriptMaxDepth == int(v2_script_frame_limits[1])
              && cap.scriptMaxSends == int(v2_script_frame_limits[2])
              && cap.scriptFramePool == int(v2_script_frame_limits[3]),
          "bytecode version 3 (2 on 2.0.12; 3 reads lookup tables), and the frame buffers' "
          "limits");

    ct::DeviceCapacity back;
    CHECK(ct::DeviceCapacity::fromJson(cap.toJson(), &back) && back.sameScriptModel(cap),
          "and a document records it");
    CHECK(!cap.sameScriptModel(ct::DeviceCapacity::builtIn()), "which a 1.x target does not share");

    // The CAN Triple 1.x's model, which is in force outside any scope.
    const quint32 mod1x = ct::scriptOpCost(0x0F), budget1x = ct::scriptTickBudget();
    CHECK(mod1x != v2_script_costs[0x0F], "the two lines charge MOD differently");
    {
        const ct::ScriptCostScope scope(cap);
        bool same = true;
        for (unsigned op = 0; op < 256; ++op) {
            const unsigned frame = op - v2_script_frame_first;
            const unsigned want = op < v2_script_op_count ? v2_script_costs[op]
                                  : frame < v2_script_frame_op_count ? v2_script_frame_costs[frame]
                                                                      : 1u;
            same = same && ct::scriptOpCost(quint8(op)) == want;
        }
        CHECK(same, "in force, every opcode costs what the unit charges, 1 past the tables");
        CHECK(ct::scriptTickBudget() == v2_script_budget, "and a tick stops at its budget");
        {
            const ct::ScriptCostScope inner(ct::DeviceCapacity::builtIn());
            CHECK(ct::scriptOpCost(0x0F) == mod1x && ct::scriptTickBudget() == budget1x,
                  "a 1.x target inside it charges the 1.x model");
        }
        CHECK(ct::scriptOpCost(0x0F) == v2_script_costs[0x0F]
                  && ct::scriptTickBudget() == v2_script_budget,
              "and the 2.0's comes back when that ends");
    }
    CHECK(ct::scriptOpCost(0x0F) == mod1x && ct::scriptTickBudget() == budget1x,
          "out of scope, the 1.x model again");
}

// The plan (phase 4): what the Manager mirrors of it, against the 2.0 line's
// own headers, and the twelve-bit message index against the unit's own packing
// and reading of it, every index and every word.
void testPlanMirror()
{
    std::printf("the plan and the twelve-bit message index (phase 4)\n");
    CHECK(ct::EXPECTED_STORE_VERSION_2 == v2_store_version,
          "the 2.0 store version the Manager expects is the 2.0 line's");
    CHECK(ct::CMD_STAGE_PLAN == v2_plan_cmds[0] && ct::STAGE_PLAN_FORMAT == v2_plan_cmds[1]
              && ct::STAGE_PLAN_FORMAT_ASK == v2_plan_cmds[2] && ct::CMD_GET_USAGE == v2_plan_cmds[3]
              && ct::USAGE_REPORT_FORMAT == v2_plan_cmds[4],
          "STAGE_PLAN, its formats, GET_USAGE and its format");
    CHECK(ct::ERR_NO_ROOM == v2_plan_codes[0] && ct::CONFIG_STATUS_NO_ROOM == v2_plan_codes[1],
          "ERR_NO_ROOM and CONFIG_STATUS_NO_ROOM");
    CHECK(ct::PLAN_SHORT_FLASH == v2_plan_short[0] && ct::PLAN_SHORT_ARENA == v2_plan_short[1]
              && ct::PLAN_SHORT_NAMES == v2_plan_short[2]
              && ct::USAGE_REFS_OVERFLOW == v2_usage_flags[0]
              && ct::USAGE_SEND_OPEN == v2_usage_flags[1]
              && ct::USAGE_NAMES_KEPT == v2_usage_flags[2],
          "the rooms a plan overruns, and the usage report's flags");
    const unsigned cost[7] = {
        offsetof(ct::PlanCost, format),      offsetof(ct::PlanCost, verdict),
        offsetof(ct::PlanCost, short_of),    offsetof(ct::PlanCost, reserved),
        offsetof(ct::PlanCost, flash_bytes), offsetof(ct::PlanCost, arena_bytes),
        offsetof(ct::PlanCost, label_bytes),
    };
    CHECK(sizeof(ct::PlanCost) == v2_plan_cost_size
              && std::memcmp(cost, v2_plan_cost_offsets, sizeof(cost)) == 0,
          "PlanCost, field by field");
    const unsigned usage[11] = {
        offsetof(ct::UsageReportHeader, format),        offsetof(ct::UsageReportHeader, table_count),
        offsetof(ct::UsageReportHeader, config_status), offsetof(ct::UsageReportHeader, flags),
        offsetof(ct::UsageReportHeader, flash_bytes),   offsetof(ct::UsageReportHeader, arena_bytes),
        offsetof(ct::UsageReportHeader, ref_bytes),     offsetof(ct::UsageReportHeader, label_bytes),
        offsetof(ct::UsageReportHeader, retained_used), offsetof(ct::UsageReportHeader, retained_room),
        offsetof(ct::UsageReportHeader, project_bytes),
    };
    const unsigned entry[2] = {offsetof(ct::UsageEntry, capacity), offsetof(ct::UsageEntry, used)};
    CHECK(sizeof(ct::UsageReportHeader) == v2_usage_header_size
              && std::memcmp(usage, v2_usage_header_offsets, sizeof(usage)) == 0
              && sizeof(ct::UsageEntry) == v2_usage_entry_size
              && std::memcmp(entry, v2_usage_entry_offsets, sizeof(entry)) == 0,
          "the usage report's header and entries, field by field");
    const unsigned measures[12] = {
        ct::ARENA_MEASURE_CHANNEL,    ct::ARENA_MEASURE_CHANNEL_END, ct::ARENA_MEASURE_CHANNEL_BIT,
        ct::ARENA_MEASURE_MESSAGE,    ct::ARENA_MEASURE_MESSAGE_BIT, ct::ARENA_MEASURE_MESSAGE_WORD,
        ct::ARENA_MEASURE_CONDITION,  ct::ARENA_MEASURE_COUNTER,     ct::ARENA_MEASURE_TIMER,
        ct::ARENA_MEASURE_INTEGRATOR, ct::ARENA_MEASURE_STAGE_ROW_BIT, ct::ARENA_MEASURE_COUNT,
    };
    CHECK(std::memcmp(measures, v2_measures, sizeof(measures)) == 0, "the arena's measures");
    CHECK(ct::SIG_MSG_HI_SHIFT == v2_sig_msg[0] && ct::SIG_MSG_HI_MASK == v2_sig_msg[1]
              && ct::SIG_MSG_IDX12_NONE == v2_sig_msg[2] && ct::SIG_MSG_MAX == v2_sig_msg[3],
          "where the index's top bits sit, its none, and the most messages");
    // Packing: every index (and none, and past the most), over words already
    // carrying each of the other flags, both byte orders, active or not.
    static const quint16 words[] = {0x0000, 0x0800, 0x1000, 0x1800, 0xFFFF, 0xE1FF, 0x05A5};
    int packed = 0, packWrong = 0;
    for (const quint16 word : words)
        for (unsigned idx = 0; idx <= 4100; ++idx)
            for (unsigned bits = 0; bits < 4; ++bits) {
                const unsigned msg = idx == 4100 ? unsigned(ct::SIG_MSG_NONE) : idx;
                ct::CanSignalConfig s{};
                s.msg_and_flags = word;
                ct::sigSetHeader(s, quint16(msg), quint8(bits & 1), quint8(bits >> 1), true);
                ++packed;
                if (s.msg_and_flags != v2_sig_set_header(word, msg, bits & 1, bits >> 1))
                    ++packWrong;
            }
    std::printf("  %d packings, %d differ\n", packed, packWrong);
    CHECK(packWrong == 0, "the Manager packs every index as the unit does");
    // sigSetMsgIdx leaves the byte order and active bits where they are.
    int setWrong = 0;
    for (const quint16 word : words)
        for (unsigned idx = 0; idx <= 4100; ++idx) {
            const unsigned msg = idx == 4100 ? unsigned(ct::SIG_MSG_NONE) : idx;
            ct::CanSignalConfig s{};
            s.msg_and_flags = word;
            ct::sigSetMsgIdx(s, quint16(msg), true);
            if (s.msg_and_flags
                != v2_sig_set_header(word, msg, (word >> 9) & 1u, (word >> 10) & 1u))
                ++setWrong;
        }
    CHECK(setWrong == 0, "and sets an index alone, keeping the rest of the word");
    // Reading: every word there is.
    int readWrong = 0;
    for (unsigned word = 0; word <= 0xFFFF; ++word) {
        ct::CanSignalConfig s{};
        s.msg_and_flags = quint16(word);
        if (ct::sigMsgIdx(s, true) != v2_sig_msg_idx(word))
            ++readWrong;
    }
    CHECK(readWrong == 0, "and reads every one of the 65,536 words as the unit does");
    // The nine-bit form: a 1.x's, with the top three bits clear.
    ct::CanSignalConfig s{};
    s.msg_and_flags = 0xFFFF;
    ct::sigSetMsgIdx(s, ct::SIG_MSG_NONE, false);
    CHECK(s.msg_and_flags == 0x1FFF && ct::sigMsgIdx(s) == ct::SIG_MSG_NONE
              && v2_sig_msg_idx(s.msg_and_flags) == 511,
          "the nine-bit none clears the top bits, and a twelve-bit unit reads it as message 511");
    ct::sigSetMsgIdx(s, 1500, true);
    CHECK(ct::sigMsgIdx(s, true) == 1500 && v2_sig_msg_idx(s.msg_and_flags) == 1500,
          "message 1,500 travels in twelve bits");
}

// Any channel kept across power cycles (phase 4, step 3a): the flag a record
// carries and the one the report states, against the 2.0 line's own headers,
// and the field setter keeping the flag as the unit's does.
void testRetainedChannels()
{
    std::printf("any channel kept across power cycles (phase 4, step 3a)\n");
    CHECK(ct::SIG_BITS_RETAIN == v2_retain_bits[0], "SIG_BITS_RETAIN, bit 31 of the bits word");
    CHECK(ct::CAPACITY_RETAINED_CHANNELS == v2_retain_bits[1], "CAPACITY_RETAINED_CHANNELS");
    bool same = true;
    for (const unsigned word : {0x00000000u, 0x80000000u, 0xFFFFFFFFu, 0x7FFFFFFFu, 0x8123ABCDu}) {
        ct::CanSignalConfig s{};
        s.bits = word;
        ct::sigSetBits(s, 5, 16, ct::SIGNAL_TYPE_UINT16, 2, 3);
        same = same && s.bits == v2_sig_set_bits_on(word);
    }
    CHECK(same, "setting the fields keeps the flag, as the unit's sig_set_bits does");
    ct::CanSignalConfig s{};
    ct::sigSetRetain(s, true);
    CHECK(ct::sigRetain(s) && s.bits == ct::SIG_BITS_RETAIN, "the flag alone");
    ct::sigSetRetain(s, false);
    CHECK(!ct::sigRetain(s) && s.bits == 0, "and cleared");
    const QByteArray bytes(reinterpret_cast<const char *>(v2_capacity_report),
                           int(v2_capacity_report_size));
    ct::DeviceCapacity cap;
    CHECK(ct::parseCapacityReport(bytes, &cap) && cap.retainsChannels() && cap.retainedLimit() == 349,
          "the unit's report says it keeps channels, 349 values in all");
    ct::DeviceCapacity back;
    CHECK(ct::DeviceCapacity::fromJson(cap.toJson(), &back) && back.retainsChannels()
              && back.sameTarget(cap),
          "and a document's target keeps that");
    CHECK(!ct::DeviceCapacity::builtIn().retainsChannels(), "a 1.x target keeps none");
}

void testUnitsAndValueNames()
{
    std::printf("units and value names in the label store (phase 4, step 3b)\n");
    CHECK(ct::LABEL_KIND_UNIT == v2_label_kinds_3b[0] && ct::LABEL_KIND_VALUE_NAME == v2_label_kinds_3b[1]
              && ct::LABEL_KIND_COUNT == v2_label_kinds_3b[2]
              && ct::LABEL_KINDS_NAMES == v2_label_kinds_3b[3]
              && unsigned(ct::VALUE_NAME_BYTES) == v2_label_kinds_3b[4],
          "the kinds past the names, and a value name's bytes");
    CHECK(ct::LABEL_FLAG_UNITS == v2_label_flags[0] && ct::LABEL_FLAG_VALUE_NAMES == v2_label_flags[1],
          "the label flags");
    CHECK(ct::LABEL_KIND_NOTE == v2_label_notes[0] && ct::LABEL_FLAG_NOTES == v2_label_notes[1]
              && unsigned(ct::LABEL_NOTE_SLOTS_MAX) == v2_label_notes[2]
              && v2_label_notes[2] * v2_label_bytes == 16384u,
          "Config Notes: the kind, its flag and 16 KB of slots");
    CHECK(sizeof(ct::ValueNameLabel) == v2_value_name_layout[0]
              && offsetof(ct::ValueNameLabel, signal) == v2_value_name_layout[1]
              && offsetof(ct::ValueNameLabel, value) == v2_value_name_layout[2]
              && offsetof(ct::ValueNameLabel, name) == v2_value_name_layout[3],
          "a value name's slot, field by field");
    CHECK(sizeof(ct::UsageLabels) == v2_usage_labels[0]
              && offsetof(ct::UsageLabels, kinds) == v2_usage_labels[1]
              && offsetof(ct::UsageLabels, kind_slots) == v2_usage_labels[2],
          "GET_USAGE's label trailer");
    CHECK(offsetof(ct::CapacityExtension, label_flags) == v2_capacity_label_flags_at,
          "label_flags where the report has it");
    const QByteArray bytes(reinterpret_cast<const char *>(v2_capacity_report),
                           int(v2_capacity_report_size));
    ct::DeviceCapacity cap;
    CHECK(ct::parseCapacityReport(bytes, &cap) && cap.labelFlags == int(v2_label_flags[2])
              && cap.keepsUnits() && cap.keepsValueNames() && cap.keepsNotes(),
          "the unit's report says it keeps units and value names");
    ct::DeviceCapacity back;
    CHECK(ct::DeviceCapacity::fromJson(cap.toJson(), &back) && back.keepsValueNames()
              && back.sameTarget(cap),
          "and a document's target keeps that");
    ct::DeviceCapacity names = cap;
    names.labelFlags = 0;
    CHECK(!names.keepsUnits() && !names.sameTarget(cap), "a target that keeps the names alone is another");
    CHECK(!ct::DeviceCapacity::builtIn().keepsUnits(), "a 1.x target keeps neither");
}

// Phase 4, step 4c: the transmit queues in the unit's working memory.
void testTxQueues()
{
    std::printf("the transmit queues: in the 2.0's working memory, by the report's numbers\n");
    CHECK(offsetof(ct::CapacityExtension, tx_queue_floor) == v2_capacity_queue_at[0]
              && offsetof(ct::CapacityExtension, tx_queue_entry_overhead) == v2_capacity_queue_at[1],
          "the queue fields where the report has them");
    CHECK(ct::CAPACITY_PLAN_TX_QUEUES == v2_tx_queue[0]
              && unsigned(ct::TX_QUEUE_MAX_BYTES) == v2_tx_queue[3],
          "the flag and a queue's most");
    CHECK(sizeof(ct::UsageQueues) == v2_usage_queues[0]
              && offsetof(ct::UsageQueues, bytes) == v2_usage_queues[1]
              && offsetof(ct::UsageQueues, need) == v2_usage_queues[2],
          "GET_USAGE's queue trailer");
    const QByteArray bytes(reinterpret_cast<const char *>(v2_capacity_report),
                           int(v2_capacity_report_size));
    ct::DeviceCapacity cap;
    CHECK(ct::parseCapacityReport(bytes, &cap) && cap.holdsTxQueues()
              && cap.plan.txQueueFloor == int(v2_tx_queue[1])
              && cap.plan.txQueueEntryOverhead == int(v2_tx_queue[2]),
          "the unit's report says its queues are in its working memory, and what they take");
    ct::DeviceCapacity back;
    CHECK(ct::DeviceCapacity::fromJson(cap.toJson(), &back) && back.holdsTxQueues()
              && back.sameTarget(cap),
          "and a document's target keeps that");
    // A report from before the queues (296 bytes: step 4a/4b firmware) is read
    // for its plan, and keeps its queues out of the working memory.
    const int ext = int(sizeof(ct::CapacityReportHeader))
                    + int(v2_num_tables) * int(sizeof(ct::CapacityEntry));
    QByteArray old = bytes.left(ext + 296);
    old[ext] = char(296 & 0xFF);
    old[ext + 1] = char(296 >> 8);
    const int flagsAt = ext + int(offsetof(ct::CapacityExtension, plan_flags));
    old[flagsAt] = char(quint8(old[flagsAt]) & ~quint8(ct::CAPACITY_PLAN_TX_QUEUES));
    ct::DeviceCapacity before;
    CHECK(ct::parseCapacityReport(old, &before) && before.plansTables() && !before.holdsTxQueues()
              && !before.sameTarget(cap),
          "a report from before them is read for its plan, without them");
    // 1001 up to 1002 and ten references to 1022; then, where the queues are in
    // the working memory, on 4 bytes their three floors.
    CHECK(before.arenaWithReferences(1001, 10) == 1022
              && cap.arenaWithReferences(1001, 10) == 1024 + 3 * qint64(v2_tx_queue[1]),
          "the working memory with references, then the queues' floors on 4 bytes");
}

// Lookup tables of any shape (store v25): what the Manager mirrors of them,
// against the 2.0 line's own headers, and its layout arithmetic against the
// unit's for every count, type and decimal place a Def may carry, the ones the
// unit refuses among them.
void testLookupTables()
{
    std::printf("lookup tables of any shape (store v25)\n");
    CHECK(ct::CMD_WRITE_TABLE_DEF == v2_lookup_cmds[0] && ct::CMD_READ_TABLE_DEF == v2_lookup_cmds[1]
              && ct::CMD_WRITE_TABLE_DATA == v2_lookup_cmds[2]
              && ct::CMD_READ_TABLE_DATA == v2_lookup_cmds[3],
          "the commands");
    CHECK(unsigned(ct::DeviceTable::TableDefs) == v2_lookup_tables[0]
              && unsigned(ct::DeviceTable::TableData) == v2_lookup_tables[1]
              && unsigned(ct::CAPACITY_MORE_TABLES) == v2_lookup_tables[4]
              && v2_lookup_tables[0] == 16u && v2_lookup_tables[1] == 17u,
          "the tables they are, the two after the sixteen, with their ceilings past them");
    CHECK(unsigned(ct::TABLE_MAX_SITES) == v2_lookup_limits[0]
              && unsigned(ct::TABLE_CHUNK_BYTES) == v2_lookup_limits[1]
              && unsigned(ct::TABLE_MAX_DPS) == v2_lookup_limits[2]
              && unsigned(ct::TABLE_NO_INPUT) == v2_lookup_limits[3],
          "an axis's most sites, a chunk's bytes, the most decimal places, no input");
    const unsigned types[8] = {ct::TABLE_TYPE_U8,  ct::TABLE_TYPE_S8,  ct::TABLE_TYPE_U16,
                               ct::TABLE_TYPE_S16, ct::TABLE_TYPE_U32, ct::TABLE_TYPE_S32,
                               ct::TABLE_TYPE_F32, ct::TABLE_TYPE_COUNT};
    CHECK(std::memcmp(types, v2_lookup_types, sizeof(types)) == 0, "the number types");
    CHECK(ct::TABLEFLAG_ACTIVE == v2_lookup_flags[0] && ct::TABLEFLAG_X_INTERP == v2_lookup_flags[1]
              && ct::TABLEFLAG_Y_INTERP == v2_lookup_flags[2]
              && ct::TABLEFLAG_Y_AXIS == v2_lookup_flags[3]
              && ct::TABLEFLAG_Z_AXIS == v2_lookup_flags[4]
              && ct::TABLEFLAG_Z_INTERP == v2_lookup_flags[5],
          "the flags");
    const unsigned defOffsets[18] = {
        unsigned(offsetof(ct::TableDef, x_signal_idx)), unsigned(offsetof(ct::TableDef, y_signal_idx)),
        unsigned(offsetof(ct::TableDef, z_signal_idx)), unsigned(offsetof(ct::TableDef, dest_signal_idx)),
        unsigned(offsetof(ct::TableDef, first_chunk)),  unsigned(offsetof(ct::TableDef, chunk_count)),
        unsigned(offsetof(ct::TableDef, flags)),        unsigned(offsetof(ct::TableDef, x_count)),
        unsigned(offsetof(ct::TableDef, y_count)),      unsigned(offsetof(ct::TableDef, z_count)),
        unsigned(offsetof(ct::TableDef, x_type)),       unsigned(offsetof(ct::TableDef, y_type)),
        unsigned(offsetof(ct::TableDef, z_type)),       unsigned(offsetof(ct::TableDef, value_type)),
        unsigned(offsetof(ct::TableDef, x_dps)),        unsigned(offsetof(ct::TableDef, y_dps)),
        unsigned(offsetof(ct::TableDef, z_dps)),        unsigned(offsetof(ct::TableDef, value_dps)),
    };
    CHECK(sizeof(ct::TableDef) == v2_table_def_size
              && std::memcmp(defOffsets, v2_table_def_offsets, sizeof(defOffsets)) == 0
              && sizeof(ct::TableChunk) == v2_table_chunk_size,
          "TableDef field by field, and TableChunk");
    CHECK(offsetof(ct::CapacityExtension, ceiling_more) == v2_capacity_more_at
              && sizeof(ct::CapacityExtension) == v2_capacity_ext_size,
          "the ceilings past the sixteen where the report has them");

    // The unit's own report: both tables, their default sizes and ceilings.
    const QByteArray bytes(reinterpret_cast<const char *>(v2_capacity_report),
                           int(v2_capacity_report_size));
    ct::DeviceCapacity cap;
    const int defs = int(ct::DeviceTable::TableDefs), data = int(ct::DeviceTable::TableData);
    CHECK(ct::parseCapacityReport(bytes, &cap) && cap.flexibleTables()
              && cap.tables.size() == ct::DEVICE_TABLE_COUNT
              && cap.tables[defs].capacity == int(v2_lookup_tables[2])
              && cap.tables[defs].itemSize == int(sizeof(ct::TableDef))
              && cap.tables[data].capacity == int(v2_lookup_tables[3])
              && cap.tables[data].itemSize == int(sizeof(ct::TableChunk)),
          "the unit's report has both tables, at their default sizes");
    CHECK(cap.limitOf(ct::DeviceTable::TableDefs) == int(v2_lookup_ceilings[0])
              && cap.limitOf(ct::DeviceTable::TableData) == int(v2_lookup_ceilings[1]),
          "and the most a plan may declare of each");
    ct::DeviceCapacity back;
    CHECK(ct::DeviceCapacity::fromJson(cap.toJson(), &back) && back.flexibleTables()
              && back.sameTarget(cap),
          "a document's target keeps them");
    CHECK(!ct::DeviceCapacity::builtIn().flexibleTables(), "a 1.x target has neither");
    // A report from before them (store v24: sixteen tables, and an extension of
    // 300 bytes, without ceiling_more): read whole, without lookup tables.
    const int ext = int(sizeof(ct::CapacityReportHeader))
                    + int(v2_num_tables) * int(sizeof(ct::CapacityEntry));
    const int oldExt = ext - 2 * int(sizeof(ct::CapacityEntry));
    QByteArray old = bytes.left(oldExt);
    old.append(bytes.mid(ext, 300));
    old[1] = char(v2_num_tables - 2);
    qToLittleEndian<quint16>(quint16(24), old.data() + 2);
    old[oldExt] = char(300 & 0xFF);
    old[oldExt + 1] = char(300 >> 8);
    ct::DeviceCapacity before;
    CHECK(ct::parseCapacityReport(old, &before) && !before.flexibleTables()
              && before.holdsTxQueues() && before.plan.txQueueFloor == cap.plan.txQueueFloor,
          "a 2.0.11 report, sixteen tables and 300 bytes, is read whole, without them");

    // The layout arithmetic, the Manager's against the unit's: 1, 2 and 3 axes
    // and a Z axis without a Y, every count on and past the edges, every type
    // and no type, decimal places on and past the most.
    long long shapes = 0, differ = 0, refused = 0;
    const int counts[] = {0, 1, 3, 64, 65};
    const int axisTypes[] = {0, 2, 4, 6, 7};
    const quint8 shapeFlags[] = {0, ct::TABLEFLAG_Y_AXIS,
                                 quint8(ct::TABLEFLAG_Y_AXIS | ct::TABLEFLAG_Z_AXIS),
                                 ct::TABLEFLAG_Z_AXIS};
    for (const quint8 shape : shapeFlags)
        for (const int nx : counts)
            for (const int ny : counts)
                for (const int nz : counts)
                    for (const int xt : axisTypes)
                        for (const int yt : axisTypes)
                            for (const int zt : axisTypes)
                                for (int vt = 0; vt <= 7; ++vt)
                                    for (int k = 0; k < 16; ++k) {
                                        ct::TableDef d{};
                                        d.flags = quint8(ct::TABLEFLAG_ACTIVE | shape);
                                        d.x_count = quint8(nx);
                                        d.y_count = quint8(ny);
                                        d.z_count = quint8(nz);
                                        d.x_type = quint8(xt);
                                        d.y_type = quint8(yt);
                                        d.z_type = quint8(zt);
                                        d.value_type = quint8(vt);
                                        d.x_dps = quint8((k & 1) ? 10 : 9);
                                        d.y_dps = quint8((k & 2) ? 10 : 3);
                                        d.z_dps = quint8((k & 4) ? 10 : 0);
                                        d.value_dps = quint8((k & 8) ? 10 : 2);
                                        uint32_t mx = 0, my = 0, mz = 0, mv = 0;
                                        unsigned ux = 1, uy = 1, uz = 1, uv = 1;
                                        const uint32_t mine = ct::tableLayout(d, &mx, &my, &mz, &mv);
                                        const unsigned unit = v2_table_layout(&d, &ux, &uy, &uz, &uv);
                                        ++shapes;
                                        refused += unit == 0;
                                        if (mine != unit || mx != ux || my != uy || mz != uz
                                            || mv != uv) {
                                            if (differ++ < 5)
                                                std::printf("    flags 0x%02X %dx%dx%d types %d/%d/%d/%d: "
                                                            "Manager %u (%u %u %u %u), unit %u (%u %u "
                                                            "%u %u)\n",
                                                            d.flags, nx, ny, nz, xt, yt, zt, vt,
                                                            unsigned(mine), unsigned(mx), unsigned(my),
                                                            unsigned(mz), unsigned(mv), unit, ux, uy,
                                                            uz, uv);
                                        }
                                    }
    std::printf("    %lld shapes, %lld of them refused by the unit\n", shapes, refused);
    CHECK(differ == 0 && refused > 0 && refused < shapes,
          "the Manager lays out every table as the unit reads it, and refuses what it refuses");
}

// The maths ops a unit runs (2.0.12): the average's value and the report's count
// where the unit has them, the unit's own report read as running it, one from
// before it (ending at ceiling_more) as running 0 .. WRAP, and a document's
// target keeping what it said.
void testMathOps()
{
    CHECK(ct::MATH_OP_COUNT == int(v2_math_ops[0]) && ct::MATH_OP_EMA == int(v2_math_ops[1])
              && ct::MATH_OP_WRAP == int(v2_math_ops[2]),
          "the average is the unit's op 31, of 37");
    CHECK(offsetof(ct::CapacityExtension, math_op_count) == v2_capacity_math_at
              && sizeof(ct::CapacityExtension) == v2_capacity_ext_size,
          "the count where the report has it");
    const QByteArray bytes(reinterpret_cast<const char *>(v2_capacity_report),
                           int(v2_capacity_report_size));
    ct::DeviceCapacity cap;
    CHECK(ct::parseCapacityReport(bytes, &cap) && cap.mathOps == ct::MATH_OP_COUNT
              && cap.movingAverages(),
          "the unit's report: every op, the average among them");
    const int ext = int(sizeof(ct::CapacityReportHeader))
                    + int(v2_num_tables) * int(sizeof(ct::CapacityEntry));
    QByteArray before = bytes.left(ext + 304);
    qToLittleEndian<quint16>(quint16(304), before.data() + ext);
    ct::DeviceCapacity older;
    CHECK(ct::parseCapacityReport(before, &older)
              && older.mathOps == ct::MATH_OP_COUNT_BEFORE_EMA && !older.movingAverages()
              && older.flexibleTables(),
          "a report of 304 bytes, from before it, runs 0 .. WRAP");
    ct::DeviceCapacity back, olderBack;
    CHECK(ct::DeviceCapacity::fromJson(cap.toJson(), &back) && back.movingAverages()
              && back.sameTarget(cap) && !older.sameTarget(cap),
          "a document's target keeps it, and it tells two targets apart");
    CHECK(ct::DeviceCapacity::fromJson(older.toJson(), &olderBack) && !olderBack.movingAverages()
              && !older.toJson().contains(QStringLiteral("maths")),
          "a target without it says nothing of it");
    CHECK(!ct::DeviceCapacity::builtIn().movingAverages(), "nor does a CAN Triple run it");
}

// The gateway's functions (firmware 2.1.0, store v26): what the Manager mirrors
// of them, against the 2.0 line's own headers — the message options' commands,
// table and record field by field; the checksum rule's spellings, its packing
// and where its six bytes sit in the unit's record; the bus setup's idle time;
// the vehicle sleep device channels; the report's flags and two new fields,
// read from the unit's own report and from one cut short before them; the two
// new measures; and the maths ops with a memory.
void testGateway()
{
    std::printf("the gateway's functions (firmware 2.1.0, store v26)\n");
    CHECK(ct::CMD_WRITE_MSG_OPTIONS == v2_msgopt_cmds[0]
              && ct::CMD_READ_MSG_OPTIONS == v2_msgopt_cmds[1],
          "the message options' commands");
    CHECK(unsigned(ct::DeviceTable::MsgOptions) == v2_msgopt_table[0]
              && ct::DEVICE_TABLE_COUNT == int(v2_msgopt_table[2]) && v2_msgopt_table[2] == 20u,
          "their table, the nineteenth (the PID controllers' the twentieth and last)");
    CHECK(ct::MSGOPT_ACTIVE == v2_msgopt_flags[0] && ct::MSGOPT_COUNTER == v2_msgopt_flags[1]
              && ct::MSGOPT_COUNTER_MOTOROLA == v2_msgopt_flags[2]
              && ct::MSGOPT_ID_MASK == v2_msgopt_flags[3]
              && ct::MSGOPT_KEEP_LENGTH == v2_msgopt_flags[4]
              && unsigned(ct::MSGOPT_COUNTER_BITS_MAX) == v2_msgopt_flags[5],
          "MSGOPT_* and a counter of up to 16 bits");
    CHECK(ct::TXMODE_NONE == v2_txmodes[0] && ct::TXMODE_ON_CHANGE == v2_txmodes[1]
              && ct::TXMODE_ON_EVENT == v2_txmodes[2] && ct::TXMODE_ON_RECEIPT == v2_txmodes[3],
          "TXMODE_*");
    {
        const unsigned at[14] = {
            unsigned(offsetof(ct::MessageOptionConfig, msg_idx)),
            unsigned(offsetof(ct::MessageOptionConfig, flags)),
            unsigned(offsetof(ct::MessageOptionConfig, tx_mode)),
            unsigned(offsetof(ct::MessageOptionConfig, source)),
            unsigned(offsetof(ct::MessageOptionConfig, gap_ms)),
            unsigned(offsetof(ct::MessageOptionConfig, repeats)),
            unsigned(offsetof(ct::MessageOptionConfig, counter_bits)),
            unsigned(offsetof(ct::MessageOptionConfig, counter_start)),
            unsigned(offsetof(ct::MessageOptionConfig, counter_min)),
            unsigned(offsetof(ct::MessageOptionConfig, counter_max)),
            unsigned(offsetof(ct::MessageOptionConfig, counter_step)),
            unsigned(offsetof(ct::MessageOptionConfig, reserved)),
            unsigned(offsetof(ct::MessageOptionConfig, dest_signal_idx)),
            unsigned(offsetof(ct::MessageOptionConfig, id_mask)),
        };
        bool same = sizeof(ct::MessageOptionConfig) == v2_msgopt_size && v2_msgopt_size == 24u;
        for (int i = 0; i < 14; ++i)
            same = same && at[i] == v2_msgopt_offsets[i];
        CHECK(same, "MessageOptionConfig: 24 bytes, field by field");
    }

    CHECK(ct::CHKALGO_CRC == v2_chk[0] && ct::CHKALGO_SUM == v2_chk[1]
              && ct::CHKALGO_XOR == v2_chk[2] && ct::CHKFLAG_NEGATE == v2_chk[3]
              && ct::CHKFLAG_MOTOROLA == v2_chk[4] && ct::CHKFLAG_NIBBLES == v2_chk[5]
              && ct::CHKFLAG_DATAID == v2_chk[6],
          "CHKALGO_* and CHKFLAG_*");
    CHECK(ct::CRC8_ELEM_LENGTH == v2_chk_elems[0] && ct::CRC8_ELEM_DATAID == v2_chk_elems[1]
              && ct::CRC8_DATAID_HIGH == v2_chk_elems[2]
              && unsigned(ct::CRC8_DATAID_COUNT) == v2_chk_elems[3],
          "the frame's length and the Data ID as elements, sixteen Data IDs");
    {
        bool packs = true;
        for (unsigned algo : {0u, 1u, 2u})
            for (unsigned bits = 1; bits <= 16; ++bits)
                packs = packs
                        && ct::chkAlgoWidth(quint8(algo), quint8(bits)) == v2_chk_algo_width(algo, bits)
                        && ct::chkAlgo(ct::chkAlgoWidth(quint8(algo), quint8(bits))) == algo;
        for (unsigned aw = 0; aw < 256; ++aw)
            packs = packs && ct::chkWidth(quint8(aw)) == v2_chk_width(aw);
        CHECK(packs, "an algorithm and its width packed and read as the unit does (0: 8 bits)");
    }
    {
        // The unit's record is three runs of the Manager's: its first 18 bytes,
        // the eight element values from 25, then the rule's six from 40.
        const unsigned base = unsigned(ct::V2_CRC8_BYTES + ct::V2_CRC8_VALUES_BYTES);
        const unsigned at[5] = {
            unsigned(offsetof(ct::Crc8Config, algo_width)),
            unsigned(offsetof(ct::Crc8Config, poly_hi)),
            unsigned(offsetof(ct::Crc8Config, init_hi)),
            unsigned(offsetof(ct::Crc8Config, xor_hi)),
            unsigned(offsetof(ct::Crc8Config, start_bit)),
        };
        bool same = true;
        for (int i = 0; i < 5; ++i)
            same = same && at[i] - unsigned(ct::V2_CRC8_RULE_AT) + base == v2_crc8_rule_offsets[i];
        CHECK(same && v2_crc8_rule_offsets[0] == 26u,
              "the checksum rule's six bytes: 26 on in the unit's record, 40 on in the Manager's");
    }

    CHECK(sizeof(ct::ControlCanPayload) == v2_control_can[0]
              && offsetof(ct::ControlCanPayload, idle_ms) == v2_control_can[1]
              && v2_control_can[1] == unsigned(ct::CONTROL_CAN_V1_BYTES),
          "the bus setup: 13 bytes, the idle time after the 11 every other unit takes");
    CHECK(unsigned(ct::DEVCH_ASLEEP) == v2_sleep_devch[0]
              && unsigned(ct::DEVCH_BUS_IDLE_BASE) == v2_sleep_devch[1]
              && unsigned(ct::DEVCH_EXT_END) == v2_sleep_devch[2]
              && unsigned(ct::DEVCH_EXT_COUNT) == v2_sleep_devch[3]
              && unsigned(ct::DEVCH_SCRIPT_RUNNING) == v2_sleep_devch[4]
              && sizeof(ct::DeviceChannelsExtConfig) == 2u * v2_sleep_devch[3],
          "Device Asleep, the three idle times and Device Script Running, the extended list's "
          "last five");

    CHECK(ct::CAPACITY_CAN_TX_MODES == v2_gateway_can[0]
              && ct::CAPACITY_CAN_ALIVE_COUNTERS == v2_gateway_can[1]
              && ct::CAPACITY_CAN_RX_ID_MASK == v2_gateway_can[2]
              && ct::CAPACITY_CAN_BUS_SLEEP == v2_gateway_can[3]
              && ct::CAPACITY_CAN_FD_CLASSIC_DROP == v2_gateway_can[4]
              && ct::CAPACITY_CRC8_ALGORITHMS == v2_crc8_algorithms
              && ct::CAPACITY_DEVICE_EVENT_LOG == v2_device_event_log,
          "the report's flags");
    CHECK(offsetof(ct::CapacityExtension, ceiling_options) == v2_capacity_gateway_at[0]
              && offsetof(ct::CapacityExtension, device_features) == v2_capacity_gateway_at[1]
              && sizeof(ct::CapacityExtension) == v2_capacity_ext_size,
          "the options' ceiling and the device's features where the report has them");
    CHECK(ct::ARENA_MEASURE_MSG_OPTION == v2_gateway_measures[0]
              && ct::ARENA_MEASURE_MATH == v2_gateway_measures[1]
              && ct::ARENA_MEASURE_COUNT == v2_gateway_measures[2],
          "the two new measures");
    CHECK(ct::MATH_OP_RATE == int(v2_memory_ops[0]) && ct::MATH_OP_SLEW == int(v2_memory_ops[1])
              && ct::MATH_OP_HOLD == int(v2_memory_ops[2])
              && ct::MATH_OP_MAXHOLD == int(v2_memory_ops[3])
              && ct::MATH_OP_MINHOLD == int(v2_memory_ops[4])
              && ct::MATH_OP_COUNT_BEFORE_MEMORY == ct::MATH_OP_EMA + 1
              && ct::mathOpHasMemory(ct::MATH_OP_EMA) && ct::mathOpHasMemory(ct::MATH_OP_MINHOLD)
              && !ct::mathOpHasMemory(ct::MATH_OP_WRAP),
          "RATE, SLEW, HOLD, MAXHOLD and MINHOLD, after EMA");
    CHECK(ct::UDSFLAG_RESPONDER == v2_diag[0] && ct::MSGRX_DIAG_REQUEST == v2_diag[1]
              && ct::MSGTX_DIAG_RESPONSE == v2_diag[2]
              && ct::CAPACITY_CAN_DIAG_RESPONDER == v2_diag[3]
              && offsetof(ct::UdsConfig, functional_msg) == v2_diag_functional_at
              && v2_diag_functional_at == v2_diag_pending_at && sizeof(ct::UdsConfig) == 82u,
          "the diagnostic responder: its record's flag, its functional address where P2* is, "
          "the two message flags and the report's");
    CHECK(ct::CAPACITY_CAN_UDS_REQUEST_CHANNELS == v2_uds_request_channels,
          "a UDS request's channels over its bytes: the report's flag");
    // The event log (2.1.0).
    CHECK(ct::CMD_READ_EVENT_LOG == v2_evlog_cmds[0] && ct::CMD_CLEAR_EVENT_LOG == v2_evlog_cmds[1]
              && unsigned(ct::EVLOG_READ_MAX) == v2_evlog_cmds[2],
          "the event log's commands and its page");
    {
        const unsigned kinds[13] = {
            ct::EVLOG_START,          ct::EVLOG_CLEARED,      ct::EVLOG_FIRMWARE,
            ct::EVLOG_CONFIG_SAVED,   ct::EVLOG_CONFIG_REFUSED, ct::EVLOG_BUS_OFF,
            ct::EVLOG_ERROR_PASSIVE,  ct::EVLOG_SUPPLY_LOW,   ct::EVLOG_SUPPLY_RESTORED,
            ct::EVLOG_SCRIPT_FAULT,   ct::EVLOG_ASLEEP,       ct::EVLOG_AWAKE,
            ct::EVLOG_KIND_COUNT,
        };
        bool same = true;
        for (int i = 0; i < 13; ++i)
            same = same && kinds[i] == v2_evlog_kinds[i];
        for (unsigned major : {1u, 2u, 15u})
            for (unsigned minor : {0u, 1u, 12u, 63u})
                for (unsigned patch : {0u, 9u, 63u})
                    same = same && ct::evlogVersion(int(major), int(minor), int(patch))
                                       == v2_evlog_version(major, minor, patch);
        CHECK(same, "the event log's kinds and its version's packing");
        const unsigned header[6] = {
            unsigned(sizeof(ct::EventLogHeader)),
            unsigned(offsetof(ct::EventLogHeader, held)),
            unsigned(offsetof(ct::EventLogHeader, capacity)),
            unsigned(offsetof(ct::EventLogHeader, first)),
            unsigned(offsetof(ct::EventLogHeader, boot)),
            unsigned(offsetof(ct::EventLogHeader, time_s)),
        };
        const unsigned record[8] = {
            unsigned(sizeof(ct::EventRecord)),
            unsigned(offsetof(ct::EventRecord, seq)),
            unsigned(offsetof(ct::EventRecord, time_s)),
            unsigned(offsetof(ct::EventRecord, boot)),
            unsigned(offsetof(ct::EventRecord, kind)),
            unsigned(offsetof(ct::EventRecord, bus)),
            unsigned(offsetof(ct::EventRecord, detail)),
            unsigned(offsetof(ct::EventRecord, check)),
        };
        bool layout = true;
        for (int i = 0; i < 6; ++i)
            layout = layout && header[i] == v2_evlog_header[i];
        for (int i = 0; i < 8; ++i)
            layout = layout && record[i] == v2_evlog_record[i];
        CHECK(layout, "the event log's header and records, field by field");
    }

    const QByteArray bytes(reinterpret_cast<const char *>(v2_capacity_report),
                           int(v2_capacity_report_size));
    ct::DeviceCapacity cap;
    CHECK(ct::parseCapacityReport(bytes, &cap) && cap.storeVersion == int(v2_store_version)
              && v2_store_version == 26u && ct::EXPECTED_STORE_VERSION_2 == 26,
          "the unit's report, at store v26");
    CHECK(cap.messageOptions() && cap.txModes() && cap.aliveCounters() && cap.rxIdMask()
              && cap.busSleep() && cap.fdClassicDrop() && cap.crc8Algorithms() && cap.memoryMaths()
              && cap.diagResponder() && cap.udsRequestChannels()
              && cap.itemSizeOf(ct::DeviceTable::MsgOptions) == int(v2_msgopt_size)
              && cap.limitOf(ct::DeviceTable::MsgOptions) > 0,
          "reads as every gateway function, and the options' table");
    // One cut short before the options' ceiling: a report from before them,
    // whatever its flags say, has no table to put them in.
    const int ext = int(sizeof(ct::CapacityReportHeader))
                    + int(v2_num_tables) * int(sizeof(ct::CapacityEntry));
    QByteArray before = bytes.left(ext + int(v2_capacity_gateway_at[0]));
    qToLittleEndian<quint16>(quint16(v2_capacity_gateway_at[0]), before.data() + ext);
    ct::DeviceCapacity older;
    CHECK(ct::parseCapacityReport(before, &older) && !older.messageOptions() && !older.txModes()
              && !older.aliveCounters() && !older.rxIdMask() && older.deviceFeatures == 0,
          "a report without the options' ceiling has no options, nor anything they carry");
    ct::DeviceCapacity back;
    CHECK(ct::DeviceCapacity::fromJson(cap.toJson(), &back) && back.sameTarget(cap)
              && back.txModes() && back.busSleep() && back.deviceFeatures == cap.deviceFeatures,
          "a document's target keeps them");
}

// PID controllers and table() in a script (firmware 2.1.0, store v26): what the
// Manager mirrors of them, against the 2.0 line's own headers — the commands,
// the table, the flags, the record field by field, and where the report keeps
// their ceiling and the measure their state takes the working memory by; the
// unit's own report read as running them, and one cut short before the ceiling
// as not; and TABLE's opcode, version and imm, the host VM's against the unit's.
void testPidAndScriptTables()
{
    std::printf("PID controllers and table() in a script (firmware 2.1.0, store v26)\n");
    CHECK(ct::CMD_WRITE_PID_CFG == v2_pid_cmds[0] && ct::CMD_READ_PID_CFG == v2_pid_cmds[1],
          "the PID controllers' commands");
    CHECK(unsigned(ct::DeviceTable::Pid) == v2_pid_table[0]
              && ct::DEVICE_TABLE_COUNT == int(v2_pid_table[2])
              && v2_pid_table[0] + 1u == v2_pid_table[2],
          "their table, the twentieth and last");
    CHECK(ct::PIDFLAG_ACTIVE == v2_pid_flags[0] && ct::PIDFLAG_D_ON_ERROR == v2_pid_flags[1],
          "PIDFLAG_*");
    {
        const unsigned at[21] = {
            unsigned(offsetof(ct::PidConfig, measure_idx)),
            unsigned(offsetof(ct::PidConfig, dest_signal_idx)),
            unsigned(offsetof(ct::PidConfig, setpoint_idx)),
            unsigned(offsetof(ct::PidConfig, kp_idx)),
            unsigned(offsetof(ct::PidConfig, ki_idx)),
            unsigned(offsetof(ct::PidConfig, kd_idx)),
            unsigned(offsetof(ct::PidConfig, ff_idx)),
            unsigned(offsetof(ct::PidConfig, enable_idx)),
            unsigned(offsetof(ct::PidConfig, track_idx)),
            unsigned(offsetof(ct::PidConfig, reset_idx)),
            unsigned(offsetof(ct::PidConfig, setpoint)),
            unsigned(offsetof(ct::PidConfig, kp)),
            unsigned(offsetof(ct::PidConfig, ki)),
            unsigned(offsetof(ct::PidConfig, kd)),
            unsigned(offsetof(ct::PidConfig, out_min)),
            unsigned(offsetof(ct::PidConfig, out_max)),
            unsigned(offsetof(ct::PidConfig, i_min)),
            unsigned(offsetof(ct::PidConfig, i_max)),
            unsigned(offsetof(ct::PidConfig, d_filter_s)),
            unsigned(offsetof(ct::PidConfig, deadband)),
            unsigned(offsetof(ct::PidConfig, flags)),
        };
        bool same = sizeof(ct::PidConfig) == v2_pid_size && v2_pid_size == 64u;
        for (int i = 0; i < 21; ++i)
            same = same && at[i] == v2_pid_offsets[i];
        CHECK(same, "PidConfig: 64 bytes, field by field");
    }
    CHECK(offsetof(ct::CapacityExtension, ceiling_pid) == v2_pid_report[0]
              && offsetof(ct::CapacityExtension, pid_reserved) == v2_pid_report[1]
              && offsetof(ct::CapacityExtension, device_features) < v2_pid_report[0]
              && sizeof(ct::CapacityExtension) == v2_capacity_ext_size && v2_capacity_ext_size == 340u,
          "their ceiling after the device's features, where the report has it");
    CHECK(ct::ARENA_MEASURE_PID == v2_pid_report[2] && ct::ARENA_MEASURE_COUNT == v2_pid_report[3],
          "the measure their state takes the working memory by");

    // The unit's own report: their table at its default size, and its ceiling
    // as the report states it.
    const QByteArray bytes(reinterpret_cast<const char *>(v2_capacity_report),
                           int(v2_capacity_report_size));
    const int ext = int(sizeof(ct::CapacityReportHeader))
                    + int(v2_num_tables) * int(sizeof(ct::CapacityEntry));
    const int pid = int(ct::DeviceTable::Pid);
    const int ceiling = int(qFromLittleEndian<quint16>(bytes.constData() + ext + v2_pid_report[0]));
    ct::DeviceCapacity cap;
    CHECK(ct::parseCapacityReport(bytes, &cap) && cap.pidControllers()
              && cap.tables.size() == ct::DEVICE_TABLE_COUNT
              && cap.tables[pid].capacity == int(v2_pid_table[1])
              && cap.tables[pid].itemSize == int(sizeof(ct::PidConfig))
              && cap.limitOf(ct::DeviceTable::Pid) == ceiling && ceiling > int(v2_pid_table[1]),
          "the unit's report: their table at its default size, and the most a plan may declare");
    // One cut short before the ceiling: a report from before them has no table
    // to put them in, and keeps everything before it.
    QByteArray before = bytes.left(ext + int(v2_pid_report[0]));
    qToLittleEndian<quint16>(quint16(v2_pid_report[0]), before.data() + ext);
    ct::DeviceCapacity older;
    CHECK(ct::parseCapacityReport(before, &older) && !older.pidControllers()
              && older.messageOptions() && older.scriptTables()
              && older.deviceFeatures == cap.deviceFeatures,
          "a report without their ceiling has none, and keeps what comes before it");
    ct::DeviceCapacity back;
    CHECK(ct::DeviceCapacity::fromJson(cap.toJson(), &back) && back.pidControllers()
              && back.scriptTables() && back.sameTarget(cap),
          "a document's target keeps both");
    CHECK(!ct::DeviceCapacity::builtIn().pidControllers()
              && !ct::DeviceCapacity::builtIn().scriptTables(),
          "a CAN Triple runs neither");

    // TABLE: the host VM's opcode, version and imm against the unit's.
    CHECK(unsigned(SCRIPT_OP_TABLE) == v2_script_table[0] && v2_script_table[0] == 0x4Bu,
          "TABLE is the unit's 0x4B");
    CHECK(SCRIPT_VERSION_TABLES == v2_script_table[1]
              && unsigned(ct::SCRIPT_VERSION_WITH_TABLES) == v2_script_table[1]
              && v2_script_table[1] == v2_script_version,
          "the bytecode version that brought it, the one the unit reports");
    CHECK(SCRIPT_TABLE_IMM(0x1234u, 0x3Fu) == v2_script_table[2]
              && SCRIPT_TABLE_INDEX(v2_script_table[2]) == 0x1234u
              && SCRIPT_TABLE_Z(v2_script_table[2]) == 0x3Fu,
          "its imm: the table's row above the Z input's register");
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    testMirror();
    testStatusRead();
    testConfirm();
    testImages();
    testCapacityReport();
    testScriptCostModel();
    testCrc8Features();
    testCanFeatures();
    testLabelStore();
    testDeviceSettings();
    testUsbMode();
    testStoredProject();
    testBuildFlags();
    testPlanMirror();
    testRetainedChannels();
    testUnitsAndValueNames();
    testTxQueues();
    testLookupTables();
    testMathOps();
    testGateway();
    testPidAndScriptTables();
    if (fails == 0)
        std::printf("test_firmware_v2: all checks passed\n");
    else
        std::printf("test_firmware_v2: %d check(s) FAILED\n", fails);
    return fails == 0 ? 0 : 1;
}
