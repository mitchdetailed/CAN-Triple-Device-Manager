#include "target_firmware_dialog.h"
#include "theme.h"

#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLocale>
#include <QMessageBox>
#include <QPushButton>
#include <QTableWidget>
#include <QVBoxLayout>

#include "../model/bundled_firmware.h"
#include "../model/configuration.h"
#include "../model/device_mapper.h"
#include "../model/plan_budget.h"
#include "../model/target_features.h"
#include "../model/unit_target.h"
#include "../model/user_paths.h"
#include "../protocol/device_link.h"
#include "../protocol/device_session.h"
#include "../protocol/firmware_image.h"

namespace ct {

namespace {

// The tables a user can exhaust, in the order the menus present them. The
// 2x16 outputs and the 8x8 rows are derived from their definitions — one
// record per definition, eight rows per definition — and can never run out
// first, so listing them would be one more number saying the same thing.
const DeviceTable kRows[] = {
    DeviceTable::Messages,   DeviceTable::Signals,      DeviceTable::Math,
    DeviceTable::Conditions, DeviceTable::Counters,     DeviceTable::Timers,
    DeviceTable::Constants,  DeviceTable::Relays,       DeviceTable::Tables2x16Def,
    DeviceTable::Tables8x8Def, DeviceTable::Integrators, DeviceTable::Script,
    DeviceTable::Crc8,
};

} // namespace

TargetFirmwareDialog::TargetFirmwareDialog(Configuration *config, DeviceLink *link,
                                           QWidget *parent)
    : QDialog(parent)
    , m_config(config)
    , m_link(link)
    , m_map([](const Configuration &c) { return mapToDevice(c); })
{
    setWindowTitle(tr("Target Firmware"));
    setMinimumWidth(520);

    auto *intro = new QLabel(
        tr("The firmware this configuration is sized against decides how many of each "
           "item it may hold, which Calculations are offered, and which of the CAN Triple "
           "2.0's features it may use. Make it for a CAN Triple 2.0 or an original CAN "
           "Triple, as the firmware installed with this Device Manager; or take the numbers "
           "from the connected device, from a firmware image you are about to install, or use "
           "this program's built-in numbers (what every firmware before 1.0.10 holds)."),
        this);
    intro->setWordWrap(true);

    m_targetLabel = new QLabel(this);
    m_targetLabel->setWordWrap(true);

    // The two products, each as the firmware this Manager installs: what File >
    // New makes a document for. A product whose firmware is not beside the
    // program (a build no installer ran) says so when clicked.
    auto *products = new QHBoxLayout;
    products->addWidget(new QLabel(tr("Make it for:"), this));
    for (const BoardFamily family : {BoardFamily::CanTriple2, BoardFamily::CanTriple}) {
        QString why;
        const std::optional<BundledTarget> bundled = bundledTarget(family, &why);
        QString text = boardFamilyName(family);
        if (bundled)
            text += tr(" (firmware %1)").arg(bundled->version);
        else if (family == BoardFamily::CanTriple)
            text += tr(" (built-in numbers)");
        auto *button = new QPushButton(text, this);
        button->setToolTip(bundled ? tr("The firmware installed with this Device Manager: %1")
                                         .arg(QDir::toNativeSeparators(bundled->path))
                                   : why);
        connect(button, &QPushButton::clicked, this, [this, family]() { useProduct(family); });
        products->addWidget(button);
    }
    products->addStretch(1);

    // One row per table, then the retained values: not a table, but a limit
    // the target sets all the same.
    m_table = new QTableWidget(int(sizeof(kRows) / sizeof(kRows[0])) + 1, 3, this);
    m_table->setHorizontalHeaderLabels({tr("Table"), tr("Target holds"), tr("This document uses")});
    m_table->verticalHeader()->setVisible(false);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setSelectionMode(QAbstractItemView::NoSelection);
    m_table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);

    m_deviceButton = new QPushButton(tr("Use Connected Device"), this);
    auto *imageButton = new QPushButton(tr("Choose Firmware Image…"), this);
    auto *builtInButton = new QPushButton(tr("Use Built-in Numbers"), this);
    auto *closeButton = new QPushButton(tr("Close"), this);
    closeButton->setDefault(true);

    auto *buttons = new QHBoxLayout;
    buttons->addWidget(m_deviceButton);
    buttons->addWidget(imageButton);
    buttons->addWidget(builtInButton);
    buttons->addStretch(1);
    buttons->addWidget(closeButton);

    auto *layout = new QVBoxLayout(this);
    layout->addWidget(intro);
    layout->addWidget(m_targetLabel);
    layout->addLayout(products);
    layout->addWidget(m_table, 1);
    layout->addLayout(buttons);

    connect(m_deviceButton, &QPushButton::clicked, this,
            &TargetFirmwareDialog::useConnectedDevice);
    connect(imageButton, &QPushButton::clicked, this, &TargetFirmwareDialog::useFirmwareImage);
    connect(builtInButton, &QPushButton::clicked, this, &TargetFirmwareDialog::useBuiltIn);
    connect(closeButton, &QPushButton::clicked, this, &QDialog::accept);
    connect(m_link, &DeviceLink::connected, this, &TargetFirmwareDialog::refresh);
    connect(m_link, &DeviceLink::disconnected, this, &TargetFirmwareDialog::refresh);

    refresh();
}

void TargetFirmwareDialog::setMapping(std::function<MappingResult(const Configuration &)> map)
{
    if (map)
        m_map = std::move(map);
}

void TargetFirmwareDialog::useProduct(BoardFamily family)
{
    QString why;
    const std::optional<DeviceCapacity> target = productTarget(family, &why);
    if (!target) {
        QMessageBox::information(this, windowTitle(),
                                 why + QLatin1Char(' ')
                                     + tr("Use Connected Device with one on the cable, or "
                                          "Choose Firmware Image… for its .ctf file."));
        return;
    }
    apply(*target);
}

void TargetFirmwareDialog::useConnectedDevice()
{
    if (!m_link->isOpen()) {
        QMessageBox::information(this, windowTitle(),
                                 tr("No device is connected. Use Online > Connect first."));
        return;
    }
    DeviceCapacity capacity;
    QString error;
    if (!device_session::readCapacity(m_link, &capacity, &error)) {
        QMessageBox::warning(this, windowTitle(),
                             tr("The device's capacity could not be read: %1").arg(error));
        return;
    }
    if (!capacity.reported) {
        // Older firmware holds exactly the built-in numbers; the choice is
        // still recorded, so the document says which unit it was sized for.
        capacity = DeviceCapacity::builtIn();
        capacity.reported = true;
        capacity.label = tr("device on %1 (firmware before 1.0.10 — built-in numbers)")
                             .arg(m_link->portName());
    } else {
        capacity.label = tr("device on %1").arg(m_link->portName());
    }
    // Which firmware that is, for the target's name: the hardware report says
    // without the Get password. A unit without the report (an old CAN Triple)
    // leaves it unsaid.
    DeviceHardware hardware;
    QString hardwareError;
    if (device_session::readHardware(m_link, &hardware, &hardwareError))
        capacity.firmware = hardware.firmwareVersionText();
    apply(capacity);
}

void TargetFirmwareDialog::useFirmwareImage()
{
    const QString path = QFileDialog::getOpenFileName(this, tr("Choose Firmware Image"),
                                                      firmwareImagesDirectory(),
                                                      tr("CAN Triple firmware (*.ctf)"));
    if (path.isEmpty())
        return;
    QString error;
    const auto image = FirmwareImage::load(path, &error);
    if (!image) {
        QMessageBox::warning(this, windowTitle(), error);
        return;
    }
    const QString name = QFileInfo(path).fileName();
    DeviceCapacity capacity;
    if (image->capacity()) {
        capacity = *image->capacity();
        capacity.label = tr("%1 (firmware %2)").arg(name, image->versionString());
    } else {
        // An image built before the block: it holds the built-in numbers, and
        // the document records that it was sized for this file all the same.
        capacity = DeviceCapacity::builtIn();
        capacity.reported = true;
        capacity.label =
            tr("%1 (firmware %2 — built-in numbers)").arg(name, image->versionString());
    }
    capacity.firmware = image->versionString();
    apply(capacity);
}

void TargetFirmwareDialog::useBuiltIn()
{
    apply(DeviceCapacity::builtIn());
}

bool TargetFirmwareDialog::apply(const DeviceCapacity &capacity)
{
    // A target the document would no longer run or fit on is allowed — it is
    // how a document is brought down to a smaller variant, or from a CAN Triple
    // 2.0 to the original — but never silently. It is judged on a copy as a
    // Send to such a unit would judge it, the validation and then the mapper,
    // and what only the new target refuses is listed before anything changes.
    const UnitTargetCheck check = checkTargetChange(*m_config, capacity, m_map);
    if (!check.problems.isEmpty()) {
        constexpr int kShown = 8;
        QString items;
        for (const QString &line : check.problems.mid(0, kShown))
            items += QStringLiteral("<li>%1</li>").arg(line.toHtmlEscaped());
        const int more = int(check.problems.size()) - kShown;
        QMessageBox box(QMessageBox::Warning, windowTitle(),
                        tr("<p>This configuration uses things <b>%1</b> can't run or fit:</p>"
                           "<ul>%2</ul>%3")
                            .arg(targetSummary(capacity).toHtmlEscaped(), items,
                                 more > 0 ? tr("<p>…and %1 more.</p>").arg(more) : QString()),
                        QMessageBox::NoButton, this);
        box.setInformativeText(tr("Change the target anyway? They stay in the configuration, and "
                                  "File > Check Channels lists them until they are changed or "
                                  "removed."));
        QPushButton *change = box.addButton(tr("Change Target"), QMessageBox::AcceptRole);
        box.addButton(QMessageBox::Cancel);
        box.setDefaultButton(QMessageBox::Cancel);
        box.exec();
        if (box.clickedButton() != change)
            return false;
    }
    m_config->setCapacity(capacity);
    refresh();
    return true;
}

void TargetFirmwareDialog::refresh()
{
    const DeviceCapacity &cap = m_config->capacity();
    const QString product = targetProductName(cap).toHtmlEscaped();
    m_targetLabel->setText(
        cap.reported
            ? tr("<b>Target:</b> %1 — %2 (configuration store v%3)")
                  .arg(product, cap.label.toHtmlEscaped())
                  .arg(cap.storeVersion)
            : tr("<b>Target:</b> %1 — this program's built-in numbers (configuration store v%2), "
                 "no firmware chosen")
                  .arg(product)
                  .arg(cap.storeVersion));
    m_deviceButton->setEnabled(m_link->isOpen());

    const MappingResult mapped = mapToDevice(*m_config);
    const QVector<int> used = tableCountsOf(mapped.tables);
    // A target that takes a plan (a CAN Triple 2.0 from phase 4) holds each
    // table up to its ceiling, as far as its rooms go: the rooms get three
    // rows of their own, after the retained values.
    const bool plan = cap.plansTables();
    // The lookup tables as the target keeps them: on a CAN Triple 2.0 from
    // 2.0.12, which takes every table in one shape-free form, the tables and the
    // chunks their numbers are in, in place of the 2x16 and 8x8 it is never sent.
    QVector<DeviceTable> rows(std::begin(kRows), std::end(kRows));
    if (cap.flexibleTables()) {
        rows[rows.indexOf(DeviceTable::Tables2x16Def)] = DeviceTable::TableDefs;
        rows[rows.indexOf(DeviceTable::Tables8x8Def)] = DeviceTable::TableData;
    }
    const int tableRows = int(rows.size());
    m_table->setRowCount(tableRows + 1 + (plan ? 3 : 0));
    for (int r = 0; r < tableRows; ++r) {
        const DeviceTable table = rows[r];
        const int holds = cap.limitOf(table);
        const int uses = int(table) < used.size() ? used[int(table)] : 0;
        auto *name = new QTableWidgetItem(deviceTableName(table));
        auto *holdsItem = new QTableWidgetItem(holds <= 0 ? tr("none")
                                               : plan  ? tr("up to %1").arg(holds)
                                                       : QString::number(holds));
        if (plan && holds > 0)
            holdsItem->setToolTip(tr("The most this firmware takes of these. How many fit "
                                     "depends on the rest of the configuration: see the "
                                     "storage, memory and names rows at the end."));
        auto *usesItem = new QTableWidgetItem(QString::number(uses));
        holdsItem->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
        usesItem->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
        if (uses > holds) {
            // Over: the mapper has refused these rows; say so where the number is.
            usesItem->setForeground(errorColor(palette()));
            usesItem->setToolTip(tr("More than the target holds — see File > Check Channels."));
        }
        m_table->setItem(r, 0, name);
        m_table->setItem(r, 1, holdsItem);
        m_table->setItem(r, 2, usesItem);
    }

    // Counters and integrators with Preserve value, and on a target that keeps
    // channels the channels set to keep theirs, together: how many the target
    // keeps across power cycles, and how often it writes them. Counted as the
    // unit counts them (retainedValuesOf).
    {
        const int preserved = retainedValuesOf(mapped.tables);
        const int r = int(sizeof(kRows) / sizeof(kRows[0]));
        const int holds = cap.retainedLimit();
        auto *name = new QTableWidgetItem(tr("values kept across power cycles"));
        auto *holdsItem = new QTableWidgetItem(QString::number(holds));
        auto *usesItem = new QTableWidgetItem(QString::number(preserved));
        const QString how = (cap.retainsChannels()
                                 ? tr("Channels set to keep their value (Tools > Channel Editor, "
                                      "Kept), and counters and integrators with Preserve value, "
                                      "together. ")
                                 : tr("Counters and integrators with Preserve value, together. "))
                            + tr("Written every %1%2.")
                                .arg(retainedIntervalText(cap.retainedEveryMs()),
                                     cap.retainedWearLimited()
                                         ? tr(" to a flash store")
                                         : tr(" to memory with no write limit"));
        name->setToolTip(how);
        holdsItem->setToolTip(how);
        holdsItem->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
        usesItem->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
        if (preserved > holds) {
            usesItem->setForeground(errorColor(palette()));
            usesItem->setToolTip(tr("More than the target keeps — see File > Check Channels."));
        }
        m_table->setItem(r, 0, name);
        m_table->setItem(r, 1, holdsItem);
        m_table->setItem(r, 2, usesItem);
    }

    // The rooms, on a target that takes a plan: what this document's tables
    // take of each, worked out as the unit works it out (DeviceCapacity::
    // planCost; the working memory with the links between channels and
    // calculations, as the unit's SAVE counts them). The script is attached at
    // the Send, so its storage is not in these figures.
    if (plan) {
        const PlanCostResult cost = cap.planCost(planCapacities(used), valueNamesOf(mapped.tables),
                                                 notesSlotsOf(mapped.tables));
        const qint64 references = planReferences(mapped.tables);
        const QLocale locale;
        struct Room {
            QString name;
            QString tip;
            qint64 holds;
            qint64 uses;
            bool known;
        };
        const Room rooms[3] = {
            {tr("configuration storage (bytes)"),
             tr("The flash every table of the configuration is kept in, at the size this "
                "configuration declares. The script's chunks come on top."),
             cap.plan.flashBytes, cost.flashBytes, true},
            {tr("working memory (bytes)"),
             cap.holdsTxQueues()
                 ? tr("The memory the unit runs the configuration in: each table's working "
                      "state, a link for every channel a calculation reads or writes, and at "
                      "least 2 KB for each bus's queue of frames waiting to go out. What is "
                      "left over goes to those queues too, first to a frame of each message "
                      "they send.")
                 : tr("The memory the unit runs the configuration in: each table's working "
                      "state, and a link for every channel a calculation reads or writes."),
             cap.plan.arenaBytes,
             cap.arenaWithReferences(cost.arenaBytes, references, planBufferBytes(mapped.tables)),
             cost.costed},
            {tr("names (bytes)"),
             tr("The room for the names of messages, channels and relays, and on a unit that "
                "keeps them, each channel's unit and the value names."),
             cap.plan.labelRegionBytes, cost.labelBytes, true},
        };
        for (int i = 0; i < 3; ++i) {
            const Room &room = rooms[i];
            const int r = tableRows + 1 + i;
            auto *name = new QTableWidgetItem(room.name);
            auto *holdsItem = new QTableWidgetItem(locale.toString(room.holds));
            auto *usesItem =
                new QTableWidgetItem(room.known ? locale.toString(room.uses) : tr("unknown"));
            name->setToolTip(room.tip);
            holdsItem->setToolTip(room.tip);
            holdsItem->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
            usesItem->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
            if (!room.known)
                usesItem->setToolTip(tr("This firmware states its memory in a way this version "
                                        "of the Device Manager cannot work out. The unit itself "
                                        "checks a Send before anything changes."));
            else if (room.uses > room.holds) {
                usesItem->setForeground(errorColor(palette()));
                usesItem->setToolTip(tr("More than the target has — see File > Check Channels."));
            }
            m_table->setItem(r, 0, name);
            m_table->setItem(r, 1, holdsItem);
            m_table->setItem(r, 2, usesItem);
        }
    }
}

} // namespace ct
