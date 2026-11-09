#include "dbc_export.h"

#include <QMap>
#include <QSet>
#include <QtAlgorithms>

#include <algorithm>
#include <cmath>

#include "configuration.h"

namespace ct {

int lsbToDbcStartBit(int lsb, int bitLength, bool bigEndian)
{
    if (lsb < 0)
        return -1;
    if (!bigEndian)
        return lsb; // Intel: the DBC start bit is the least significant bit
    // Motorola: toward the most significant bit - up within a byte, and from a
    // byte's bit 7 to bit 0 of the byte BEFORE it, the sawtooth that
    // dbcStartBitToLsb walks the other way.
    int byteIndex = lsb / 8;
    int bitIndex = lsb % 8;
    for (int i = 1; i < bitLength; ++i) {
        if (bitIndex == 7) {
            bitIndex = 0;
            byteIndex -= 1;
        } else {
            bitIndex += 1;
        }
    }
    return byteIndex < 0 ? -1 : byteIndex * 8 + bitIndex;
}

QString dbcIdentifier(const QString &name)
{
    const QString plain = name.simplified();
    QString out;
    out.reserve(plain.size() + 1);
    for (const QChar c : plain) {
        const char16_t u = c.unicode();
        const bool keep = (u >= u'A' && u <= u'Z') || (u >= u'a' && u <= u'z')
                          || (u >= u'0' && u <= u'9') || u == u'_';
        out += keep ? c : QLatin1Char('_');
    }
    if (out.isEmpty() || out.front().isDigit())
        out.prepend(QLatin1Char('_'));
    return out;
}

QString dbcNumber(double v)
{
    if (v == 0.0)
        return QStringLiteral("0"); // never "-0"
    // A whole number as one, not "4e+01" - the shortest %g that reads back.
    if (std::fabs(v) < 1e15 && v == std::floor(v))
        return QString::number(qint64(v));
    for (int precision = 1; precision < 17; ++precision) {
        const QString s = QString::number(v, 'g', precision);
        if (s.toDouble() == v)
            return s;
    }
    return QString::number(v, 'g', 17);
}

namespace {

const QString kUnitNode = QStringLiteral("CAN_Triple"); // the node this unit is
const QString kNoNode = QStringLiteral("Vector__XXX");   // DBC's "no node"

// One SG_ line.
struct Signal {
    QString name;
    QString mux; // "", "M" or "m<n>"
    int start = 0; // as DBC numbers it
    int length = 1;
    bool bigEndian = false;
    bool isSigned = false;
    bool ieee = false;
    double factor = 1.0;
    double offset = 0.0;
    double min = 0.0;
    double max = 0.0;
    QString unit;
    QString receiver;
    QMap<qint64, QString> values; // VAL_: raw value -> name
};

// One BO_ block.
struct Message {
    quint32 rawId = 0; // bit 31 set for an extended identifier
    quint32 canId = 0;
    bool extended = false;
    bool fd = false;
    QString name;
    QString title; // the section's own name, a comment where it differs
    int dlc = 8;
    QString transmitter;
    int cycleMs = 0;
    QList<Signal> sigs;
};

QString quoted(QString text)
{
    text.replace(QLatin1Char('"'), QLatin1Char('\''));
    return QLatin1Char('"') + text + QLatin1Char('"');
}

// The raw span of a field of `length` bits.
void rawSpan(int length, bool isSigned, double *lo, double *hi)
{
    const int n = std::clamp(length, 1, 64);
    *lo = isSigned ? -std::pow(2.0, n - 1) : 0.0;
    *hi = isSigned ? std::pow(2.0, n - 1) - 1.0 : std::pow(2.0, n) - 1.0;
}

// The multiplexor a compound message's identifiers are: the same bytes under
// the same mask in every identifier in use, the mask one run of bits, and a
// value of its own for each. False, with why, when they are not.
struct Mux {
    int startBit = 0;  // its least significant bit, Intel order
    int bitLength = 0;
    QList<int> used;   // the identifiers in use, in order
    QList<int> values; // the value each selects
};

bool muxOf(const CommsSection &s, Mux *mux, QString *why)
{
    int offset = -1;
    quint32 mask = 0;
    for (int i = 0; i < s.identifiers.size(); ++i) {
        const CompoundIdentifier &id = s.identifiers[i];
        if (!id.configured && id.rows.isEmpty())
            continue;
        if (offset < 0) {
            offset = id.byteOffset;
            mask = id.idMask;
        } else if (id.byteOffset != offset || id.idMask != mask) {
            *why = QStringLiteral("its identifiers do not all compare the same bytes under the "
                                  "same mask");
            return false;
        }
        mux->used.append(i);
    }
    if (offset < 0 || mask == 0u) {
        *why = QStringLiteral("it has no identifier in use");
        return false;
    }
    const int low = int(qCountTrailingZeroBits(mask));
    const quint32 run = mask >> low;
    if ((run & (run + 1u)) != 0u) {
        *why = QStringLiteral("its mask is not one run of bits");
        return false;
    }
    // The selector's window is read low byte first, so the run is one Intel
    // field of the frame.
    mux->startBit = offset * 8 + low;
    mux->bitLength = int(qPopulationCount(mask));
    for (int i : mux->used) {
        const int value = int((s.identifiers[i].id & mask) >> low);
        if (mux->values.contains(value)) {
            *why = QStringLiteral("two of its identifiers select the same value");
            return false;
        }
        mux->values.append(value);
    }
    return true;
}

bool sameRow(const CommsChannelRow &a, const CommsChannelRow &b)
{
    return a.channelName.compare(b.channelName, Qt::CaseInsensitive) == 0
           && a.startBit == b.startBit && a.bitLength == b.bitLength && a.dbcType == b.dbcType
           && a.dbcFactor == b.dbcFactor && a.dbcOffset == b.dbcOffset;
}

} // namespace

DbcExport exportDbc(const Configuration &config, int busIndex, const QString &toolVersion)
{
    const int index = qBound(0, busIndex, 2);
    return exportDbc(config.bus[index], config.catalog(), index, toolVersion);
}

DbcExport exportDbc(const BusConfig &bus, const ChannelCatalog &catalog, int busIndex,
                    const QString &toolVersion)
{
    DbcExport out;
    QList<Message> messages;
    QSet<QString> messageNames;
    QSet<quint64> written;
    bool anyFd = bus.isFd();

    for (const CommsSection &s : bus.sections) {
        const QString title =
            s.name.trimmed().isEmpty()
                ? QStringLiteral("0x%1").arg(QString::number(s.baseAddress, 16).toUpper())
                : s.name.trimmed();
        if (s.device == SectionDevice::Off || s.isRelay())
            continue;
        if (s.protection >= CommsProtection::Hidden) {
            out.notes.append(QStringLiteral("'%1' is marked %2, and its layout is what the "
                                            "marking withholds: left out (lower the marking "
                                            "to export it)")
                                 .arg(title, s.protection == CommsProtection::Hidden
                                                 ? QStringLiteral("Hidden")
                                                 : QStringLiteral("Protected")));
            continue;
        }
        if (s.isUds() || s.isDiagAnswer()) {
            out.notes.append(QStringLiteral("'%1' %2: its data travels in ISO 15765-2 frames "
                                            "rather than one frame's layout, so it is left out")
                                 .arg(title, s.isUds()
                                                 ? QStringLiteral("is a UDS request")
                                                 : QStringLiteral("answers diagnostic requests")));
            continue;
        }
        const quint64 key = (quint64(s.extended ? 1u : 0u) << 32) | s.baseAddress;
        if (written.contains(key)) {
            out.notes.append(QStringLiteral("'%1' has the identifier 0x%2 of a message already "
                                            "written, and a DBC names each identifier once: "
                                            "left out")
                                 .arg(title, QString::number(s.baseAddress, 16).toUpper()));
            continue;
        }

        const bool tx = s.isTransmit();
        const bool bigEndian = s.alignment == SectionAlignment::Normal;
        Message m;
        m.canId = s.baseAddress;
        m.extended = s.extended;
        m.rawId = s.extended ? (s.baseAddress | 0x80000000u) : s.baseAddress;
        m.fd = s.fd;
        m.dlc = s.messageLengthBytes;
        m.transmitter = tx ? kUnitNode : kNoNode;
        m.title = title;
        const QString base = dbcIdentifier(title);
        m.name = base;
        for (int n = 2; messageNames.contains(m.name.toLower()); ++n)
            m.name = base + QStringLiteral("_%1").arg(n);
        if (tx && s.txMode == CommsSection::TxMode::Standard && s.cyclic && !s.scriptSent)
            m.cycleMs = s.transmitPeriodMs > 0 ? s.transmitPeriodMs
                                               : qRound(1000.0 / qMax(1, s.transmitRateHz));
        if (s.isReceive() && s.rxMasked)
            out.notes.append(QStringLiteral("'%1' receives every identifier its mask matches; "
                                            "the file names 0x%2 alone")
                                 .arg(title, QString::number(s.baseAddress, 16).toUpper()));

        QSet<QString> sigNames;
        const auto uniqueSignal = [&sigNames](const QString &wanted) {
            const QString first = dbcIdentifier(wanted);
            QString name = first;
            for (int n = 2; sigNames.contains(name.toLower()); ++n)
                name = first + QStringLiteral("_%1").arg(n);
            sigNames.insert(name.toLower());
            return name;
        };
        // A field the unit fills itself (an alive counter, a checksum): what a
        // receiver of the message needs to find it.
        const auto addField = [&](const QString &wanted, int lsb, int bits, double lo,
                                  double hi) {
            Signal g;
            g.length = bits;
            g.bigEndian = bigEndian;
            g.start = lsbToDbcStartBit(lsb, bits, bigEndian);
            if (g.start < 0)
                return;
            g.min = lo;
            g.max = hi;
            g.receiver = tx ? kNoNode : kUnitNode;
            g.name = uniqueSignal(wanted);
            m.sigs.append(g);
        };
        // One row as an SG_ line.
        const auto addRow = [&](const CommsChannelRow &row, const QString &muxTag) {
            Signal g;
            g.ieee = row.dbcType == int(DbcType::IEEE754);
            g.length = g.ieee ? 32 : row.bitLength;
            g.bigEndian = bigEndian;
            g.start = lsbToDbcStartBit(row.startBit, g.length, bigEndian);
            if (g.start < 0) {
                out.notes.append(QStringLiteral("'%1', %2: its field runs past the start of "
                                                "the frame, so it is left out")
                                     .arg(title, row.channelName));
                return;
            }
            g.isSigned = g.ieee || row.dbcType == int(DbcType::Signed);
            g.factor = row.dbcFactor;
            // A transmit row ADDS its Offset before dividing; the file's offset
            // is the one a receiver decodes with, its negation.
            g.offset = tx ? (row.dbcOffset == 0.0 ? 0.0 : -row.dbcOffset) : row.dbcOffset;
            const Channel ch = catalog.findByName(row.channelName);
            if (ch.isValid())
                g.unit = ch.unit;
            double rawLo = 0.0, rawHi = 0.0;
            rawSpan(g.length, g.isSigned, &rawLo, &rawHi);
            if (ch.isValid() && ch.minValue < ch.maxValue
                && !(ch.minValue <= -1e9 && ch.maxValue >= 1e9)) {
                g.min = ch.minValue;
                g.max = ch.maxValue;
            } else if (!g.ieee) {
                const double a = rawLo * g.factor + g.offset;
                const double b = rawHi * g.factor + g.offset;
                g.min = std::min(a, b);
                g.max = std::max(a, b);
            }
            // The channel's value names, each at the raw value that decodes to it.
            if (ch.isValid() && !g.ieee && g.factor != 0.0) {
                for (auto it = ch.enumLabels.constBegin(); it != ch.enumLabels.constEnd(); ++it) {
                    const double raw = (double(it.key()) - g.offset) / g.factor;
                    const double whole = std::round(raw);
                    if (std::fabs(raw - whole) < 1e-6 && whole >= rawLo && whole <= rawHi
                        && !it.value().trimmed().isEmpty())
                        g.values.insert(qint64(whole), it.value().trimmed());
                }
            }
            g.receiver = tx ? kNoNode : kUnitNode;
            g.mux = muxTag;
            g.name = uniqueSignal(row.channelName);
            m.sigs.append(g);
        };

        if (s.compound) {
            Mux mux;
            QString why;
            if (!muxOf(s, &mux, &why)) {
                out.notes.append(QStringLiteral("'%1' is compound, and %2 - a DBC multiplexor "
                                                "is one field of the frame, so it is left out")
                                     .arg(title, why));
                continue;
            }
            Signal selector;
            selector.name = uniqueSignal(QStringLiteral("Multiplexor"));
            selector.mux = QStringLiteral("M");
            selector.start = mux.startBit;
            selector.length = mux.bitLength;
            selector.max = std::pow(2.0, mux.bitLength) - 1.0;
            selector.receiver = tx ? kNoNode : kUnitNode;
            m.sigs.append(selector);
            // A row every identifier carries alike is a signal of every value
            // (the importer copies such a signal into each identifier); the
            // rest are m<n>. With one identifier there is nothing to share.
            QList<CommsChannelRow> common;
            if (mux.used.size() > 1) {
                for (const CommsChannelRow &row : s.identifiers[mux.used.first()].rows) {
                    bool everywhere = true;
                    for (int k = 1; k < mux.used.size() && everywhere; ++k) {
                        const QList<CommsChannelRow> &rows = s.identifiers[mux.used[k]].rows;
                        everywhere = std::any_of(rows.cbegin(), rows.cend(),
                                                 [&row](const CommsChannelRow &r) {
                                                     return sameRow(r, row);
                                                 });
                    }
                    if (everywhere)
                        common.append(row);
                }
            }
            for (const CommsChannelRow &row : common)
                addRow(row, QString());
            for (int k = 0; k < mux.used.size(); ++k) {
                for (const CommsChannelRow &row : s.identifiers[mux.used[k]].rows) {
                    const bool shared =
                        std::any_of(common.cbegin(), common.cend(),
                                    [&row](const CommsChannelRow &c) { return sameRow(c, row); });
                    if (!shared)
                        addRow(row, QStringLiteral("m%1").arg(mux.values[k]));
                }
            }
        } else {
            for (const CommsChannelRow &row : s.rows)
                addRow(row, QString());
        }
        if (tx && s.counterEnabled)
            addField(s.counterChannel.isEmpty() ? QStringLiteral("Alive Counter") : s.counterChannel,
                     s.counterStartBit, s.counterBits, 0.0, std::pow(2.0, s.counterBits) - 1.0);
        if (s.isCrc8()) {
            const int width = s.crcWidth > 0 ? s.crcWidth : 8;
            addField(s.crcChannel.isEmpty() ? QStringLiteral("Checksum") : s.crcChannel,
                     s.crcByteLocation * 8 + s.crcBitOffset, width, 0.0,
                     std::pow(2.0, width) - 1.0);
        }

        written.insert(key);
        messageNames.insert(m.name.toLower());
        anyFd = anyFd || m.fd;
        messages.append(m);
    }

    // By identifier, as a bus arbitrates and as every tool lists them.
    std::stable_sort(messages.begin(), messages.end(),
                     [](const Message &a, const Message &b) { return a.canId < b.canId; });

    static const char *const kSymbols[] = {
        "NS_DESC_",      "CM_",          "BA_DEF_",      "BA_",          "VAL_",
        "CAT_DEF_",      "CAT_",         "FILTER",       "BA_DEF_DEF_",  "EV_DATA_",
        "ENVVAR_DATA_",  "SGTYPE_",      "SGTYPE_VAL_",  "BA_DEF_SGTYPE_", "BA_SGTYPE_",
        "SIG_TYPE_REF_", "VAL_TABLE_",   "SIG_GROUP_",   "SIG_VALTYPE_", "SIGTYPE_VALTYPE_",
        "BO_TX_BU_",     "BA_DEF_REL_",  "BA_REL_",      "BA_DEF_DEF_REL_", "BU_SG_REL_",
        "BU_EV_REL_",    "BU_BO_REL_",   "SG_MUL_VAL_",
    };
    QStringList lines;
    lines << QStringLiteral("VERSION \"\"") << QString() << QStringLiteral("NS_ :");
    for (const char *symbol : kSymbols)
        lines << QStringLiteral("\t") + QLatin1String(symbol);
    lines << QString() << QStringLiteral("BS_:") << QString()
          << QStringLiteral("BU_: ") + kUnitNode << QString();

    for (const Message &m : messages) {
        lines << QStringLiteral("BO_ %1 %2: %3 %4")
                     .arg(QString::number(m.rawId), m.name, QString::number(m.dlc), m.transmitter);
        for (const Signal &g : m.sigs) {
            QString line = QStringLiteral(" SG_ ") + g.name;
            if (!g.mux.isEmpty())
                line += QLatin1Char(' ') + g.mux;
            line += QStringLiteral(" : ") + QString::number(g.start) + QLatin1Char('|')
                    + QString::number(g.length) + QLatin1Char('@')
                    + QLatin1Char(g.bigEndian ? '0' : '1') + QLatin1Char(g.isSigned ? '-' : '+')
                    + QStringLiteral(" (") + dbcNumber(g.factor) + QLatin1Char(',')
                    + dbcNumber(g.offset) + QStringLiteral(") [") + dbcNumber(g.min)
                    + QLatin1Char('|') + dbcNumber(g.max) + QStringLiteral("] ") + quoted(g.unit)
                    + QLatin1Char(' ') + g.receiver;
            lines << line;
            ++out.signalCount;
        }
        lines << QString();
    }

    lines << QStringLiteral("CM_ \"CAN %1 of a CAN Triple configuration, written by %2.\";")
                 .arg(QString::number(busIndex + 1), toolVersion);
    for (const Message &m : messages)
        if (m.title != m.name)
            lines << QStringLiteral("CM_ BO_ %1 %2;").arg(QString::number(m.rawId), quoted(m.title));
    lines << QStringLiteral("BA_DEF_ BO_ \"GenMsgCycleTime\" INT 0 65535;")
          << QStringLiteral("BA_DEF_ BO_ \"VFrameFormat\" ENUM \"StandardCAN\",\"ExtendedCAN\","
                            "\"reserved\",\"reserved\",\"reserved\",\"reserved\",\"reserved\","
                            "\"reserved\",\"reserved\",\"reserved\",\"reserved\",\"reserved\","
                            "\"reserved\",\"reserved\",\"StandardCAN_FD\",\"ExtendedCAN_FD\";")
          << QStringLiteral("BA_DEF_ \"BusType\" STRING ;")
          << QStringLiteral("BA_DEF_DEF_ \"GenMsgCycleTime\" 0;")
          << QStringLiteral("BA_DEF_DEF_ \"VFrameFormat\" \"StandardCAN\";")
          << QStringLiteral("BA_DEF_DEF_ \"BusType\" \"CAN\";")
          << QStringLiteral("BA_ \"BusType\" \"%1\";").arg(anyFd ? QStringLiteral("CAN FD")
                                                                 : QStringLiteral("CAN"));
    for (const Message &m : messages)
        if (m.cycleMs > 0)
            lines << QStringLiteral("BA_ \"GenMsgCycleTime\" BO_ %1 %2;")
                         .arg(QString::number(m.rawId), QString::number(m.cycleMs));
    for (const Message &m : messages) {
        // VFrameFormat: 0 standard, 1 extended, 14 and 15 the same in CAN FD.
        const int format = (m.fd ? 14 : 0) + (m.extended ? 1 : 0);
        if (format != 0)
            lines << QStringLiteral("BA_ \"VFrameFormat\" BO_ %1 %2;")
                         .arg(QString::number(m.rawId), QString::number(format));
    }
    for (const Message &m : messages)
        for (const Signal &g : m.sigs) {
            if (g.values.isEmpty())
                continue;
            QString line = QStringLiteral("VAL_ %1 %2").arg(QString::number(m.rawId), g.name);
            for (auto it = g.values.constBegin(); it != g.values.constEnd(); ++it)
                line += QLatin1Char(' ') + QString::number(it.key()) + QLatin1Char(' ')
                        + quoted(it.value());
            lines << line + QStringLiteral(" ;");
        }
    for (const Message &m : messages)
        for (const Signal &g : m.sigs)
            if (g.ieee)
                lines << QStringLiteral("SIG_VALTYPE_ %1 %2 : 1;")
                             .arg(QString::number(m.rawId), g.name);

    out.messages = messages.size();
    out.text = lines.join(QStringLiteral("\r\n")) + QStringLiteral("\r\n");
    return out;
}

} // namespace ct
