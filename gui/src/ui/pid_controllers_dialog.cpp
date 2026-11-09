// Calculations > PID Controllers — grid editor for Configuration::pidRows. A
// controller is a closed loop the CAN Triple 2.0 runs itself (firmware 2.1.0):
// every 10 ms it moves its output so that a measured channel follows a
// setpoint — see PidRow and the firmware's PidConfig for the arithmetic.
#include "pid_controllers_dialog.h"
#include "window_memory.h"

#include <QButtonGroup>
#include <QCheckBox>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QRadioButton>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QVBoxLayout>

#include "../model/target_features.h"
#include "../protocol/wire_structs.h"
#include "channel_field.h"
#include "select_channel_dialog.h"
#include "trimmed_spin_box.h"

namespace ct {

namespace {

// This dialog's working rows as a patch over the document — the grid writes
// back only on OK, so the channel picker judges against this rather than the
// stale document. Captured by value; the row editor outlives the call.
ConfigPatch livePatch(const QList<PidRow> &rows)
{
    return [rows](Configuration &c) { c.pidRows = rows; };
}

// A read-only channel field with its Select… button, as the integrators dialog
// builds them. Filled through ct::setChannelField() and read through
// ct::channelField(), so it shows the unit and remembers the bare name.
QLineEdit *makeChannelField(QWidget *parent, QHBoxLayout **rowOut, QPushButton **select)
{
    auto *edit = new QLineEdit(parent);
    edit->setReadOnly(true);
    *select = new QPushButton(QObject::tr("Select…"), parent);
    auto *row = new QHBoxLayout;
    row->addWidget(edit, 1);
    row->addWidget(*select);
    *rowOut = row;
    return edit;
}

QDoubleSpinBox *makeNumber(QWidget *parent, double lo = -1e9, double hi = 1e9)
{
    auto *spin = new TrimmedDoubleSpinBox(parent);
    spin->setRange(lo, hi);
    spin->setDecimals(6);
    return spin;
}

// A number the controller takes as a fixed value or from a channel: the
// setpoint, and each gain (gain scheduling). Two radios, the value's box and the
// channel's field, laid into a form row.
struct ValueOrChannel {
    QRadioButton *value = nullptr;
    QRadioButton *channel = nullptr;
    QDoubleSpinBox *spin = nullptr;
    QLineEdit *field = nullptr;
    QPushButton *select = nullptr;

    void build(QWidget *parent, QFormLayout *form, const QString &label, const QString &tip)
    {
        auto *box = new QWidget(parent);
        auto *grid = new QGridLayout(box);
        grid->setContentsMargins(0, 0, 0, 0);
        value = new QRadioButton(QObject::tr("Value :"), box);
        channel = new QRadioButton(QObject::tr("Channel :"), box);
        auto *buttons = new QButtonGroup(box);
        buttons->addButton(value);
        buttons->addButton(channel);
        spin = makeNumber(box);
        QHBoxLayout *row = nullptr;
        field = makeChannelField(box, &row, &select);
        grid->addWidget(value, 0, 0);
        grid->addWidget(spin, 0, 1);
        grid->addWidget(channel, 1, 0);
        grid->addLayout(row, 1, 1);
        grid->setColumnStretch(1, 1);
        auto *name = new QLabel(label, parent);
        name->setToolTip(tip);
        box->setToolTip(tip);
        form->addRow(name, box);
        QObject::connect(value, &QRadioButton::toggled, box, [this](bool) { sync(); });
    }
    void sync()
    {
        const bool fromChannel = channel->isChecked();
        spin->setEnabled(!fromChannel);
        field->setEnabled(fromChannel);
        select->setEnabled(fromChannel);
    }
    void load(bool isChannel, const QString &name, double v, const ChannelCatalog &catalog)
    {
        (isChannel ? channel : value)->setChecked(true);
        spin->setValue(v);
        ct::setChannelField(field, name, catalog);
        sync();
    }
    bool isChannel() const { return channel->isChecked(); }
    QString name() const { return ct::channelField(field); }
    // How the summary writes it: the number, or the channel's name.
    QString text() const
    {
        if (!isChannel())
            return QString::number(spin->value(), 'g', 6);
        const QString n = name();
        return n.isEmpty() ? QObject::tr("(channel)") : n;
    }
};

// ---------------------------------------------------------------------------
// File-local row editor dialog (no Q_OBJECT needed — lambda connections only).
// ---------------------------------------------------------------------------
class PidRowEditor : public QDialog
{
public:
    PidRowEditor(Configuration *config, const PidRow &row, const ConfigPatch &livePatch,
                 QWidget *parent)
        : QDialog(parent), m_config(config), m_row(row), m_livePatch(livePatch)
    {
        setWindowTitle(QObject::tr("PID Controller"));
        setModal(true);
        const ChannelCatalog &catalog = m_config->catalog();

        auto *mainLayout = new QVBoxLayout(this);
        auto *columns = new QHBoxLayout;
        auto *left = new QVBoxLayout;
        auto *right = new QVBoxLayout;
        columns->addLayout(left, 1);
        columns->addLayout(right, 1);
        mainLayout->addLayout(columns);

        // --- The loop ---------------------------------------------------------
        {
            auto *group = new QGroupBox(QObject::tr("Loop"), this);
            auto *form = new QFormLayout(group);
            QHBoxLayout *row = nullptr;
            QPushButton *select = nullptr;
            m_measureEdit = makeChannelField(group, &row, &select);
            m_measureEdit->setToolTip(QObject::tr(
                "What the output moves, read back from the vehicle: the boost a\n"
                "wastegate duty sets, the speed a throttle sets, the temperature a\n"
                "fan sets."));
            form->addRow(QObject::tr("Measured channel :"), row);
            connectPicker(select, m_measureEdit, /*output=*/false);
            m_setpoint.build(group, form, QObject::tr("Setpoint :"),
                             QObject::tr("Where the measured channel is to be: a fixed value,\n"
                                         "or a channel (a table's output, a script's)."));
            connectPicker(m_setpoint.select, m_setpoint.field, false);
            m_summary = new QLabel(group);
            m_summary->setWordWrap(true);
            form->addRow(QString(), m_summary);
            left->addWidget(group);
        }

        // --- The gains --------------------------------------------------------
        {
            auto *group = new QGroupBox(QObject::tr("Gains"), this);
            auto *form = new QFormLayout(group);
            m_kp.build(group, form, QObject::tr("Kp :"),
                       QObject::tr("Proportional: output units for each unit of error."));
            m_ki.build(group, form, QObject::tr("Ki :"),
                       QObject::tr("Integral: output units each second for each unit of\n"
                                   "error. What removes the error that is left once the\n"
                                   "proportional part has done what it can."));
            m_kd.build(group, form, QObject::tr("Kd :"),
                       QObject::tr("Derivative: output units for each unit of error per\n"
                                   "second of change. Damps an overshoot; noisy without\n"
                                   "smoothing."));
            for (ValueOrChannel *gain : {&m_kp, &m_ki, &m_kd})
                connectPicker(gain->select, gain->field, false);
            auto *note = new QLabel(
                QObject::tr("A gain from a channel is gain scheduling: a table over RPM, say. "
                            "Negative gains make a reverse-acting loop (more output, lower "
                            "measurement, as a fan cools)."),
                group);
            note->setWordWrap(true);
            form->addRow(QString(), note);
            left->addWidget(group);
        }

        // --- The limits -------------------------------------------------------
        {
            auto *group = new QGroupBox(QObject::tr("Limits"), this);
            auto *form = new QFormLayout(group);
            m_outMinSpin = makeNumber(group);
            m_outMaxSpin = makeNumber(group);
            form->addRow(QObject::tr("Output minimum :"), m_outMinSpin);
            form->addRow(QObject::tr("Output maximum :"), m_outMaxSpin);
            m_iMinSpin = makeNumber(group);
            m_iMaxSpin = makeNumber(group);
            form->addRow(QObject::tr("Integral minimum :"), m_iMinSpin);
            form->addRow(QObject::tr("Integral maximum :"), m_iMaxSpin);
            auto *note = new QLabel(
                QObject::tr("Set the output's limits to what the actuator can do: the integral "
                            "takes the output as far as a limit and no further, so it does not "
                            "wind up while the setpoint is out of reach. A maximum that does not "
                            "exceed its minimum does not limit."),
                group);
            note->setWordWrap(true);
            form->addRow(QString(), note);
            right->addWidget(group);
        }

        // --- The derivative and the deadband ----------------------------------
        {
            auto *group = new QGroupBox(QObject::tr("Derivative"), this);
            auto *form = new QFormLayout(group);
            m_filterSpin = makeNumber(group, 0.0, 100.0);
            m_filterSpin->setSuffix(QObject::tr(" s"));
            m_filterSpin->setToolTip(QObject::tr(
                "Smooths the derivative as an exponential moving average with this\n"
                "time constant. 0: none. A few passes (0.02–0.05 s) usually helps."));
            form->addRow(QObject::tr("Smoothing :"), m_filterSpin);
            m_dOnMeasure = new QRadioButton(QObject::tr("Of the measured channel"), group);
            m_dOnError = new QRadioButton(QObject::tr("Of the error"), group);
            auto *buttons = new QButtonGroup(group);
            buttons->addButton(m_dOnMeasure);
            buttons->addButton(m_dOnError);
            m_dOnMeasure->setToolTip(QObject::tr(
                "A change of setpoint does not kick the output: the derivative sees only\n"
                "how the measurement moves."));
            auto *which = new QVBoxLayout;
            which->addWidget(m_dOnMeasure);
            which->addWidget(m_dOnError);
            form->addRow(QObject::tr("Rate of change :"), which);
            m_deadbandSpin = makeNumber(group, 0.0, 1e9);
            m_deadbandSpin->setToolTip(QObject::tr(
                "An error no larger than this counts as none: the output stops chasing\n"
                "noise around the setpoint."));
            form->addRow(QObject::tr("Deadband :"), m_deadbandSpin);
            right->addWidget(group);
        }

        // --- Enable, tracking, reset and the feed-forward ---------------------
        {
            auto *group = new QGroupBox(QObject::tr("Control"), this);
            auto *form = new QFormLayout(group);
            QHBoxLayout *row = nullptr;
            QPushButton *select = nullptr;
            m_ffEdit = makeChannelField(group, &row, &select);
            m_ffEdit->setPlaceholderText(QObject::tr("(none)"));
            m_ffEdit->setToolTip(QObject::tr(
                "Added to the output: what the output should be at this operating point,\n"
                "from a table, so the loop only corrects what the table misses."));
            form->addRow(QObject::tr("Feed-forward channel :"), row);
            connectPicker(select, m_ffEdit, false);
            m_enableEdit = makeChannelField(group, &row, &select);
            m_enableEdit->setPlaceholderText(QObject::tr("(always running)"));
            form->addRow(QObject::tr("Enable while channel :"), row);
            connectPicker(select, m_enableEdit, false);
            m_trackEdit = makeChannelField(group, &row, &select);
            m_trackEdit->setPlaceholderText(QObject::tr("(the feed-forward)"));
            form->addRow(QObject::tr("While disabled, output :"), row);
            connectPicker(select, m_trackEdit, false);
            m_resetEdit = makeChannelField(group, &row, &select);
            m_resetEdit->setPlaceholderText(QObject::tr("(never)"));
            form->addRow(QObject::tr("Integral 0 while channel :"), row);
            connectPicker(select, m_resetEdit, false);
            auto *note = new QLabel(
                QObject::tr("Enable runs the loop while its channel is above 0 (a User Condition, "
                            "say). While disabled the output follows the channel given (or the "
                            "feed-forward), held to the limits, and the integral is worked back "
                            "from it, so enabling again carries on without a jump."),
                group);
            note->setWordWrap(true);
            form->addRow(QString(), note);
            right->addWidget(group);
        }

        // Each column's groups at their own height, the room left below them.
        left->addStretch(1);
        right->addStretch(1);

        // THE OUTPUT CHANNEL GOES LAST, as in every other row editor: what the
        // row produces reads as the conclusion of what it is built from.
        {
            auto *group = new QGroupBox(QObject::tr("Output"), this);
            auto *form = new QFormLayout(group);
            QHBoxLayout *row = nullptr;
            QPushButton *select = nullptr;
            m_outputEdit = makeChannelField(group, &row, &select);
            form->addRow(QObject::tr("Output Channel :"), row);
            connectPicker(select, m_outputEdit, /*output=*/true);
            mainLayout->addWidget(group);
        }

        m_activeCheck = new QCheckBox(QObject::tr("Active"), this);
        mainLayout->addWidget(m_activeCheck);
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel,
                                             Qt::Horizontal, this);
        mainLayout->addWidget(buttons);
        QObject::connect(buttons, &QDialogButtonBox::accepted, this, [this] { onOk(); });
        QObject::connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);

        // --- Load the row -----------------------------------------------------
        ct::setChannelField(m_measureEdit, m_row.measureChannel, catalog);
        ct::setChannelField(m_outputEdit, m_row.outputChannel, catalog);
        m_setpoint.load(m_row.setpointIsChannel, m_row.setpointChannel, m_row.setpointValue,
                        catalog);
        m_kp.load(m_row.kpIsChannel, m_row.kpChannel, m_row.kp, catalog);
        m_ki.load(m_row.kiIsChannel, m_row.kiChannel, m_row.ki, catalog);
        m_kd.load(m_row.kdIsChannel, m_row.kdChannel, m_row.kd, catalog);
        m_outMinSpin->setValue(m_row.outMin);
        m_outMaxSpin->setValue(m_row.outMax);
        m_iMinSpin->setValue(m_row.iMin);
        m_iMaxSpin->setValue(m_row.iMax);
        m_filterSpin->setValue(m_row.derivativeFilter);
        (m_row.derivativeOnError ? m_dOnError : m_dOnMeasure)->setChecked(true);
        m_deadbandSpin->setValue(m_row.deadband);
        ct::setChannelField(m_ffEdit, m_row.feedForwardChannel, catalog);
        ct::setChannelField(m_enableEdit, m_row.enableChannel, catalog);
        ct::setChannelField(m_trackEdit, m_row.trackChannel, catalog);
        ct::setChannelField(m_resetEdit, m_row.resetChannel, catalog);
        m_activeCheck->setChecked(m_row.active);

        // The summary follows every number and choice it states.
        for (QDoubleSpinBox *spin : {m_setpoint.spin, m_kp.spin, m_ki.spin, m_kd.spin,
                                     m_outMinSpin, m_outMaxSpin})
            QObject::connect(spin, &QDoubleSpinBox::valueChanged, this,
                             [this](double) { updateSummary(); });
        for (QRadioButton *radio : {m_setpoint.value, m_kp.value, m_ki.value, m_kd.value})
            QObject::connect(radio, &QRadioButton::toggled, this, [this](bool) { updateSummary(); });
        updateSummary();

        resize(980, sizeHint().height());
        rememberWindowSize(this, QStringLiteral("pidRow"));
    }

    PidRow result() const { return m_row; }

private:
    void connectPicker(QPushButton *select, QLineEdit *field, bool output)
    {
        QObject::connect(select, &QPushButton::clicked, this, [this, field, output] {
            const QString picked =
                output ? SelectChannelDialog::pickOutput(m_config, ct::channelField(field), this,
                                                         m_livePatch)
                       : SelectChannelDialog::pickInput(m_config, ct::channelField(field), this,
                                                        m_livePatch);
            if (!picked.isEmpty()) {
                ct::setChannelField(field, picked, m_config->catalog());
                updateSummary();
            }
        });
    }

    // The loop in a line: what it computes, with the names in it, so a sign or
    // a gain in the wrong box shows before the unit runs it. Bare names, as in
    // the integrators' summary: this is algebra, not a label.
    void updateSummary()
    {
        const QString out = ct::channelField(m_outputEdit).isEmpty()
                                ? QObject::tr("the output")
                                : ct::channelField(m_outputEdit);
        const QString pv = ct::channelField(m_measureEdit).isEmpty()
                               ? QObject::tr("the measured channel")
                               : ct::channelField(m_measureEdit);
        QString text = QObject::tr("%1 = %2 × e + %3 × the sum of e over time + %4 × its rate "
                                   "of change, where e = %5 − %6")
                           .arg(out, m_kp.text(), m_ki.text(), m_kd.text(), m_setpoint.text(),
                                pv);
        text += m_outMaxSpin->value() > m_outMinSpin->value()
                    ? QObject::tr(", held to %1 … %2.")
                          .arg(m_outMinSpin->value())
                          .arg(m_outMaxSpin->value())
                    : QObject::tr(", unlimited.");
        m_summary->setText(text);
    }

    void onOk()
    {
        const QString title = QObject::tr("PID Controller");
        const QString output = ct::channelField(m_outputEdit);
        const QString measured = ct::channelField(m_measureEdit);
        if (measured.isEmpty()) {
            QMessageBox::warning(this, title, QObject::tr("Please select the measured channel."));
            return;
        }
        if (output.isEmpty()) {
            QMessageBox::warning(this, title, QObject::tr("Please select an output channel."));
            return;
        }
        // Caught here as well as in validation: a controller measuring its own
        // output closes no loop, and the mistake is cheaper to explain now.
        if (output.compare(measured, Qt::CaseInsensitive) == 0) {
            QMessageBox::warning(this, title,
                                 QObject::tr("The measured channel cannot be the output: measure "
                                             "what the output moves, read back from the vehicle."));
            return;
        }
        const struct {
            const ValueOrChannel *field;
            const char *what;
        } numbers[] = {{&m_setpoint, "setpoint"}, {&m_kp, "Kp"}, {&m_ki, "Ki"}, {&m_kd, "Kd"}};
        for (const auto &n : numbers)
            if (n.field->isChannel() && n.field->name().isEmpty()) {
                QMessageBox::warning(this, title,
                                     QObject::tr("Please select the %1's channel, or give it a "
                                                 "value.")
                                         .arg(QLatin1String(n.what)));
                return;
            }
        m_row.outputChannel = output;
        m_row.measureChannel = measured;
        m_row.setpointIsChannel = m_setpoint.isChannel();
        m_row.setpointChannel = m_setpoint.name();
        m_row.setpointValue = m_setpoint.spin->value();
        m_row.kpIsChannel = m_kp.isChannel();
        m_row.kpChannel = m_kp.name();
        m_row.kp = m_kp.spin->value();
        m_row.kiIsChannel = m_ki.isChannel();
        m_row.kiChannel = m_ki.name();
        m_row.ki = m_ki.spin->value();
        m_row.kdIsChannel = m_kd.isChannel();
        m_row.kdChannel = m_kd.name();
        m_row.kd = m_kd.spin->value();
        m_row.outMin = m_outMinSpin->value();
        m_row.outMax = m_outMaxSpin->value();
        m_row.iMin = m_iMinSpin->value();
        m_row.iMax = m_iMaxSpin->value();
        m_row.derivativeFilter = m_filterSpin->value();
        m_row.derivativeOnError = m_dOnError->isChecked();
        m_row.deadband = m_deadbandSpin->value();
        m_row.feedForwardChannel = ct::channelField(m_ffEdit);
        m_row.enableChannel = ct::channelField(m_enableEdit);
        m_row.trackChannel = ct::channelField(m_trackEdit);
        m_row.resetChannel = ct::channelField(m_resetEdit);
        m_row.active = m_activeCheck->isChecked();
        accept();
    }

    Configuration *m_config;
    PidRow m_row;
    ConfigPatch m_livePatch;

    QLineEdit *m_measureEdit = nullptr;
    QLineEdit *m_outputEdit = nullptr;
    ValueOrChannel m_setpoint;
    ValueOrChannel m_kp;
    ValueOrChannel m_ki;
    ValueOrChannel m_kd;
    QLabel *m_summary = nullptr;
    QDoubleSpinBox *m_outMinSpin = nullptr;
    QDoubleSpinBox *m_outMaxSpin = nullptr;
    QDoubleSpinBox *m_iMinSpin = nullptr;
    QDoubleSpinBox *m_iMaxSpin = nullptr;
    QDoubleSpinBox *m_filterSpin = nullptr;
    QRadioButton *m_dOnMeasure = nullptr;
    QRadioButton *m_dOnError = nullptr;
    QDoubleSpinBox *m_deadbandSpin = nullptr;
    QLineEdit *m_ffEdit = nullptr;
    QLineEdit *m_enableEdit = nullptr;
    QLineEdit *m_trackEdit = nullptr;
    QLineEdit *m_resetEdit = nullptr;
    QCheckBox *m_activeCheck = nullptr;
};

// A setpoint or gain for the grid: the number, or the channel's label.
QString cellOf(bool isChannel, const QString &channel, double value, const ChannelCatalog &catalog)
{
    return isChannel ? catalog.labelFor(channel) : QString::number(value, 'g', 6);
}

} // namespace

// ---------------------------------------------------------------------------
// PidControllersDialog
// ---------------------------------------------------------------------------
PidControllersDialog::PidControllersDialog(Configuration *config, QWidget *parent)
    : QDialog(parent), m_config(config), m_rows(config->pidRows)
{
    setWindowTitle(tr("PID Controllers"));
    setModal(true);
    resize(860, 360);
    rememberWindowSize(this, QStringLiteral("pidControllers"));

    m_tree = new QTreeWidget(this);
    m_tree->setColumnCount(9);
    m_tree->setHeaderLabels({ tr("#"), tr("Active"), tr("Output"), tr("Measured"),
                              tr("Setpoint"), tr("Kp"), tr("Ki"), tr("Kd"), tr("Output limits") });
    m_tree->setRootIsDecorated(false);
    m_tree->setAllColumnsShowFocus(true);
    m_tree->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_tree->setSelectionMode(QAbstractItemView::SingleSelection);
    m_tree->header()->setStretchLastSection(true);
    m_tree->setColumnWidth(0, 36);
    m_tree->setColumnWidth(1, 56);
    m_tree->setColumnWidth(2, 130);
    m_tree->setColumnWidth(3, 130);
    m_tree->setColumnWidth(4, 110);
    for (int c = 5; c <= 7; ++c)
        m_tree->setColumnWidth(c, 70);

    m_addButton = new QPushButton(tr("Add…"), this);
    m_changeButton = new QPushButton(tr("Change…"), this);
    m_removeButton = new QPushButton(tr("Remove"), this);
    // Row order is evaluation order, as in every Calculations list; the object
    // names are what the tests press.
    m_upButton = new QPushButton(tr("↑ Move Up"), this);
    m_upButton->setObjectName(QStringLiteral("moveUp"));
    m_downButton = new QPushButton(tr("↓ Move Down"), this);
    m_downButton->setObjectName(QStringLiteral("moveDown"));
    const QString orderTip = tr("Controllers run in list order, top first, after the maths "
                                "channels — one reading another's output belongs below it.");
    m_upButton->setToolTip(orderTip);
    m_downButton->setToolTip(orderTip);
    connect(m_upButton, &QPushButton::clicked, this, [this]() { onMove(-1); });
    connect(m_downButton, &QPushButton::clicked, this, [this]() { onMove(+1); });

    auto *sideLayout = new QVBoxLayout;
    sideLayout->addWidget(m_addButton);
    sideLayout->addWidget(m_changeButton);
    sideLayout->addWidget(m_upButton);
    sideLayout->addWidget(m_downButton);
    sideLayout->addWidget(m_removeButton);
    sideLayout->addStretch(1);

    auto *topLayout = new QHBoxLayout;
    topLayout->addWidget(m_tree, 1);
    topLayout->addLayout(sideLayout);

    // What the target makes of them, when it is not a unit that runs them: the
    // rows stay editable (and removable), and the reason is on screen.
    auto *targetNote = new QLabel(
        targetLacksText(m_config->capacity(), TargetFeature::PidControllers), this);
    targetNote->setWordWrap(true);
    targetNote->setVisible(!targetNote->text().isEmpty());

    auto *buttons = new QDialogButtonBox(
        QDialogButtonBox::Ok | QDialogButtonBox::Cancel, Qt::Horizontal, this);

    auto *mainLayout = new QVBoxLayout(this);
    mainLayout->addLayout(topLayout, 1);
    mainLayout->addWidget(targetNote);
    mainLayout->addWidget(buttons);

    connect(m_addButton, &QPushButton::clicked, this, &PidControllersDialog::onAdd);
    connect(m_changeButton, &QPushButton::clicked, this, &PidControllersDialog::onChange);
    connect(m_removeButton, &QPushButton::clicked, this, &PidControllersDialog::onRemove);
    connect(m_tree, &QTreeWidget::itemDoubleClicked, this,
            [this](QTreeWidgetItem *, int) { onChange(); });
    connect(m_tree, &QTreeWidget::itemSelectionChanged, this,
            &PidControllersDialog::updateButtons);
    connect(buttons, &QDialogButtonBox::accepted, this, [this] {
        m_config->pidRows = m_rows;
        m_config->setDirty();
        accept();
    });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    // A rename can arrive from a row editor's picker while this working copy
    // is open — see Configuration::channelRenamed.
    connect(m_config, &Configuration::channelRenamed, this,
            [this](const QString &oldName, const QString &newName) {
                renameChannelRefs(m_rows, oldName, newName);
                rebuild();
            });

    rebuild();
    updateButtons();
}

void PidControllersDialog::rebuild()
{
    const int selected = m_tree->indexOfTopLevelItem(m_tree->currentItem());
    const ChannelCatalog &catalog = m_config->catalog();
    m_tree->clear();
    for (int i = 0; i < m_rows.size(); ++i) {
        const PidRow &row = m_rows.at(i);
        auto *item = new QTreeWidgetItem(m_tree);
        item->setText(0, QString::number(i + 1));
        item->setText(1, row.active ? tr("Yes") : tr("No"));
        item->setText(2, catalog.labelFor(row.outputChannel));
        item->setText(3, catalog.labelFor(row.measureChannel));
        item->setText(4, cellOf(row.setpointIsChannel, row.setpointChannel, row.setpointValue,
                                catalog));
        item->setText(5, cellOf(row.kpIsChannel, row.kpChannel, row.kp, catalog));
        item->setText(6, cellOf(row.kiIsChannel, row.kiChannel, row.ki, catalog));
        item->setText(7, cellOf(row.kdIsChannel, row.kdChannel, row.kd, catalog));
        item->setText(8, row.outMax > row.outMin
                             ? tr("%1 … %2").arg(row.outMin).arg(row.outMax)
                             : tr("(none)"));
    }
    if (selected >= 0 && selected < m_tree->topLevelItemCount())
        m_tree->setCurrentItem(m_tree->topLevelItem(selected));
}

void PidControllersDialog::onAdd()
{
    const int limit = m_config->capacity().limitOf(DeviceTable::Pid);
    if (m_rows.size() >= limit) {
        QMessageBox::warning(this, windowTitle(),
                             limit > 0 ? tr("The device runs at most %1 PID controllers.").arg(limit)
                                       : targetLacksText(m_config->capacity(),
                                                         TargetFeature::PidControllers));
        return;
    }
    PidRowEditor editor(m_config, PidRow(), livePatch(m_rows), this);
    if (editor.exec() == QDialog::Accepted) {
        m_rows.append(editor.result());
        rebuild();
        m_tree->setCurrentItem(m_tree->topLevelItem(m_tree->topLevelItemCount() - 1));
        updateButtons();
    }
}

void PidControllersDialog::onChange()
{
    const int index = m_tree->indexOfTopLevelItem(m_tree->currentItem());
    if (index < 0 || index >= m_rows.size())
        return;
    PidRowEditor editor(m_config, m_rows.at(index), livePatch(m_rows), this);
    if (editor.exec() == QDialog::Accepted) {
        m_rows[index] = editor.result();
        rebuild();
        updateButtons();
    }
}

void PidControllersDialog::onRemove()
{
    const int index = m_tree->indexOfTopLevelItem(m_tree->currentItem());
    if (index < 0 || index >= m_rows.size())
        return;
    m_rows.removeAt(index);
    rebuild();
    updateButtons();
}

// Swaps the selected row with its neighbour and follows it, so the button can
// be pressed again to keep going. The document takes the new order on OK.
void PidControllersDialog::onMove(int delta)
{
    const int row = m_tree->indexOfTopLevelItem(m_tree->currentItem());
    const int target = row + delta;
    if (row < 0 || target < 0 || target >= m_rows.size())
        return;
    m_rows.swapItemsAt(row, target);
    rebuild();
    m_tree->setCurrentItem(m_tree->topLevelItem(target));
    updateButtons();
}

void PidControllersDialog::updateButtons()
{
    // QTreeWidget keeps a non-null currentItem() after the selection clears, so
    // gate on an actual highlighted row.
    const bool hasSelection = !m_tree->selectedItems().isEmpty();
    m_changeButton->setEnabled(hasSelection);
    m_removeButton->setEnabled(hasSelection);
    const int row = m_tree->indexOfTopLevelItem(m_tree->currentItem());
    m_upButton->setEnabled(hasSelection && row > 0);
    m_downButton->setEnabled(hasSelection && row >= 0 && row < m_rows.size() - 1);
    m_addButton->setEnabled(m_rows.size() < m_config->capacity().limitOf(DeviceTable::Pid));
}

} // namespace ct
