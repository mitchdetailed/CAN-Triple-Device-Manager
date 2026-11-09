#include "obd_answers.h"

#include <algorithm>

#include <QHash>

#include "configuration.h"

namespace ct {

const QList<ObdPid> &obdPids()
{
    // SAE J1979 / ISO 15031-5, the PIDs a dash, a phone app or a scan tool
    // asks for most. Physical = raw x factor + offset; a value outside the
    // PID's range is held at its end, as any channel row's is.
    static const QList<ObdPid> pids = {
        {0x04, "Calculated engine load", "%", 1, 100.0 / 255.0, 0.0},
        {0x05, "Engine coolant temperature", "°C", 1, 1.0, -40.0},
        {0x06, "Short term fuel trim, bank 1", "%", 1, 100.0 / 128.0, -100.0},
        {0x07, "Long term fuel trim, bank 1", "%", 1, 100.0 / 128.0, -100.0},
        {0x0A, "Fuel pressure (gauge)", "kPa", 1, 3.0, 0.0},
        {0x0B, "Intake manifold absolute pressure", "kPa", 1, 1.0, 0.0},
        {0x0C, "Engine speed", "rpm", 2, 0.25, 0.0},
        {0x0D, "Vehicle speed", "km/h", 1, 1.0, 0.0},
        {0x0E, "Timing advance", "° before TDC", 1, 0.5, -64.0},
        {0x0F, "Intake air temperature", "°C", 1, 1.0, -40.0},
        {0x10, "Mass air flow rate", "g/s", 2, 0.01, 0.0},
        {0x11, "Throttle position", "%", 1, 100.0 / 255.0, 0.0},
        {0x1F, "Run time since engine start", "s", 2, 1.0, 0.0},
        {0x23, "Fuel rail gauge pressure", "kPa", 2, 10.0, 0.0},
        {0x2F, "Fuel tank level", "%", 1, 100.0 / 255.0, 0.0},
        {0x33, "Absolute barometric pressure", "kPa", 1, 1.0, 0.0},
        {0x42, "Control module voltage", "V", 2, 0.001, 0.0},
        {0x44, "Commanded air-fuel equivalence ratio", "lambda", 2, 2.0 / 65536.0, 0.0},
        {0x46, "Ambient air temperature", "°C", 1, 1.0, -40.0},
        {0x49, "Accelerator pedal position D", "%", 1, 100.0 / 255.0, 0.0},
        {0x5C, "Engine oil temperature", "°C", 1, 1.0, -40.0},
        {0x5E, "Engine fuel rate", "L/h", 2, 0.05, 0.0},
    };
    return pids;
}

const ObdPid *obdPidFor(int pid)
{
    for (const ObdPid &p : obdPids())
        if (p.pid == pid)
            return &p;
    return nullptr;
}

quint32 ObdAddresses::request() const
{
    return extended ? (0x18DA00F1u | (quint32(ecu & 0xFF) << 8)) : quint32(0x7E0 + qBound(0, ecu, 7));
}

quint32 ObdAddresses::answer() const
{
    return extended ? (0x18DAF100u | quint32(ecu & 0xFF)) : quint32(0x7E8 + qBound(0, ecu, 7));
}

quint32 ObdAddresses::functional() const
{
    return extended ? 0x18DB33F1u : 0x7DFu;
}

quint32 obdSupportedBits(const QList<int> &pids, int base)
{
    quint32 bits = 0;
    for (const int p : pids) {
        if (p > base && p <= base + 0x20)
            bits |= 1u << (32 - (p - base));
        if (p > base + 0x20)
            bits |= 1u; // one further on: the tool asks for the next block
    }
    return bits;
}

namespace {

QString hex2(int v)
{
    return QStringLiteral("%1").arg(v & 0xFF, 2, 16, QLatin1Char('0')).toUpper();
}

QByteArray bytes(std::initializer_list<int> list)
{
    QByteArray out;
    for (const int b : list)
        out.append(char(b & 0xFF));
    return out;
}

void appendBigEndian(QByteArray &out, quint32 v)
{
    for (int shift = 24; shift >= 0; shift -= 8)
        out.append(char((v >> shift) & 0xFF));
}

QString pidList(QList<int> pids)
{
    std::sort(pids.begin(), pids.end());
    QStringList parts;
    for (const int p : pids)
        parts << hex2(p);
    return parts.isEmpty() ? QStringLiteral("none") : parts.join(QLatin1Char(' '));
}

} // namespace

QList<CommsSection> buildObdAnswers(const ObdAnswerSpec &spec)
{
    QList<CommsSection> out;
    const auto answer = [&spec](const QString &name, const QByteArray &request,
                                const QByteArray &fixed, int length) {
        CommsSection s;
        s.name = name;
        s.device = SectionDevice::TransmitMessage;
        s.alignment = SectionAlignment::Normal; // OBD-II's numbers are big-endian
        s.baseAddress = spec.addresses.answer();
        s.extended = spec.addresses.extended;
        s.messageLengthBytes = length;
        s.txMode = CommsSection::TxMode::OnRequest;
        s.diagRequestAddress = spec.addresses.request();
        s.diagFunctional = true;
        s.diagFunctionalAddress = spec.addresses.functional();
        s.diagRequest = request;
        s.diagFixed = fixed;
        s.diagPadByte = spec.padByte;
        return s;
    };

    // The mode 01 PIDs given a channel, in PID order, and every PID the
    // supported answers then say: those, and 01 01 when it is answered.
    QList<QPair<int, QString>> pids;
    for (const auto &p : spec.pids)
        if (obdPidFor(p.first) && !p.second.trimmed().isEmpty())
            pids << QPair<int, QString>(p.first, p.second.trimmed());
    std::sort(pids.begin(), pids.end(),
              [](const QPair<int, QString> &a, const QPair<int, QString> &b) { return a.first < b.first; });
    QList<int> supported;
    for (const auto &p : pids)
        if (!supported.contains(p.first))
            supported << p.first;
    if (spec.monitorStatus)
        supported << 0x01;
    std::sort(supported.begin(), supported.end());

    // 01 00 always, then a block's answer for as long as a PID lies past it.
    const int last = supported.isEmpty() ? 0 : supported.last();
    for (int base = 0; base == 0 || last > base; base += 0x20) {
        QByteArray fixed = bytes({0x41, base});
        appendBigEndian(fixed, obdSupportedBits(supported, base));
        out << answer(QStringLiteral("OBD 01 %1 PIDs supported").arg(hex2(base)),
                      bytes({0x01, base}), fixed, 0);
    }
    if (spec.monitorStatus)
        out << answer(QStringLiteral("OBD 01 01 Monitor status"), bytes({0x01, 0x01}),
                      bytes({0x41, 0x01, 0x00, 0x00, 0x00, 0x00}), 0);
    for (const auto &p : pids) {
        const ObdPid *pid = obdPidFor(p.first);
        CommsSection s = answer(QStringLiteral("OBD 01 %1 %2")
                                    .arg(hex2(pid->pid), QString::fromUtf8(pid->name)),
                                bytes({0x01, pid->pid}), bytes({0x41, pid->pid}), pid->bytes);
        CommsChannelRow row;
        row.channelName = p.second;
        // Big-endian, its least significant bit in the last byte (DBC numbering).
        row.startBit = (pid->bytes - 1) * 8;
        row.bitLength = pid->bytes * 8;
        row.dbcType = int(DbcType::Unsigned);
        // A transmit row packs raw = (physical + offset) / factor (comms_types.h),
        // so the standard's raw = (physical - offset) / factor is its negation.
        row.dbcFactor = pid->factor;
        row.dbcOffset = -pid->offset;
        s.rows << row;
        out << s;
    }
    if (spec.noTroubleCodes) {
        out << answer(QStringLiteral("OBD 03 Stored trouble codes"), bytes({0x03}),
                      bytes({0x43, 0x00}), 0);
        out << answer(QStringLiteral("OBD 04 Clear trouble codes"), bytes({0x04}),
                      bytes({0x44}), 0);
        out << answer(QStringLiteral("OBD 07 Pending trouble codes"), bytes({0x07}),
                      bytes({0x47, 0x00}), 0);
    }
    const QString vin = spec.vin.trimmed();
    const QString ecuName = spec.ecuName.trimmed();
    if (!vin.isEmpty() || !ecuName.isEmpty()) {
        QList<int> mode9;
        if (!vin.isEmpty())
            mode9 << 0x02;
        if (!ecuName.isEmpty())
            mode9 << 0x0A;
        QByteArray fixed = bytes({0x49, 0x00});
        appendBigEndian(fixed, obdSupportedBits(mode9, 0));
        out << answer(QStringLiteral("OBD 09 00 PIDs supported"), bytes({0x09, 0x00}), fixed, 0);
    }
    if (!vin.isEmpty())
        out << answer(QStringLiteral("OBD 09 02 VIN"), bytes({0x09, 0x02}),
                      bytes({0x49, 0x02, 0x01}) + vin.toLatin1().left(17), 0);
    if (!ecuName.isEmpty()) {
        QByteArray name = ecuName.toLatin1().left(20);
        name.append(QByteArray(20 - name.size(), '\0'));
        out << answer(QStringLiteral("OBD 09 0A ECU name"), bytes({0x09, 0x0A}),
                      bytes({0x49, 0x0A, 0x01}) + name, 0);
    }
    return out;
}

QList<QPair<QString, QString>> obdSupportedMismatches(const Configuration &config, int busIdx)
{
    QList<QPair<QString, QString>> out;
    if (busIdx < 0 || busIdx > 2)
        return out;
    const QList<CommsSection> &sections = config.bus[busIdx].sections;
    const auto key = [](const CommsSection &s) {
        return QStringLiteral("%1:%2").arg(s.extended ? 1 : 0).arg(s.diagRequestAddress);
    };
    const auto mode1 = [](const CommsSection &s, int *pid) {
        if (!s.isDiagAnswer() || s.diagRequest.size() != 2 || quint8(s.diagRequest[0]) != 0x01)
            return false;
        *pid = quint8(s.diagRequest[1]);
        return true;
    };
    // The mode 01 PIDs each address answers, and the "supported" answers it has.
    QHash<QString, QList<int>> answered;
    QHash<QString, QList<int>> blocks;
    QHash<QString, QString> firstOf; // a block's first data answer, by "address|base"
    for (const CommsSection &s : sections) {
        int pid = 0;
        if (!mode1(s, &pid))
            continue;
        if (pid % 0x20 == 0) {
            blocks[key(s)] << pid;
            continue;
        }
        answered[key(s)] << pid;
        const QString blockKey = key(s) + QLatin1Char('|') + QString::number(pid - 1 - (pid - 1) % 0x20);
        if (!firstOf.contains(blockKey))
            firstOf.insert(blockKey, s.name);
    }
    for (const CommsSection &s : sections) {
        int base = 0;
        if (!mode1(s, &base) || base % 0x20 != 0)
            continue;
        if (s.diagFixed.size() != 6 || quint8(s.diagFixed[0]) != 0x41
            || quint8(s.diagFixed[1]) != base || s.messageLengthBytes != 0)
            continue; // not a plain bitmap: the author's own answer
        quint32 said = 0;
        for (int i = 2; i < 6; ++i)
            said = (said << 8) | quint8(s.diagFixed[i]);
        const QList<int> pids = answered.value(key(s));
        const quint32 want = obdSupportedBits(pids, base);
        if (said == want)
            continue;
        QList<int> saidList, wantList;
        for (int p = base + 1; p <= base + 0x20; ++p) {
            if (said & (1u << (32 - (p - base))))
                saidList << p;
            if (want & (1u << (32 - (p - base))))
                wantList << p;
        }
        out << QPair<QString, QString>(
            s.name, QStringLiteral("says the PIDs %1 are supported, but this address answers %2 "
                                   "(edit its answer, or make the OBD-II answers again)")
                        .arg(pidList(saidList), pidList(wantList)));
    }
    // A PID whose block nothing says is supported: a scan tool never asks for it.
    for (auto it = firstOf.cbegin(); it != firstOf.cend(); ++it) {
        const int bar = int(it.key().indexOf(QLatin1Char('|')));
        const QString address = it.key().left(bar);
        const int base = it.key().mid(bar + 1).toInt();
        if (blocks.value(address).contains(base))
            continue;
        out << QPair<QString, QString>(
            it.value(), QStringLiteral("answers a mode 01 PID, but nothing on its address answers "
                                       "01 %1 (PIDs supported), which a scan tool asks first")
                            .arg(hex2(base)));
    }
    return out;
}

} // namespace ct
