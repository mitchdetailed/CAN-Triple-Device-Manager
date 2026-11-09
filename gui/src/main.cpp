#include <QApplication>
#include <QCommandLineParser>
#include <QCommandLinkButton>
#include <QCursor>
#include <QDir>
#include <QFile>
#include <QIcon>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpression>
#include <QScreen>
#include <QStyle>
#include <QTabWidget>
#include <QTableWidget>
#include <QTimer>
#include <QTreeWidget>

#include <cmath>

#include "model/bundled_firmware.h"
#include "model/configuration.h"
#include "model/plot_history.h"
#include "model/user_paths.h"
#include "protocol/device_link.h"
#include "protocol/device_session.h"
#include "ui/access_passwords_dialog.h"
#include "ui/add_channel_dialog.h"
#include "ui/axis_setup_dialog.h"
#include "ui/can_viewer_dialog.h"
#include "ui/communications_dialog.h"
#include "ui/conditions_dialog.h"
#include "ui/connection_settings_dialog.h"
#include "ui/constants_dialog.h"
#include "ui/counters_dialog.h"
#include "ui/edit_channel_dialog.h"
#include "ui/event_log_dialog.h"
#include "ui/field_widths.h"
#include "ui/firmware_license_dialog.h"
#include "ui/firmware_update_dialog.h"
#include "ui/help_window.h"
#include "ui/input_audit.h"
#include "ui/integrators_dialog.h"
#include "ui/led_brightness_dialog.h"
#include "ui/live_plot_dialog.h"
#include "ui/main_window.h"
#include "ui/math_dialog.h"
#include "ui/monitor_channel_select_dialog.h"
#include "ui/monitor_channels_dialog.h"
#include "ui/obd_answers_dialog.h"
#include "ui/options_dialog.h"
#include "ui/pid_controllers_dialog.h"
#include "ui/secure_builder_dialog.h"
#include "ui/timers_dialog.h"
#include "ui/usb_mode_dialog.h"
#include "ui/wheel_guard.h"
#include "ui/script_editor_dialog.h"
#include "ui/section_editor_dialog.h"
#include "ui/select_channel_dialog.h"
#include "ui/tables_dialog.h"
#include "ui/target_firmware_dialog.h"
#include "ui/theme.h"
#include "ui/window_memory.h"

// The version has exactly one source: the project() call in CMakeLists.txt,
// which passes ${PROJECT_VERSION} down as -DCT_APP_VERSION. Nothing here (or
// in the installer, or in the About box) may hardcode a second copy. The
// fallback below only exists so an IDE or hand-rolled compile without the
// define still builds; it is deliberately not a plausible release number, so
// a build that lost the define is obvious rather than quietly mislabelled.
#ifndef CT_APP_VERSION
#define CT_APP_VERSION "0.0.0-dev"
#endif

namespace {

// --hidden, with --screenshots: Qt::WA_DontShowOnScreen on every window as it
// is polished, which is before its first show. show() still lays the window
// out, sizes and polishes it, but the platform never draws it — so the helper
// can run on the real Windows platform (its fonts, its display scaling, the
// native style's own metrics) while the PC is in use. The minimal platform
// has fonts too, but not Windows' theme data: without it the Windows 11 style
// sizes a list box with no room for its arrow, which no user ever sees.
class HiddenWindows : public QObject
{
public:
    using QObject::QObject;

protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (event->type() == QEvent::Polish)
            if (auto *w = qobject_cast<QWidget *>(watched); w && w->isWindow())
                w->setAttribute(Qt::WA_DontShowOnScreen);
        return QObject::eventFilter(watched, event);
    }
};

// Dev helper (--screenshots <dir>): renders the main dialogs with sample data
// and saves PNGs, for checking layout against the reference screenshots.
void saveScreenshots(const QString &dir)
{
    QDir().mkpath(dir);
    ct::Configuration config;

    // Channels are all user-created now — seed the two the sample rows use.
    ct::Channel rpmCh;
    rpmCh.name = QStringLiteral("Engine RPM");
    rpmCh.unit = QStringLiteral("rpm");
    rpmCh.quantity = QStringLiteral("Rotational Speed");
    rpmCh.dataType = QStringLiteral("u16");
    rpmCh.minValue = 0;
    rpmCh.maxValue = 20000;
    rpmCh.userDefined = true;
    config.catalog().addOrUpdateUserChannel(rpmCh);
    ct::Channel tempCh;
    tempCh.name = QStringLiteral("Engine Temperature");
    tempCh.unit = QStringLiteral("C");
    tempCh.quantity = QStringLiteral("Temperature");
    tempCh.dataType = QStringLiteral("s16");
    tempCh.baseResolution = 0.1;
    tempCh.decimalPlaces = 1;
    tempCh.minValue = -50;
    tempCh.maxValue = 250;
    tempCh.userDefined = true;
    config.catalog().addOrUpdateUserChannel(tempCh);
    // In the catalogue but written by nothing — shows the input picker's
    // ungenerated case and the output picker's clean case.
    ct::Channel orphanCh;
    orphanCh.name = QStringLiteral("Oil Pressure");
    orphanCh.unit = QStringLiteral("kPa");
    orphanCh.quantity = QStringLiteral("Pressure and Stress");
    orphanCh.dataType = QStringLiteral("u16");
    orphanCh.minValue = 0;
    orphanCh.maxValue = 1000;
    orphanCh.userDefined = true;
    config.catalog().addOrUpdateUserChannel(orphanCh);

    ct::CommsSection section;
    section.name = QStringLiteral("Receive 0x640");
    section.device = ct::SectionDevice::ReceiveMessage;
    section.alignment = ct::SectionAlignment::WordSwap; // Intel start bits
    section.baseAddress = 0x640;
    ct::CommsChannelRow row;
    row.channelName = QStringLiteral("Engine RPM");
    row.startBit = 0;
    row.bitLength = 16;
    row.dbcFactor = 1.0;
    section.rows.append(row);
    ct::CommsChannelRow row2;
    row2.channelName = QStringLiteral("Engine Temperature");
    row2.startBit = 16;
    row2.bitLength = 16;
    row2.dbcType = int(ct::DbcType::Signed);
    row2.dbcFactor = 0.1;
    row2.dbcOffset = -40.0;
    section.rows.append(row2);
    config.bus[0].sections.append(section);

    ct::ConditionRow cond;
    cond.setTerms[0].aChannel = QStringLiteral("Engine Temperature");
    cond.setTerms[0].op = 4; // >
    cond.setTerms[0].bConst = 100;
    cond.resetTerms[0].aChannel = QStringLiteral("Engine Temperature");
    cond.resetTerms[0].op = 3; // <=
    cond.resetTerms[0].bConst = 100;
    cond.outputChannel = QStringLiteral("Engine Hot");
    config.conditionRows.append(cond);

    // Every window shot is also measured: is each input field wide enough for
    // the values it holds? One line per field in input_audit.tsv (input_audit.h).
    const QString auditFile = dir + QStringLiteral("/input_audit.tsv");
    QFile::remove(auditFile);
    // Each tab page the measurement opens is grabbed as <name>_tab_<page>.png.
    auto audit = [auditFile, &dir](QWidget *widget, const QString &name) {
        const auto page = [&](const QString &title) {
            QString file = title;
            file.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9]+")), QStringLiteral("_"));
            widget->grab().save(QStringLiteral("%1/%2_tab_%3.png").arg(dir, name, file.toLower()));
        };
        ct::input_audit::write(auditFile, ct::input_audit::measure(widget, name, page));
    };
    auto grab = [&dir, &audit](QWidget *widget, const QString &name) {
        widget->show();
        QApplication::processEvents();
        widget->grab().save(QStringLiteral("%1/%2.png").arg(dir, name));
        audit(widget, name);
        widget->hide();
    };
    // A dialog a button opens with exec() — a list's Add… or Change… — grabbed
    // and measured from inside its exec(), then closed.
    auto grabModal = [&dir, &audit](QAbstractButton *button, const QString &name) {
        if (!button || !button->isEnabled())
            return;
        QTimer::singleShot(300, [&dir, &audit, name]() {
            if (auto *modal = qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
                modal->grab().save(QStringLiteral("%1/%2.png").arg(dir, name));
                audit(modal, name);
                modal->reject();
            }
        });
        button->click();
    };
    auto buttonIn = [](QWidget *dialog, const QString &text) -> QPushButton * {
        for (QPushButton *b : dialog->findChildren<QPushButton *>())
            if (b->text() == text)
                return b;
        return nullptr;
    };

    ct::MainWindow window;
    window.resize(1100, 700);
    grab(&window, QStringLiteral("main_window"));

    // The same window with a new document from the start page, for the status
    // bar's word on its target: a CAN Triple 2.0 one where that firmware is
    // installed beside the program, the original otherwise (the 2.0's link
    // would put up a box saying why, which nothing here would close).
    const QString newLink = ct::bundledTarget(ct::BoardFamily::CanTriple2)
                                ? QStringLiteral("New CAN Triple 2.0 Configuration")
                                : QStringLiteral("New CAN Triple Configuration");
    for (QCommandLinkButton *link : window.findChildren<QCommandLinkButton *>())
        if (link->text() == newLink)
            link->click();
    grab(&window, QStringLiteral("main_window_document"));

    ct::CommunicationsDialog comms(&config);
    grab(&comms, QStringLiteral("communications_setup"));

    // Section 0 of bus 0 — the copy appended above. The document is
    // authoritative here, so no live patch.
    ct::SectionEditorDialog editor(&config, section, 0, {}, /*sectionIndex=*/0);
    grab(&editor, QStringLiteral("section_editor"));

    // A Transmit CRC8 on its CRC8 tab, targeting a CAN Triple 2.0: a 64-byte
    // CAN FD recipe using the two element types only a 2.0 runs.
    ct::Configuration fdConfig;
    ct::DeviceCapacity cap20 = ct::DeviceCapacity::builtIn();
    cap20.crc8Features = ct::CAPACITY_CRC8_WHOLE_ID | ct::CAPACITY_CRC8_DATA_RUNS;
    cap20.tables[int(ct::DeviceTable::Crc8)].capacity = 100;
    cap20.reported = true;
    cap20.labelBytes = 32; // names kept apart: what makes it read as a 2.0
    cap20.label = QStringLiteral("a CAN Triple 2.0");
    fdConfig.setCapacity(cap20);
    fdConfig.bus[0].enabled = true;
    fdConfig.bus[0].rateKbps = 500;
    fdConfig.bus[0].dataRateKbps = 2000;
    ct::Channel crcCh;
    crcCh.name = QStringLiteral("Frame CRC");
    crcCh.quantity = QStringLiteral("Raw");
    crcCh.dataType = QStringLiteral("u8");
    crcCh.minValue = 0;
    crcCh.maxValue = 255;
    crcCh.userDefined = true;
    fdConfig.catalog().addOrUpdateUserChannel(crcCh);
    ct::CommsSection crcSection;
    crcSection.name = QStringLiteral("FD Stamped");
    crcSection.device = ct::SectionDevice::TransmitCrc8;
    crcSection.fd = true;
    crcSection.extended = true;
    crcSection.baseAddress = 0x18DAF110;
    crcSection.messageLengthBytes = 64;
    crcSection.crcChannel = crcCh.name;
    crcSection.crcByteLocation = 0;
    crcSection.crcPolynomial = 0x2F;
    crcSection.crcInitValue = 0xFF;
    crcSection.crcFinalXor = 0xFF;
    ct::CommsSection::CrcElement wholeId{ct::CommsSection::CrcElement::IdAll, 0};
    ct::CommsSection::CrcElement run{ct::CommsSection::CrcElement::DataRun, 63};
    run.last = 0;
    crcSection.crcElements = {wholeId, run, {ct::CommsSection::CrcElement::Raw, 0x5A}};
    fdConfig.bus[0].sections.append(crcSection);
    ct::SectionEditorDialog crcEditor(&fdConfig, crcSection, 0, {}, /*sectionIndex=*/0);
    if (auto *tabs = crcEditor.findChild<QTabWidget *>())
        for (int i = 0; i < tabs->count(); ++i)
            if (tabs->tabText(i) == QLatin1String("CRC8"))
                tabs->setCurrentIndex(i);
    grab(&crcEditor, QStringLiteral("section_editor_crc8"));

    // File > Target Firmware on that CAN Triple 2.0 document: the products,
    // the target, the tables. No unit: its link never opens.
    ct::DeviceLink noLink;
    ct::TargetFirmwareDialog targetDialog(&fdConfig, &noLink);
    grab(&targetDialog, QStringLiteral("target_firmware"));

    ct::AddChannelDialog add(&config, row2, section.alignment, 8, false);
    grab(&add, QStringLiteral("add_comms_channel"));

    // Both sides of the picker — they enforce opposite rules, so both are worth
    // eyeballing against the reference.
    ct::SelectChannelDialog selectOut(&config, ct::ChannelRole::Output);
    grab(&selectOut, QStringLiteral("select_channel_output"));

    ct::SelectChannelDialog selectIn(&config, ct::ChannelRole::Input);
    grab(&selectIn, QStringLiteral("select_channel_input"));

    ct::ConditionsDialog conditions(&config);
    grab(&conditions, QStringLiteral("conditions"));

    // Calculations > Tables on a CAN Triple 2.0 that keeps tables of any shape
    // (2.0.12): the list, then each table's editor as Change… opens it, grabbed
    // from inside its exec() and closed.
    ct::Configuration tableConfig;
    ct::DeviceCapacity cap2012 = cap20;
    cap2012.tables.resize(ct::DEVICE_TABLE_COUNT);
    cap2012.tables[int(ct::DeviceTable::TableDefs)] = {16, int(sizeof(ct::TableDef))};
    cap2012.tables[int(ct::DeviceTable::TableData)] = {256, int(sizeof(ct::TableChunk))};
    tableConfig.setCapacity(cap2012);
    tableConfig.catalog().addOrUpdateUserChannel(rpmCh);
    tableConfig.catalog().addOrUpdateUserChannel(tempCh);
    ct::Channel mapCh;
    mapCh.name = QStringLiteral("Manifold Pressure");
    mapCh.unit = QStringLiteral("kPa");
    mapCh.quantity = QStringLiteral("Pressure and Stress");
    mapCh.dataType = QStringLiteral("u16");
    mapCh.decimalPlaces = 1;
    mapCh.minValue = 0;
    mapCh.maxValue = 6553.5;
    mapCh.userDefined = true;
    tableConfig.catalog().addOrUpdateUserChannel(mapCh);
    ct::LookupTable fan;
    fan.outputChannel = QStringLiteral("Fan Duty");
    fan.dataType = QStringLiteral("u8");
    fan.x.channel = tempCh.name;
    for (int i = 0; i < 12; ++i) {
        fan.x.sites << 60 + 5 * i;
        fan.values << qMin(100, i * 10);
    }
    ct::LookupTable spark;
    spark.axes = 2;
    spark.outputChannel = QStringLiteral("Spark Advance");
    spark.dataType = QStringLiteral("s16");
    spark.decimalPlaces = 1;
    spark.x.channel = rpmCh.name;
    spark.y.channel = mapCh.name;
    spark.y.interp = true;
    for (int i = 0; i < 10; ++i)
        spark.x.sites << 1000 + 500 * i;
    for (int j = 0; j < 8; ++j)
        spark.y.sites << 20 + 12.5 * j;
    for (int j = 0; j < 8; ++j)
        for (int i = 0; i < 10; ++i)
            spark.values << 10 + 2.5 * i - 1.5 * j;
    // A 3-axis table: boost by RPM and throttle, a grid for each gear.
    ct::Channel tpsCh;
    tpsCh.name = QStringLiteral("Throttle Position");
    tpsCh.unit = QStringLiteral("%");
    tpsCh.dataType = QStringLiteral("u8");
    tpsCh.minValue = 0;
    tpsCh.maxValue = 100;
    tpsCh.userDefined = true;
    tableConfig.catalog().addOrUpdateUserChannel(tpsCh);
    ct::Channel gearCh;
    gearCh.name = QStringLiteral("Gear");
    gearCh.dataType = QStringLiteral("u8");
    gearCh.minValue = 0;
    gearCh.maxValue = 6;
    gearCh.userDefined = true;
    tableConfig.catalog().addOrUpdateUserChannel(gearCh);
    ct::LookupTable boost;
    boost.axes = 3;
    boost.outputChannel = QStringLiteral("Boost Target");
    boost.dataType = QStringLiteral("u16");
    boost.decimalPlaces = 1;
    boost.x.channel = rpmCh.name;
    boost.y.channel = tpsCh.name;
    boost.z.channel = gearCh.name;
    boost.z.interp = false;
    for (int i = 0; i < 8; ++i)
        boost.x.sites << 2000 + 750 * i;
    for (int j = 0; j < 5; ++j)
        boost.y.sites << 20 * j;
    for (int k = 0; k < 6; ++k)
        boost.z.sites << k + 1;
    for (int k = 0; k < 6; ++k)
        for (int j = 0; j < 5; ++j)
            for (int i = 0; i < 8; ++i)
                boost.values << 100 + 5.0 * i + 10.0 * j + 7.5 * k;
    tableConfig.tables << fan << spark << boost;
    // The outputs as an earlier OK registered them, typed in Edit Custom
    // Channel; Fan Duty's left out, as a table not yet OK'd.
    for (const ct::LookupTable &t : {spark, boost}) {
        ct::Channel out;
        out.name = t.outputChannel;
        out.dataType = t.dataType;
        out.decimalPlaces = t.decimalPlaces;
        out.minValue = -3276.8;
        out.maxValue = 6553.5;
        out.userDefined = true;
        tableConfig.catalog().addOrUpdateUserChannel(out);
    }
    ct::TablesDialog tablesList(&tableConfig);
    grab(&tablesList, QStringLiteral("tables"));
    tablesList.show();
    QApplication::processEvents();
    auto *tree = tablesList.findChild<QTreeWidget *>();
    QPushButton *change = nullptr;
    for (QPushButton *b : tablesList.findChildren<QPushButton *>())
        if (b->text() == QStringLiteral("Change…"))
            change = b;
    const QStringList editorShots = {QStringLiteral("lookup_table_1axis"),
                                     QStringLiteral("lookup_table_2axis"),
                                     QStringLiteral("lookup_table_3axis")};
    for (int i = 0; tree && change && i < editorShots.size(); ++i) {
        tree->setCurrentItem(tree->topLevelItem(i));
        // Both tabs: the inputs and output, then the table itself.
        QTimer::singleShot(300, [&dir, &audit, name = editorShots[i]]() {
            if (auto *editor = qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
                editor->grab().save(QStringLiteral("%1/%2.png").arg(dir, name));
                if (auto *tabs = editor->findChild<QTabWidget *>()) {
                    tabs->setCurrentIndex(1);
                    QApplication::processEvents();
                    editor->grab().save(QStringLiteral("%1/%2_table.png").arg(dir, name));
                    tabs->setCurrentIndex(0);
                }
                audit(editor, name);
                editor->reject();
            }
        });
        change->click();
    }
    // Invert… on the 2-axis table: what it reads back and the sites.
    if (auto *invert = tablesList.findChild<QPushButton *>(QStringLiteral("invert")); tree && invert) {
        tree->setCurrentItem(tree->topLevelItem(1));
        QTimer::singleShot(300, [&dir, &audit]() {
            if (auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
                dialog->grab().save(QStringLiteral("%1/invert_table.png").arg(dir));
                audit(dialog, QStringLiteral("invert_table"));
                dialog->reject();
            }
        });
        invert->click();
    }
    tablesList.hide();

    // Calculations > Math Channels on a CAN Triple 2.0 that runs averages
    // (2.0.12): the list, and an average's editor as Change… opens it.
    ct::DeviceCapacity capEma = cap2012;
    capEma.mathOps = ct::MATH_OP_COUNT;
    tableConfig.setCapacity(capEma);
    ct::MathRow smooth;
    smooth.op = ct::MATH_OP_EMA;
    smooth.aChannel = mapCh.name;
    smooth.bConst = 0.2;
    smooth.destChannel = QStringLiteral("MAP Smoothed");
    ct::MathRow sum;
    sum.aChannel = rpmCh.name;
    sum.bConst = 100;
    sum.destChannel = QStringLiteral("RPM Offset");
    tableConfig.mathRows << sum << smooth;
    ct::MathDialog mathList(&tableConfig);
    grab(&mathList, QStringLiteral("math"));
    mathList.show();
    QApplication::processEvents();
    if (auto *mathTree = mathList.findChild<QTreeWidget *>()) {
        mathTree->setCurrentItem(mathTree->topLevelItem(1));
        for (QPushButton *b : mathList.findChildren<QPushButton *>())
            if (b->text() == QStringLiteral("Change…")) {
                QTimer::singleShot(300, [&dir, &audit]() {
                    if (auto *editor = qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
                        editor->grab().save(QStringLiteral("%1/math_row_ema.png").arg(dir));
                        audit(editor, QStringLiteral("math_row_ema"));
                        editor->reject();
                    }
                });
                b->click();
                break;
            }
    }
    mathList.hide();

    // The device script's frame buffers on a CAN Triple 2.0 (2.0.12): a keypad
    // on CAN 1, a reply on CAN 2 sent by the script alone (Transmission:
    // Device Script), and the script editor with a keypad frame added and one
    // tick stepped, so the Frames panel shows the reply it sent.
    ct::Configuration frameConfig;
    ct::DeviceCapacity capFrames = capEma;
    capFrames.scriptVersion = 2;
    capFrames.scriptMaxLinks = 16;
    capFrames.scriptMaxDepth = 32;
    capFrames.scriptMaxSends = 8;
    capFrames.scriptFramePool = 8192;
    frameConfig.setCapacity(capFrames);
    for (const char *name : {"Keypad Cmd", "Reply Node"}) {
        ct::Channel ch;
        ch.name = QString::fromLatin1(name);
        ch.dataType = QStringLiteral("u8");
        ch.minValue = 0;
        ch.maxValue = 255;
        ch.userDefined = true;
        frameConfig.catalog().addOrUpdateUserChannel(ch);
    }
    frameConfig.bus[0].enabled = true;
    frameConfig.bus[1].enabled = true;
    ct::CommsSection keypad;
    keypad.name = QStringLiteral("Keypad Status");
    keypad.device = ct::SectionDevice::ReceiveMessage;
    keypad.alignment = ct::SectionAlignment::WordSwap;
    keypad.baseAddress = 0x123;
    keypad.messageLengthBytes = 8;
    ct::CommsChannelRow cmdRow;
    cmdRow.channelName = QStringLiteral("Keypad Cmd");
    cmdRow.bitLength = 8;
    keypad.rows.append(cmdRow);
    frameConfig.bus[0].sections.append(keypad);
    ct::CommsSection reply;
    reply.name = QStringLiteral("Keypad Reply");
    reply.device = ct::SectionDevice::TransmitMessage;
    reply.alignment = ct::SectionAlignment::WordSwap;
    reply.baseAddress = 0x456;
    reply.messageLengthBytes = 8;
    reply.scriptSent = true;
    ct::CommsChannelRow nodeRow;
    nodeRow.channelName = QStringLiteral("Reply Node");
    nodeRow.startBit = 16;
    nodeRow.bitLength = 8;
    reply.rows.append(nodeRow);
    frameConfig.bus[1].sections.append(reply);
    frameConfig.setScriptSource(QStringLiteral(
        "local keypad = buffer(\"Keypad Status\", 8)\n"
        "local reply = message(\"Keypad Reply\")\n"
        "\n"
        "function on_tick()\n"
        "    while count(keypad) > 0 do\n"
        "        local cmd = byte(keypad, 0)\n"
        "        local node = bits(keypad, 8, 7)\n"
        "        if cmd == 0x40 then\n"
        "            setByte(reply, 0, 0x43)\n"
        "            setByte(reply, 1, byte(keypad, 1))\n"
        "            setSig(\"Reply Node\", node)\n"
        "            send(reply)\n"
        "        end\n"
        "        pop(keypad)\n"
        "    end\n"
        "end\n"));
    ct::SectionEditorDialog replyEditor(&frameConfig, reply, 1, {}, /*sectionIndex=*/0);
    grab(&replyEditor, QStringLiteral("section_editor_script_sent"));

    ct::ScriptEditorDialog scriptEditor(frameConfig);
    scriptEditor.resize(1100, 800);
    auto scriptButton = [&scriptEditor](const QString &text) -> QPushButton * {
        for (QPushButton *b : scriptEditor.findChildren<QPushButton *>())
            if (b->text().remove(QLatin1Char('&')).startsWith(text))
                return b;
        return nullptr;
    };
    auto *framesTable = scriptEditor.findChild<QTableWidget *>(QStringLiteral("framesTable"));
    QPushButton *compile = scriptButton(QStringLiteral("Compile"));
    QPushButton *addFrame = scriptButton(QStringLiteral("Add Frame"));
    QPushButton *step = scriptButton(QStringLiteral("Step"));
    if (framesTable && compile && addFrame && step) {
        compile->click();
        if (framesTable->rowCount() > 0 && framesTable->item(0, 1)) {
            framesTable->item(0, 1)->setText(QStringLiteral("40 05 00"));
            framesTable->selectRow(0);
            addFrame->click();
            step->click();
        }
    }
    grab(&scriptEditor, QStringLiteral("script_editor_frames"));

    ct::EditChannelDialog edit(&config,
                               config.catalog().findByName(QStringLiteral("Engine Temperature")),
                               false);
    grab(&edit, QStringLiteral("edit_custom_channel"));

    // The Monitor Channels picker, with the sample catalogue split across its
    // two lists.
    ct::MonitorChannelSelectDialog select(QList<ct::Channel>{rpmCh, tempCh, orphanCh},
                                          QStringList{QStringLiteral("Engine Temperature")});
    grab(&select, QStringLiteral("select_monitor_channels"));

    // The gateway functions (a CAN Triple 2.0 from 2.1.0): a transmit message
    // sent On Change with a heartbeat, its Alive Counter tab, and OBD-II….
    ct::Configuration gatewayConfig;
    ct::DeviceCapacity cap21 = capEma;
    cap21.canFeatures |= ct::CAPACITY_CAN_UDS_REQUESTS | ct::CAPACITY_CAN_TX_MODES
                         | ct::CAPACITY_CAN_ALIVE_COUNTERS | ct::CAPACITY_CAN_RX_ID_MASK
                         | ct::CAPACITY_CAN_BUS_SLEEP | ct::CAPACITY_CAN_FD_CLASSIC_DROP
                         | ct::CAPACITY_CAN_DIAG_RESPONDER | ct::CAPACITY_CAN_UDS_REQUEST_CHANNELS;
    cap21.tables[int(ct::DeviceTable::MsgOptions)].capacity = 4094;
    cap21.tables[int(ct::DeviceTable::Uds)].capacity = 32;
    gatewayConfig.setCapacity(cap21);
    gatewayConfig.catalog().addOrUpdateUserChannel(rpmCh);
    gatewayConfig.catalog().addOrUpdateUserChannel(tempCh);
    gatewayConfig.bus[0].enabled = true;
    ct::CommsSection onChange;
    onChange.name = QStringLiteral("Dash Data");
    onChange.device = ct::SectionDevice::TransmitMessage;
    onChange.alignment = ct::SectionAlignment::WordSwap;
    onChange.baseAddress = 0x3E0;
    onChange.txMode = ct::CommsSection::TxMode::OnChange;
    onChange.txGapMs = 20;
    onChange.transmitRateHz = 1;
    onChange.counterEnabled = true;
    onChange.counterStartBit = 56;
    onChange.counterBits = 4;
    ct::CommsChannelRow dashRow;
    dashRow.channelName = QStringLiteral("Engine RPM");
    dashRow.bitLength = 16;
    onChange.rows.append(dashRow);
    gatewayConfig.bus[0].sections.append(onChange);
    ct::SectionEditorDialog gatewayEditor(&gatewayConfig, onChange, 0, {}, /*sectionIndex=*/0);
    grab(&gatewayEditor, QStringLiteral("section_editor_on_change"));
    if (auto *tabs = gatewayEditor.findChild<QTabWidget *>()) {
        for (int i = 0; i < tabs->count(); ++i)
            if (tabs->tabText(i) == QLatin1String("Alive Counter"))
                tabs->setCurrentIndex(i);
        grab(&gatewayEditor, QStringLiteral("section_editor_alive_counter"));
    }
    ct::ObdAnswersDialog obd(&gatewayConfig, 0);
    grab(&obd, QStringLiteral("obd_answers"));

    // Calculations > PID Controllers (2.1.0): a boost loop with a scheduled Ki
    // and an enable, the list and its editor as Change… opens it.
    ct::DeviceCapacity capPid = cap21;
    capPid.tables.resize(ct::DEVICE_TABLE_COUNT);
    capPid.tables[int(ct::DeviceTable::Pid)].capacity = 16;
    capPid.tables[int(ct::DeviceTable::Pid)].itemSize = int(sizeof(ct::PidConfig));
    gatewayConfig.setCapacity(capPid);
    for (const char *name : {"Boost", "Boost Target", "Wastegate Duty", "Boost Ki", "Boost Control On"}) {
        ct::Channel ch;
        ch.name = QString::fromLatin1(name);
        ch.dataType = QStringLiteral("float");
        ch.minValue = -1e6;
        ch.maxValue = 1e6;
        ch.userDefined = true;
        gatewayConfig.catalog().addOrUpdateUserChannel(ch);
    }
    ct::PidRow boostLoop;
    boostLoop.outputChannel = QStringLiteral("Wastegate Duty");
    boostLoop.measureChannel = QStringLiteral("Boost");
    boostLoop.setpointIsChannel = true;
    boostLoop.setpointChannel = QStringLiteral("Boost Target");
    boostLoop.kp = 2.5;
    boostLoop.kiIsChannel = true;
    boostLoop.kiChannel = QStringLiteral("Boost Ki");
    boostLoop.kd = 0.05;
    boostLoop.derivativeFilter = 0.03;
    boostLoop.enableChannel = QStringLiteral("Boost Control On");
    ct::PidRow idle;
    idle.outputChannel = QStringLiteral("Idle Valve");
    idle.measureChannel = QStringLiteral("Engine RPM");
    idle.setpointValue = 850;
    idle.kp = 0.02;
    idle.ki = 0.05;
    idle.outMax = 60;
    gatewayConfig.pidRows << boostLoop << idle;
    ct::PidControllersDialog pidList(&gatewayConfig);
    grab(&pidList, QStringLiteral("pid_controllers"));
    pidList.show();
    QApplication::processEvents();
    if (auto *pidTree = pidList.findChild<QTreeWidget *>()) {
        pidTree->setCurrentItem(pidTree->topLevelItem(0));
        for (QPushButton *b : pidList.findChildren<QPushButton *>())
            if (b->text() == QStringLiteral("Change…")) {
                QTimer::singleShot(300, [&dir, &audit]() {
                    if (auto *editor = qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
                        editor->grab().save(QStringLiteral("%1/pid_row.png").arg(dir));
                        audit(editor, QStringLiteral("pid_row"));
                        editor->reject();
                    }
                });
                b->click();
                break;
            }
    }
    pidList.hide();

    // The event log as a unit gives it: a start, a saved configuration, a
    // bus-off and a dip in the supply.
    ct::device_session::EventLogState log;
    log.supported = true;
    log.header.capacity = 128;
    log.header.boot = 7;
    log.header.time_s = 5400;
    const auto record = [&log](quint32 seq, quint16 boot, quint32 time, quint8 kind, quint8 bus,
                               quint16 detail) {
        ct::EventRecord r{};
        r.seq = seq;
        r.boot = boot;
        r.time_s = time;
        r.kind = kind;
        r.bus = bus;
        r.detail = detail;
        log.records.append(r);
    };
    record(41, 6, 0, ct::EVLOG_START, 0, ct::RESET_REASON_POWER_ON);
    record(42, 6, 95, ct::EVLOG_CONFIG_SAVED, 0, 12);
    record(43, 6, 3600, ct::EVLOG_SUPPLY_LOW, 0, 742);
    record(44, 6, 3601, ct::EVLOG_SUPPLY_RESTORED, 0, 655);
    record(45, 7, 0, ct::EVLOG_START, 0, ct::RESET_REASON_BROWNOUT);
    record(46, 7, 1800, ct::EVLOG_BUS_OFF, 2, 3);
    log.header.held = quint16(log.records.size());
    log.header.first = 41;
    ct::EventLogDialog eventLog(nullptr, log);
    eventLog.resize(760, 360);
    grab(&eventLog, QStringLiteral("event_log"));

    // Live Plot's lanes over a minute of made-up readings.
    ct::PlotHistory history;
    history.setSeries(QStringList{QStringLiteral("Engine RPM"), QStringLiteral("Engine Temperature"),
                                  QStringLiteral("Engine Hot")});
    history.setWindowMs(30000);
    for (int ms = 0; ms <= 60000; ms += 20) {
        const double t = ms / 1000.0;
        history.append(0, ms, 2500.0 + 1500.0 * std::sin(t * 0.7) + 300.0 * std::sin(t * 5.1));
        history.append(1, ms, 88.0 + t * 0.25);
        history.append(2, ms, (88.0 + t * 0.25) > 100.0 ? 1.0 : 0.0);
    }
    ct::LivePlotWidget plot(&history);
    plot.setLaneInfo(QStringList{QStringLiteral("rpm"), QStringLiteral("C"), QString()},
                     QList<int>{0, 1, 0});
    plot.resize(820, 420);
    grab(&plot, QStringLiteral("live_plot"));

    // Every other window with an input field, so the measurement reaches them
    // all (input_audit.h): the calculation lists' editors as Add… opens them,
    // the section kinds not shot above, Add Channel's transmit side, a lookup
    // table's axis, and the unit's own dialogs. There is no unit: a dialog
    // that wants one may put up a box saying so, which this closes.
    QTimer boxCloser;
    QObject::connect(&boxCloser, &QTimer::timeout, [] {
        if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
            box->reject();
    });
    boxCloser.start(200);
    auto addEditor = [&grabModal, &buttonIn](QDialog *list, const QString &name) {
        list->show();
        QApplication::processEvents();
        grabModal(buttonIn(list, QStringLiteral("Add…")), name);
        list->hide();
    };
    ct::CountersDialog counters(&config);
    addEditor(&counters, QStringLiteral("counter_row"));
    ct::TimersDialog timers(&config);
    addEditor(&timers, QStringLiteral("timer_row"));
    ct::IntegratorsDialog integrators(&config);
    addEditor(&integrators, QStringLiteral("integrator_row"));
    ct::ConstantsDialog constants(&config);
    addEditor(&constants, QStringLiteral("constant_row"));
    ct::ConditionsDialog conditionRows(&config);
    addEditor(&conditionRows, QStringLiteral("condition_row"));
    ct::MathDialog mathRows(&tableConfig);
    addEditor(&mathRows, QStringLiteral("math_row"));
    ct::PidControllersDialog pidRows(&gatewayConfig);
    addEditor(&pidRows, QStringLiteral("pid_row_new"));

    ct::CommsSection relay;
    relay.name = QStringLiteral("Relay 0x700");
    relay.device = ct::SectionDevice::MessageRelay;
    relay.baseAddress = 0x700;
    gatewayConfig.bus[0].sections.append(relay);
    ct::SectionEditorDialog relayEditor(&gatewayConfig, relay, 0, {},
                                        int(gatewayConfig.bus[0].sections.size()) - 1);
    grab(&relayEditor, QStringLiteral("section_editor_relay"));
    ct::CommsSection uds;
    uds.name = QStringLiteral("ECU Coolant");
    uds.device = ct::SectionDevice::UdsRequest;
    uds.baseAddress = 0x7E0;
    gatewayConfig.bus[0].sections.append(uds);
    ct::SectionEditorDialog udsEditor(&gatewayConfig, uds, 0, {},
                                      int(gatewayConfig.bus[0].sections.size()) - 1);
    grab(&udsEditor, QStringLiteral("section_editor_uds"));
    ct::CommsSection onRequest = onChange;
    onRequest.name = QStringLiteral("Diag Answer");
    onRequest.txMode = ct::CommsSection::TxMode::OnRequest;
    gatewayConfig.bus[0].sections.append(onRequest);
    ct::SectionEditorDialog requestEditor(&gatewayConfig, onRequest, 0, {},
                                          int(gatewayConfig.bus[0].sections.size()) - 1);
    grab(&requestEditor, QStringLiteral("section_editor_on_request"));

    ct::AddChannelDialog addTransmit(&config, row2, section.alignment, 8, true);
    grab(&addTransmit, QStringLiteral("add_comms_channel_transmit"));

    ct::AxisSetupDialog::Axis axis;
    axis.title = QStringLiteral("X Axis");
    axis.channel = rpmCh.name;
    axis.sites = {1000, 1500, 2000, 2500, 3000, 3500, 4000, 4500};
    ct::AxisSetupDialog axisDialog(&tableConfig, axis, {});
    grab(&axisDialog, QStringLiteral("axis_setup"));

    ct::MonitorChannelsDialog monitor(&noLink, &config);
    grab(&monitor, QStringLiteral("monitor_channels"));
    ct::CanViewerDialog viewer(&noLink);
    grab(&viewer, QStringLiteral("can_viewer"));
    ct::ConnectionSettingsDialog connection(&noLink);
    grab(&connection, QStringLiteral("connection_settings"));
    ct::LedBrightnessDialog led(&noLink, ct::DeviceSettings{});
    grab(&led, QStringLiteral("led_brightness"));
    ct::device_session::UsbModeInfo usbInfo;
    usbInfo.supported = true;
    ct::UsbModeDialog usb(&noLink, usbInfo, {});
    grab(&usb, QStringLiteral("usb_mode"));
    ct::AccessPasswordsDialog passwords(&noLink, &config);
    grab(&passwords, QStringLiteral("access_passwords"));
    ct::FirmwareUpdateDialog update(&noLink);
    grab(&update, QStringLiteral("firmware_update"));
    ct::FirmwareLicenseDialog license(&noLink, [] { return false; });
    grab(&license, QStringLiteral("firmware_license"));
    ct::SecureBuilderDialog builder{QString()};
    grab(&builder, QStringLiteral("secure_builder"));
    ct::OptionsDialog options;
    grab(&options, QStringLiteral("options"));
    boxCloser.stop();

    // The manual, on a page with tables, notes and warnings: the help is in
    // the theme too (help_style.h).
    ct::HelpWindow help;
    help.resize(1100, 800);
    help.showPage(QStringLiteral("communications.html"));
    grab(&help, QStringLiteral("help"));
}

} // namespace

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    // The wheel must never edit a numeric field just because the pointer is
    // over one — see wheel_guard.h. Installed on the application so it covers
    // every dialog, including ones added later and the table cell editors.
    app.installEventFilter(new ct::WheelGuard(&app));
    // And every number field and list box is wide enough for its values, and
    // no number field has up/down arrows — see field_widths.h. Same reach:
    // every field, now and later, before it is first measured.
    app.installEventFilter(new ct::FieldWidths(&app));
    // These two decide where the program keeps its own state, and nothing else:
    // QSettings lands in HKCU\Software\<organization>\<application>, and the
    // help engine's writable copy of the manual in
    // %APPDATA%\<organization>\<application>\help. Changing either MOVES that
    // state rather than migrating it, so they are not free to edit once a
    // release is in the field.
    QCoreApplication::setOrganizationName(QStringLiteral("Minton Performance"));
    QCoreApplication::setApplicationName(QStringLiteral("CAN Triple Device Manager"));
    QCoreApplication::setApplicationVersion(QStringLiteral(CT_APP_VERSION));

    // Every window and dialog inherits this one, which is why it is set on the
    // application rather than on the main window. All seven embedded sizes go
    // in: a title bar, the taskbar button and Alt-Tab each ask for a different
    // one, and QIcon then picks real artwork instead of rescaling a single
    // bitmap. 24 earns its place because that is the small-icon metric at 150%
    // display scaling. (The icon Explorer draws on the .exe is a different
    // thing entirely — that comes from the PE resource built by
    // resources/app.rc.)
    QIcon appIcon;
    for (int size : {16, 24, 32, 48, 64, 128, 256})
        appIcon.addFile(QStringLiteral(":/icons/icon_%1.png").arg(size));
    QApplication::setWindowIcon(appIcon);

    QCommandLineParser parser;
    const QCommandLineOption screenshotOption(QStringLiteral("screenshots"),
                                              QStringLiteral("Save dialog screenshots and exit"),
                                              QStringLiteral("dir"));
    parser.addOption(screenshotOption);
    // One run in a theme without keeping it: for screenshots of each, and for
    // support to see what a customer sees.
    const QCommandLineOption themeOption(
        QStringLiteral("theme"),
        QStringLiteral("Draw this run in a theme: windows, light, dark, midnight-blue or "
                       "carbon-red"),
        QStringLiteral("name"));
    parser.addOption(themeOption);
    const QCommandLineOption hiddenOption(
        QStringLiteral("hidden"),
        QStringLiteral("With --screenshots: lay out and grab every window without showing it"));
    parser.addOption(hiddenOption);
    parser.process(app);

    // Before the first window, so none is ever drawn in the wrong colours.
    // Screenshots are the plain program unless a theme is named.
    if (parser.isSet(themeOption))
        ct::applyTheme(ct::themeFromKey(parser.value(themeOption)));
    else if (!parser.isSet(screenshotOption))
        ct::applyTheme(ct::savedTheme());

    if (parser.isSet(screenshotOption)) {
        if (parser.isSet(hiddenOption))
            app.installEventFilter(new HiddenWindows(&app));
        saveScreenshots(parser.value(screenshotOption));
        return 0;
    }

    // Windows remember their size from here on — and only from here on: the
    // screenshot helper above shows and hides every dialog, and none of that
    // may be written down. See window_memory.h.
    ct::setWindowMemoryEnabled(true);
    // Into a file beside the program rather than this account's registry, so
    // the sizes are the machine's — see window_memory.h. Where the folder
    // cannot be written the registry stands in, silently.
    if (ct::ensureWritableDirectory(ct::settingsDirectory()))
        ct::setWindowMemoryFile(ct::settingsDirectory() + QStringLiteral("/windows.ini"));

    ct::MainWindow window;
    window.resize(1100, 700);
    // Every run after the first comes back exactly where it was left. The
    // first run centers on the screen under the cursor (the monitor the app
    // was launched from), falling back to the primary screen: Qt's default
    // placement can otherwise land the window off the visible area on
    // multi-monitor setups — it appears in the taskbar but nowhere on screen.
    if (!ct::rememberWindowGeometry(&window, QStringLiteral("main"))) {
        QScreen *screen = QGuiApplication::screenAt(QCursor::pos());
        if (!screen)
            screen = QGuiApplication::primaryScreen();
        if (screen)
            window.setGeometry(QStyle::alignedRect(Qt::LeftToRight, Qt::AlignCenter,
                                                   window.size(),
                                                   screen->availableGeometry()));
    }
    window.show();
    return app.exec();
}
