#pragma once

// Online > Event Log…: what happened to a CAN Triple 2.0 (firmware 2.1.0), as
// it keeps it across power cycles — its starts and why, new firmware, buses
// going bus-off, supply dips, script faults, vehicle sleep. Newest first;
// Refresh reads it again, Clear empties it (gated as a Send is), Save As writes
// it to a CSV file for a support request.

#include <QDialog>

#include <functional>

#include "../protocol/device_session.h"

class QLabel;
class QPushButton;
class QTableWidget;

namespace ct {

class DeviceLink;

class EventLogDialog : public QDialog
{
    Q_OBJECT
public:
    // `proveSend` asks for the unit's Send password, as a Send does, when a
    // clear is refused for it; true once proved (the clear is then tried again).
    EventLogDialog(DeviceLink *link, const device_session::EventLogState &state,
                   QWidget *parent = nullptr, std::function<bool()> proveSend = {});

    // The rows as shown, newest first, for a test: when, what, detail.
    QStringList rowsForTest() const;

private:
    void display(const device_session::EventLogState &state);
    void onRefresh();
    void onClear();
    void onSaveAs();

    DeviceLink *m_link;
    std::function<bool()> m_proveSend;
    device_session::EventLogState m_state;
    QLabel *m_summary = nullptr;
    QTableWidget *m_table = nullptr;
    QPushButton *m_clearButton = nullptr;
};

// When a record happened, as the log can say it: the start it was in and how
// long after that start; for the start running now, how long ago too.
QString eventLogWhen(const EventRecord &r, const EventLogHeader &now);

} // namespace ct
