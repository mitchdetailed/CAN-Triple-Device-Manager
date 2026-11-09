#pragma once

// Communications > OBD-II…: makes the diagnostic answers (On Request) that let
// an OBD-II scan tool read the unit as an ECU (model/obd_answers.h): the bus and
// the ECU's addresses, a source channel for each PID it should answer, the
// trouble-code and monitor answers, the VIN and the ECU's name. A CAN Triple
// 2.0 from firmware 2.1.0.

#include <QDialog>
#include <QList>

#include "../model/obd_answers.h"

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QRadioButton;
class QSpinBox;
class QTableWidget;

namespace ct {

class Configuration;

class ObdAnswersDialog : public QDialog
{
    Q_OBJECT
public:
    ObdAnswersDialog(const Configuration *config, int busIndex, QWidget *parent = nullptr);

    int busIndex() const;
    ObdAnswerSpec spec() const;
    // The answers, named apart from `taken` (the bus's names now).
    QList<CommsSection> answers(const QStringList &taken) const;

    void accept() override;

private:
    void updateAddresses();

    const Configuration *m_config;
    QComboBox *m_busCombo = nullptr;
    QRadioButton *m_standardRadio = nullptr;
    QRadioButton *m_extendedRadio = nullptr;
    QSpinBox *m_ecuSpin = nullptr;
    QLabel *m_addressesLabel = nullptr;
    QComboBox *m_padCombo = nullptr;
    QTableWidget *m_pidTable = nullptr; // column 0 the PID (checkable), 3 the channel combo
    QCheckBox *m_monitorCheck = nullptr;
    QCheckBox *m_codesCheck = nullptr;
    QLineEdit *m_vinEdit = nullptr;
    QLineEdit *m_nameEdit = nullptr;
};

} // namespace ct
