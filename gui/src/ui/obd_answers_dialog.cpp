#include "obd_answers_dialog.h"

#include <algorithm>

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QRadioButton>
#include <QRegularExpression>
#include <QRegularExpressionValidator>
#include <QSpinBox>
#include <QTableWidget>
#include <QVBoxLayout>

#include "../model/configuration.h"

namespace ct {

namespace {

QString idText(quint32 id, bool extended)
{
    return QStringLiteral("0x%1").arg(id, extended ? 8 : 3, 16, QLatin1Char('0')).toUpper().replace(
        QLatin1String("0X"), QLatin1String("0x"));
}

} // namespace

ObdAnswersDialog::ObdAnswersDialog(const Configuration *config, int busIndex, QWidget *parent)
    : QDialog(parent), m_config(config)
{
    setWindowTitle(tr("OBD-II Answers"));
    auto *layout = new QVBoxLayout(this);
    auto *intro = new QLabel(
        tr("Answer an OBD-II scan tool, a phone app or a gauge as an ECU would: each PID given a "
           "channel is answered with the channel's value, scaled as SAE J1979 says, and the "
           "\"PIDs supported\" answers say which. The answers are messages on the bus you can "
           "edit afterwards."));
    intro->setWordWrap(true);
    layout->addWidget(intro);

    auto *where = new QGroupBox(tr("Where"));
    auto *form = new QFormLayout(where);
    m_busCombo = new QComboBox;
    for (int b = 0; b < 3; ++b)
        m_busCombo->addItem(tr("CAN %1").arg(b + 1), b);
    m_busCombo->setCurrentIndex(qBound(0, busIndex, 2));
    form->addRow(tr("Bus :"), m_busCombo);
    auto *formatRow = new QHBoxLayout;
    m_standardRadio = new QRadioButton(tr("11-bit"));
    m_extendedRadio = new QRadioButton(tr("29-bit"));
    m_standardRadio->setChecked(true);
    formatRow->addWidget(m_standardRadio);
    formatRow->addWidget(m_extendedRadio);
    formatRow->addStretch();
    form->addRow(tr("Identifiers :"), formatRow);
    m_ecuSpin = new QSpinBox;
    m_ecuSpin->setToolTip(tr("Which ECU the unit is: 0 is the engine's addresses (0x7E0, its "
                             "answers on 0x7E8). In 29 bits, the ECU's address byte (the "
                             "engine's is 0x10)."));
    form->addRow(tr("ECU :"), m_ecuSpin);
    m_addressesLabel = new QLabel;
    form->addRow(QString(), m_addressesLabel);
    m_padCombo = new QComboBox;
    for (int pad : {0x00, 0x55, 0xAA, 0xCC, 0xFF})
        m_padCombo->addItem(
            QStringLiteral("0x%1").arg(
                QString::number(pad, 16).toUpper().rightJustified(2, QLatin1Char('0'))),
            pad);
    m_padCombo->addItem(tr("None"), -1);
    m_padCombo->setToolTip(tr("Every frame of an answer is padded to 8 bytes with this byte."));
    form->addRow(tr("Padding :"), m_padCombo);
    layout->addWidget(where);
    connect(m_standardRadio, &QRadioButton::toggled, this, [this]() { updateAddresses(); });
    connect(m_ecuSpin, &QSpinBox::valueChanged, this, [this]() { updateAddresses(); });

    auto *pidGroup = new QGroupBox(tr("Mode 01 PIDs"));
    auto *pidLayout = new QVBoxLayout(pidGroup);
    m_pidTable = new QTableWidget(int(obdPids().size()), 4);
    m_pidTable->setHorizontalHeaderLabels({tr("PID"), tr("Value"), tr("Source in"), tr("Channel")});
    m_pidTable->verticalHeader()->setVisible(false);
    m_pidTable->setSelectionMode(QAbstractItemView::NoSelection);
    QList<Channel> channels = m_config->catalog().allChannels();
    std::sort(channels.begin(), channels.end(), [](const Channel &a, const Channel &b) {
        return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
    });
    for (int r = 0; r < obdPids().size(); ++r) {
        const ObdPid &p = obdPids()[r];
        auto *pidItem = new QTableWidgetItem(QStringLiteral("%1").arg(p.pid, 2, 16, QLatin1Char('0')).toUpper());
        pidItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsUserCheckable);
        pidItem->setCheckState(Qt::Unchecked);
        pidItem->setData(Qt::UserRole, p.pid);
        m_pidTable->setItem(r, 0, pidItem);
        auto *nameItem = new QTableWidgetItem(QString::fromUtf8(p.name));
        nameItem->setFlags(Qt::ItemIsEnabled);
        m_pidTable->setItem(r, 1, nameItem);
        auto *unitItem = new QTableWidgetItem(QString::fromUtf8(p.unit));
        unitItem->setFlags(Qt::ItemIsEnabled);
        m_pidTable->setItem(r, 2, unitItem);
        auto *combo = new QComboBox;
        combo->addItem(tr("(not answered)"), QString());
        for (const Channel &c : channels)
            combo->addItem(m_config->catalog().labelFor(c.name), c.name);
        // Choosing a channel answers the PID; "(not answered)" stops it.
        connect(combo, &QComboBox::currentIndexChanged, this, [pidItem, combo]() {
            pidItem->setCheckState(combo->currentData().toString().isEmpty() ? Qt::Unchecked
                                                                             : Qt::Checked);
        });
        m_pidTable->setCellWidget(r, 3, combo);
    }
    m_pidTable->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_pidTable->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Stretch);
    m_pidTable->resizeColumnToContents(0);
    m_pidTable->resizeColumnToContents(2);
    m_pidTable->setMinimumHeight(280);
    pidLayout->addWidget(m_pidTable);
    auto *pidNote = new QLabel(tr("A channel must be in the unit shown, for the PID's scaling: "
                                  "convert one that is not with a calculation first."));
    pidNote->setWordWrap(true);
    pidLayout->addWidget(pidNote);
    layout->addWidget(pidGroup, 1);

    auto *more = new QGroupBox(tr("Also answer"));
    auto *moreForm = new QFormLayout(more);
    m_monitorCheck = new QCheckBox(tr("Monitor status (01 01): no warning lamp, no codes"));
    m_monitorCheck->setChecked(true);
    moreForm->addRow(m_monitorCheck);
    m_codesCheck = new QCheckBox(tr("No trouble codes (03, 07), and clearing them (04)"));
    m_codesCheck->setChecked(true);
    moreForm->addRow(m_codesCheck);
    m_vinEdit = new QLineEdit;
    m_vinEdit->setMaxLength(17);
    m_vinEdit->setPlaceholderText(tr("17 characters, or empty for none"));
    m_vinEdit->setValidator(new QRegularExpressionValidator(
        QRegularExpression(QStringLiteral("[A-HJ-NPR-Za-hj-npr-z0-9]{0,17}")), this));
    moreForm->addRow(tr("VIN (09 02) :"), m_vinEdit);
    m_nameEdit = new QLineEdit;
    m_nameEdit->setMaxLength(20);
    m_nameEdit->setPlaceholderText(tr("up to 20 characters, or empty for none"));
    m_nameEdit->setValidator(new QRegularExpressionValidator(
        QRegularExpression(QStringLiteral("[ -~]{0,20}")), this));
    moreForm->addRow(tr("ECU name (09 0A) :"), m_nameEdit);
    layout->addWidget(more);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, this, &ObdAnswersDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &ObdAnswersDialog::reject);
    layout->addWidget(buttons);
    updateAddresses();
    resize(720, 760);
}

void ObdAnswersDialog::updateAddresses()
{
    const bool extended = m_extendedRadio->isChecked();
    const QSignalBlocker block(m_ecuSpin);
    if (extended) {
        m_ecuSpin->setRange(0, 255);
        m_ecuSpin->setDisplayIntegerBase(16);
        m_ecuSpin->setPrefix(QStringLiteral("0x"));
        if (m_ecuSpin->value() < 8)
            m_ecuSpin->setValue(0x10);
    } else {
        if (m_ecuSpin->value() > 7)
            m_ecuSpin->setValue(0);
        m_ecuSpin->setRange(0, 7);
        m_ecuSpin->setDisplayIntegerBase(10);
        m_ecuSpin->setPrefix(QString());
    }
    const ObdAddresses a = spec().addresses;
    m_addressesLabel->setText(tr("Requests on %1 and %2 (every ECU's), answers on %3")
                                  .arg(idText(a.request(), extended), idText(a.functional(), extended),
                                       idText(a.answer(), extended)));
}

int ObdAnswersDialog::busIndex() const
{
    return m_busCombo->currentData().toInt();
}

ObdAnswerSpec ObdAnswersDialog::spec() const
{
    ObdAnswerSpec s;
    s.addresses.extended = m_extendedRadio->isChecked();
    s.addresses.ecu = m_ecuSpin->value();
    s.padByte = m_padCombo->currentData().toInt();
    for (int r = 0; r < m_pidTable->rowCount(); ++r) {
        const QTableWidgetItem *pid = m_pidTable->item(r, 0);
        const auto *combo = qobject_cast<QComboBox *>(m_pidTable->cellWidget(r, 3));
        if (pid && combo && pid->checkState() == Qt::Checked
            && !combo->currentData().toString().isEmpty())
            s.pids << QPair<int, QString>(pid->data(Qt::UserRole).toInt(),
                                          combo->currentData().toString());
    }
    s.monitorStatus = m_monitorCheck->isChecked();
    s.noTroubleCodes = m_codesCheck->isChecked();
    s.vin = m_vinEdit->text().trimmed().toUpper();
    s.ecuName = m_nameEdit->text().trimmed();
    return s;
}

QList<CommsSection> ObdAnswersDialog::answers(const QStringList &taken) const
{
    QList<CommsSection> out = buildObdAnswers(spec());
    QStringList names = taken;
    for (CommsSection &s : out) {
        const QString base = s.name;
        for (int n = 2; names.contains(s.name, Qt::CaseInsensitive); ++n)
            s.name = QStringLiteral("%1 %2").arg(base).arg(n);
        names << s.name;
    }
    return out;
}

void ObdAnswersDialog::accept()
{
    const ObdAnswerSpec s = spec();
    if (!s.vin.isEmpty() && s.vin.size() != 17) {
        QMessageBox::warning(this, windowTitle(),
                             tr("A VIN is 17 characters (letters and digits, no I, O or Q)."));
        m_vinEdit->setFocus();
        return;
    }
    if (s.pids.isEmpty() && !s.monitorStatus && !s.noTroubleCodes && s.vin.isEmpty()
        && s.ecuName.isEmpty()) {
        QMessageBox::warning(this, windowTitle(),
                             tr("Choose a channel for a PID, or something else to answer."));
        return;
    }
    QDialog::accept();
}

} // namespace ct
