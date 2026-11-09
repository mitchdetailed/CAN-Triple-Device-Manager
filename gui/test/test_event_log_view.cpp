// Online > Event Log… (a CAN Triple 2.0 from firmware 2.1.0): the Manager's
// side of the unit's event log, against a fake unit that answers as the
// firmware's serial_proto.c does (the firmware's own log is test_event_log.c,
// and test_firmware_v2 holds the records' layout to its headers):
//
//   paging   seventy records read in pages of 32, oldest first, every one;
//   none     a unit that keeps no log answers ERR_INVALID_CMD: not an error;
//   bad      a reply this build cannot read is refused by name;
//   words    every kind of record said in words, its detail too;
//   window   the rows newest first, when each happened; Clear asks, is refused
//            for the Send password, proves it as a Send does, and clears.
#include <QApplication>
#include <QMessageBox>
#include <QPushButton>
#include <QTimer>

#include <cstdio>
#include <cstring>

#include "fake_device_link.h"
#include "../src/protocol/device_session.h"
#include "../src/ui/event_log_dialog.h"

using namespace ct;

static int fails = 0;
#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                  \
            ++fails;                                                                     \
        }                                                                                \
    } while (0)

namespace {

// A unit's log, answered as serial_proto.c answers it.
struct Unit {
    QList<EventRecord> records;
    quint16 capacity = 128;
    quint16 boot = 3;
    quint32 now = 600;
    bool locked = false;
    bool keepsLog = true;
    bool corrupt = false; // a reply with half a record
    int pages = 0;

    FakeDeviceLink::Reply answer(quint8 cmd, const QByteArray &p)
    {
        if (!keepsLog)
            return FakeDeviceLink::Reply::nack(ERR_INVALID_CMD);
        if (cmd == CMD_READ_EVENT_LOG) {
            if (p.size() != 3)
                return FakeDeviceLink::Reply::nack(ERR_INVALID_LEN);
            const quint16 first = quint16(quint8(p[0]) | (quint8(p[1]) << 8));
            const quint8 count = quint8(p[2]);
            if (count == 0 || count > EVLOG_READ_MAX)
                return FakeDeviceLink::Reply::nack(ERR_OUT_OF_BOUNDS);
            ++pages;
            EventLogHeader h{};
            h.held = quint16(records.size());
            h.capacity = capacity;
            h.first = first;
            h.boot = boot;
            h.time_s = now;
            QByteArray out(reinterpret_cast<const char *>(&h), int(sizeof(h)));
            for (int i = first; i < records.size() && i < first + count; ++i)
                out.append(reinterpret_cast<const char *>(&records[i]), int(sizeof(EventRecord)));
            if (corrupt)
                out.chop(5);
            return FakeDeviceLink::Reply::ack(out);
        }
        if (cmd == CMD_CLEAR_EVENT_LOG) {
            if (locked)
                return FakeDeviceLink::Reply::nack(ERR_LOCKED);
            EventRecord cleared{};
            cleared.seq = 1;
            cleared.time_s = now;
            cleared.boot = boot;
            cleared.kind = EVLOG_CLEARED;
            cleared.detail = evlogVersion(2, 1, 0);
            records = {cleared};
            return FakeDeviceLink::Reply::ack();
        }
        return FakeDeviceLink::Reply::nack(ERR_INVALID_CMD);
    }
};

EventRecord record(quint32 seq, quint16 boot, quint32 time, quint8 kind, quint8 bus = 0,
                   quint16 detail = 0)
{
    EventRecord r{};
    r.seq = seq;
    r.boot = boot;
    r.time_s = time;
    r.kind = kind;
    r.bus = bus;
    r.detail = detail;
    return r;
}

// While a question box is up, answer it Yes.
void answerYes()
{
    if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
        if (QAbstractButton *yes = box->button(QMessageBox::Yes))
            yes->click();
        else
            box->accept();
    }
}

void testPaging()
{
    std::printf("seventy records read in pages of 32, oldest first\n");
    Unit unit;
    for (quint32 i = 1; i <= 70; ++i)
        unit.records << record(i, 3, i * 2, EVLOG_BUS_OFF, quint8(1 + i % 3), 1);
    FakeDeviceLink link([&unit](quint8 c, const QByteArray &p) { return unit.answer(c, p); });
    device_session::EventLogState state;
    QString error;
    CHECK(device_session::readEventLog(&link, &state, &error));
    CHECK(state.supported && state.records.size() == 70 && unit.pages == 3);
    CHECK(state.header.held == 70 && state.header.capacity == 128 && state.header.boot == 3);
    bool ordered = true;
    for (int i = 0; i < state.records.size(); ++i)
        ordered = ordered && state.records[i].seq == quint32(i + 1);
    CHECK(ordered);
    // The requests: first 0, 32, 64, each for 32.
    QList<quint16> firsts;
    for (const auto &s : link.sent)
        if (s.first == CMD_READ_EVENT_LOG && s.second.size() == 3) {
            firsts << quint16(quint8(s.second[0]) | (quint8(s.second[1]) << 8));
            CHECK(quint8(s.second[2]) == EVLOG_READ_MAX);
        }
    CHECK(firsts == (QList<quint16>{0, 32, 64}));
}

void testNoneAndBad()
{
    std::printf("a unit that keeps none; a reply this build cannot read\n");
    Unit none;
    none.keepsLog = false;
    FakeDeviceLink a([&none](quint8 c, const QByteArray &p) { return none.answer(c, p); });
    device_session::EventLogState state;
    QString error;
    CHECK(device_session::readEventLog(&a, &state, &error) && !state.supported && error.isEmpty());

    Unit bad;
    bad.records << record(1, 1, 0, EVLOG_START);
    bad.corrupt = true;
    FakeDeviceLink b([&bad](quint8 c, const QByteArray &p) { return bad.answer(c, p); });
    CHECK(!device_session::readEventLog(&b, &state, &error)
          && error.contains(QStringLiteral("newer Device Manager")));
    EventLogHeader h{};
    QList<EventRecord> page;
    CHECK(!device_session::parseEventLogPage(QByteArray(11, '\0'), &h, &page));
    CHECK(device_session::parseEventLogPage(QByteArray(12 + 32, '\0'), &h, &page) && page.size() == 2);
}

void testWords()
{
    std::printf("every kind of record in words\n");
    using device_session::eventLogDetail;
    using device_session::eventLogWhat;
    CHECK(eventLogWhat(record(1, 1, 0, EVLOG_START)) == QStringLiteral("Started"));
    CHECK(eventLogDetail(record(1, 1, 0, EVLOG_START, 0, RESET_REASON_IWDG)).contains(QStringLiteral("watchdog")));
    CHECK(eventLogDetail(record(1, 1, 0, EVLOG_FIRMWARE, 0, evlogVersion(2, 1, 0)))
          == QStringLiteral("firmware 2.1.0"));
    CHECK(eventLogDetail(record(1, 1, 0, EVLOG_CLEARED, 0, evlogVersion(2, 0, 12)))
          == QStringLiteral("firmware 2.0.12"));
    CHECK(eventLogWhat(record(1, 1, 0, EVLOG_BUS_OFF, 2, 3)) == QStringLiteral("CAN 2 went bus-off"));
    CHECK(eventLogDetail(record(1, 1, 0, EVLOG_BUS_OFF, 2, 3)) == QStringLiteral("3 times since the last record"));
    CHECK(eventLogDetail(record(1, 1, 0, EVLOG_BUS_OFF, 2, 1)).isEmpty());
    CHECK(eventLogDetail(record(1, 1, 0, EVLOG_ERROR_PASSIVE, 1, (130 << 8) | 7))
          == QStringLiteral("transmit errors 130, receive errors 7"));
    CHECK(eventLogDetail(record(1, 1, 0, EVLOG_SUPPLY_LOW, 0, 742)) == QStringLiteral("to 7.42 V"));
    CHECK(eventLogDetail(record(1, 1, 0, EVLOG_SUPPLY_RESTORED, 0, 655))
          == QStringLiteral("it went as low as 6.55 V"));
    CHECK(eventLogDetail(record(1, 1, 0, EVLOG_CONFIG_REFUSED, 0, CONFIG_STATUS_WRONG_DEVICE))
          .contains(QStringLiteral("another unit")));
    CHECK(eventLogWhat(record(1, 1, 0, EVLOG_ASLEEP)).startsWith(QStringLiteral("Asleep")));
    CHECK(eventLogWhat(record(1, 1, 0, EVLOG_AWAKE)) == QStringLiteral("Awake"));
    CHECK(eventLogWhat(record(1, 1, 0, EVLOG_SCRIPT_FAULT)).contains(QStringLiteral("script")));
    CHECK(eventLogWhat(record(5, 0, 0, 0)).contains(QStringLiteral("lost")));
    // When: the start and how far into it; the start running now, how long ago.
    EventLogHeader now{};
    now.boot = 4;
    now.time_s = 3725;
    CHECK(eventLogWhen(record(1, 4, 125, EVLOG_START), now)
          == QStringLiteral("start 4, 0:02:05 in (1:00:00 ago)"));
    CHECK(eventLogWhen(record(1, 3, 61, EVLOG_START), now) == QStringLiteral("start 3, 0:01:01 in"));
}

void testWindow()
{
    std::printf("the window: newest first; Clear proves the Send password and clears\n");
    Unit unit;
    unit.records << record(1, 3, 0, EVLOG_START, 0, RESET_REASON_POWER_ON)
                 << record(2, 3, 0, EVLOG_FIRMWARE, 0, evlogVersion(2, 1, 0))
                 << record(3, 3, 400, EVLOG_SUPPLY_LOW, 0, 701);
    unit.locked = true;
    FakeDeviceLink link([&unit](quint8 c, const QByteArray &p) { return unit.answer(c, p); });
    device_session::EventLogState state;
    QString error;
    CHECK(device_session::readEventLog(&link, &state, &error));
    int proved = 0;
    EventLogDialog dialog(&link, state, nullptr, [&]() {
        ++proved;
        unit.locked = false; // the password proved
        return true;
    });
    const QStringList rows = dialog.rowsForTest();
    CHECK(rows.size() == 3);
    if (rows.size() == 3) {
        CHECK(rows[0] == QStringLiteral("start 3, 0:06:40 in (0:03:20 ago) | Supply dipped | to 7.01 V"));
        CHECK(rows[2].contains(QStringLiteral("Started | power on")));
    }
    QPushButton *clear = nullptr;
    for (QPushButton *b : dialog.findChildren<QPushButton *>())
        if (b->text() == QStringLiteral("Clear…"))
            clear = b;
    CHECK(clear != nullptr);
    if (!clear)
        return;
    QTimer yes;
    QObject::connect(&yes, &QTimer::timeout, &answerYes);
    yes.start(20);
    clear->click();
    yes.stop();
    CHECK(proved == 1 && link.countOf(CMD_CLEAR_EVENT_LOG) == 2);
    const QStringList after = dialog.rowsForTest();
    CHECK(after.size() == 1 && after.value(0).contains(QStringLiteral("Log cleared | firmware 2.1.0")));
}

} // namespace

int main(int argc, char **argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    testPaging();
    testNoneAndBad();
    testWords();
    testWindow();
    if (fails) {
        std::printf("test_event_log_view: %d FAILURES\n", fails);
        return 1;
    }
    std::printf("test_event_log_view: all checks passed\n");
    return 0;
}
