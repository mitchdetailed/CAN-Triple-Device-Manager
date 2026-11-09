#include "event_log_dialog.h"

#include <QDialogButtonBox>
#include <QFile>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QTableWidget>
#include <QTextStream>
#include <QVBoxLayout>

#include "../protocol/device_link.h"

namespace ct {

namespace {

QString duration(quint32 s)
{
    return QStringLiteral("%1:%2:%3")
        .arg(s / 3600)
        .arg((s / 60) % 60, 2, 10, QLatin1Char('0'))
        .arg(s % 60, 2, 10, QLatin1Char('0'));
}

QString csvField(QString s)
{
    if (s.contains(QLatin1Char(',')) || s.contains(QLatin1Char('"')))
        s = QLatin1Char('"') + s.replace(QLatin1Char('"'), QStringLiteral("\"\"")) + QLatin1Char('"');
    return s;
}

} // namespace

QString eventLogWhen(const EventRecord &r, const EventLogHeader &now)
{
    if (r.kind == 0)
        return QStringLiteral("—");
    QString when = QStringLiteral("start %1, %2 in").arg(r.boot).arg(duration(r.time_s));
    if (r.boot == now.boot && now.time_s >= r.time_s)
        when += QStringLiteral(" (%1 ago)").arg(duration(now.time_s - r.time_s));
    return when;
}

EventLogDialog::EventLogDialog(DeviceLink *link, const device_session::EventLogState &state,
                               QWidget *parent, std::function<bool()> proveSend)
    : QDialog(parent), m_link(link), m_proveSend(std::move(proveSend))
{
    setWindowTitle(tr("Event Log"));
    auto *layout = new QVBoxLayout(this);
    m_summary = new QLabel;
    m_summary->setWordWrap(true);
    layout->addWidget(m_summary);
    m_table = new QTableWidget(0, 4);
    m_table->setObjectName(QStringLiteral("eventLogTable"));
    m_table->setHorizontalHeaderLabels({tr("#"), tr("When"), tr("What"), tr("Detail")});
    m_table->verticalHeader()->setVisible(false);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Stretch);
    layout->addWidget(m_table, 1);
    auto *buttons = new QHBoxLayout;
    auto *refresh = new QPushButton(tr("Refresh"));
    connect(refresh, &QPushButton::clicked, this, &EventLogDialog::onRefresh);
    m_clearButton = new QPushButton(tr("Clear…"));
    m_clearButton->setToolTip(tr("Empty the unit's log. Like a Send, it needs the Send password "
                                 "where the unit has one."));
    connect(m_clearButton, &QPushButton::clicked, this, &EventLogDialog::onClear);
    auto *save = new QPushButton(tr("Save As…"));
    save->setToolTip(tr("Write the log to a CSV file, for a support request."));
    connect(save, &QPushButton::clicked, this, &EventLogDialog::onSaveAs);
    buttons->addWidget(refresh);
    buttons->addWidget(m_clearButton);
    buttons->addWidget(save);
    buttons->addStretch();
    auto *close = new QDialogButtonBox(QDialogButtonBox::Close);
    connect(close, &QDialogButtonBox::rejected, this, &QDialog::reject);
    buttons->addWidget(close);
    layout->addLayout(buttons);
    display(state);
    resize(820, 520);
}

void EventLogDialog::display(const device_session::EventLogState &state)
{
    m_state = state;
    const EventLogHeader &h = state.header;
    m_summary->setText(
        tr("%1 of the %2 records the unit keeps, oldest dropped first. This is start %3, "
           "%4 since it began.")
            .arg(state.records.size())
            .arg(h.capacity)
            .arg(h.boot)
            .arg(duration(h.time_s)));
    m_table->setRowCount(int(state.records.size()));
    // Newest first: what happened last is what is being looked for.
    for (int i = 0; i < state.records.size(); ++i) {
        const EventRecord &r = state.records[state.records.size() - 1 - i];
        const QStringList cells = {QString::number(r.seq), eventLogWhen(r, h),
                                   device_session::eventLogWhat(r),
                                   device_session::eventLogDetail(r)};
        for (int c = 0; c < cells.size(); ++c)
            m_table->setItem(i, c, new QTableWidgetItem(cells[c]));
    }
    m_table->resizeColumnsToContents();
}

QStringList EventLogDialog::rowsForTest() const
{
    QStringList rows;
    for (int i = 0; i < m_table->rowCount(); ++i)
        rows << QStringLiteral("%1 | %2 | %3")
                    .arg(m_table->item(i, 1)->text(), m_table->item(i, 2)->text(),
                         m_table->item(i, 3)->text());
    return rows;
}

void EventLogDialog::onRefresh()
{
    device_session::EventLogState state;
    QString error;
    if (!device_session::readEventLog(m_link, &state, &error)) {
        QMessageBox::warning(this, windowTitle(), error.isEmpty() ? tr("No response") : error);
        return;
    }
    display(state);
}

void EventLogDialog::onClear()
{
    if (QMessageBox::question(this, windowTitle(),
                              tr("Empty the unit's event log? What it holds now cannot be read "
                                 "again; save it first if it may be wanted."))
        != QMessageBox::Yes)
        return;
    QString error;
    quint8 code = 0;
    bool cleared = device_session::clearEventLog(m_link, &error, &code);
    // Locked by the unit's Send password: proved as for a Send, then once more.
    if (!cleared && code == ERR_LOCKED && m_proveSend && m_proveSend())
        cleared = device_session::clearEventLog(m_link, &error, &code);
    if (!cleared) {
        QMessageBox::warning(this, windowTitle(),
                             code == ERR_LOCKED
                                 ? tr("Clearing the log needs the unit's Send password.")
                                 : (error.isEmpty() ? tr("The log could not be cleared.") : error));
        return;
    }
    onRefresh();
}

void EventLogDialog::onSaveAs()
{
    const QString path = QFileDialog::getSaveFileName(this, tr("Save Event Log"),
                                                      QStringLiteral("event-log.csv"),
                                                      tr("CSV files (*.csv)"));
    if (path.isEmpty())
        return;
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
        QMessageBox::warning(this, windowTitle(),
                             tr("Could not write %1:\n%2").arg(path, file.errorString()));
        return;
    }
    QTextStream out(&file);
    out << "seq,start,seconds into start,bus,what,detail\n";
    for (const EventRecord &r : std::as_const(m_state.records))
        out << r.seq << ',' << r.boot << ',' << r.time_s << ',' << r.bus << ','
            << csvField(device_session::eventLogWhat(r)) << ','
            << csvField(device_session::eventLogDetail(r)) << '\n';
}

} // namespace ct
