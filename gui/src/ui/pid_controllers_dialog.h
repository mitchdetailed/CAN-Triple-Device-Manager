// "PID Controllers" (Calculations menu) — grid editor for
// Configuration::pidRows, mapping 1:1 onto the CAN Triple 2.0's PID controller
// table (firmware 2.1.0). A controller drives its output channel so that a
// measured channel follows a setpoint, on every 10 ms pass.
#pragma once

#include <QDialog>

#include "../model/configuration.h"

class QPushButton;
class QTreeWidget;

namespace ct {

class PidControllersDialog : public QDialog
{
    Q_OBJECT
public:
    explicit PidControllersDialog(Configuration *config, QWidget *parent = nullptr);

private:
    void rebuild();
    void onAdd();
    void onChange();
    void onRemove();
    // ↑ Move Up / ↓ Move Down: swaps the selected row with its neighbour in the
    // working copy and follows it. Row order is evaluation order.
    void onMove(int delta);
    void updateButtons();

    Configuration *m_config;
    QList<PidRow> m_rows; // working copy, committed on OK
    QTreeWidget *m_tree;
    QPushButton *m_addButton;
    QPushButton *m_changeButton;
    QPushButton *m_removeButton;
    QPushButton *m_upButton;
    QPushButton *m_downButton;
};

} // namespace ct
