#include "lookup_table.h"

#include <QtEndian>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>

#include "configuration.h"

namespace ct {

namespace {

// The types a table keeps numbers in, with the stored range of each: the
// integers' raw range (a value is it times 10^-decimals), a float's own.
struct TypeInfo {
    const char *name;
    quint8 code;
    double rawMin;
    double rawMax;
};
const TypeInfo kTypes[] = {
    {"u8", TABLE_TYPE_U8, 0.0, 255.0},
    {"u16", TABLE_TYPE_U16, 0.0, 65535.0},
    {"u32", TABLE_TYPE_U32, 0.0, 4294967295.0},
    {"s8", TABLE_TYPE_S8, -128.0, 127.0},
    {"s16", TABLE_TYPE_S16, -32768.0, 32767.0},
    {"s32", TABLE_TYPE_S32, -2147483648.0, 2147483647.0},
    {"float", TABLE_TYPE_F32, -double(FLT_MAX), double(FLT_MAX)},
};

const TypeInfo *typeInfo(const QString &name)
{
    for (const TypeInfo &t : kTypes)
        if (name == QLatin1String(t.name))
            return &t;
    return nullptr;
}

bool isFloat(const TableNumberType &type)
{
    return type.dataType == QLatin1String("float");
}

double scaleOf(const TableNumberType &type)
{
    return isFloat(type) ? 1.0 : std::pow(10.0, type.decimalPlaces);
}

// A channel's (or an output's) type as a table keeps it: a boolean is a u8 of
// no decimals, a type not chosen (or not known) a float.
TableNumberType normalized(const QString &dataType, int decimals)
{
    TableNumberType t;
    if (dataType == QLatin1String("boolean")) {
        t.dataType = QStringLiteral("u8");
        t.decimalPlaces = 0;
        return t;
    }
    t.dataType = typeInfo(dataType) ? dataType : QStringLiteral("float");
    t.decimalPlaces = qBound(0, decimals, TABLE_MAX_DPS);
    return t;
}

// The fewest decimal places, up to 6, that show every number exactly: what a
// float axis from an older document is shown with when its channel says
// nothing.
int decimalsShowing(const QList<double> &numbers)
{
    for (int d = 0; d < 6; ++d) {
        const double k = std::pow(10.0, d);
        bool exact = true;
        for (double v : numbers) {
            const double s = v * k;
            if (std::fabs(s - std::round(s)) > 1e-7 * qMax(1.0, std::fabs(s))) {
                exact = false;
                break;
            }
        }
        if (exact)
            return d;
    }
    return 6;
}

void putNumber(uchar *at, quint8 code, double value, double scale)
{
    if (code == TABLE_TYPE_F32) {
        const float f = float(value);
        quint32 bits = 0;
        std::memcpy(&bits, &f, sizeof(bits));
        qToLittleEndian<quint32>(bits, at);
        return;
    }
    const double stored = std::round(value * scale);
    switch (code) {
    case TABLE_TYPE_U8: *at = quint8(stored); break;
    case TABLE_TYPE_S8: *at = quint8(qint8(stored)); break;
    case TABLE_TYPE_U16: qToLittleEndian<quint16>(quint16(stored), at); break;
    case TABLE_TYPE_S16: qToLittleEndian<qint16>(qint16(stored), at); break;
    case TABLE_TYPE_U32: qToLittleEndian<quint32>(quint32(stored), at); break;
    default: qToLittleEndian<qint32>(qint32(stored), at); break; // TABLE_TYPE_S32
    }
}

double getNumber(const uchar *at, quint8 code, double scale)
{
    double stored = 0.0;
    switch (code) {
    case TABLE_TYPE_U8: stored = *at; break;
    case TABLE_TYPE_S8: stored = qint8(*at); break;
    case TABLE_TYPE_U16: stored = qFromLittleEndian<quint16>(at); break;
    case TABLE_TYPE_S16: stored = qFromLittleEndian<qint16>(at); break;
    case TABLE_TYPE_U32: stored = qFromLittleEndian<quint32>(at); break;
    case TABLE_TYPE_S32: stored = qFromLittleEndian<qint32>(at); break;
    default: {
        const quint32 bits = qFromLittleEndian<quint32>(at);
        float f = 0.0f;
        std::memcpy(&f, &bits, sizeof(f));
        return double(f);
    }
    }
    return stored / scale;
}

} // namespace

const QStringList &tableAxisTypes()
{
    static const QStringList types = {
        QStringLiteral("u8"),  QStringLiteral("u16"), QStringLiteral("u32"),  QStringLiteral("s8"),
        QStringLiteral("s16"), QStringLiteral("s32"), QStringLiteral("float"),
    };
    return types;
}

bool channelNumberType(const Configuration &config, const QString &channel, TableNumberType *out)
{
    const QString name = channel.trimmed();
    if (name.isEmpty())
        return false;
    const Channel c = config.catalog().findByName(name);
    if (!c.isValid())
        return false;
    *out = normalized(c.dataType, c.decimalPlaces);
    return true;
}

TableNumberType resolveAxisType(const Configuration &config, const TableAxis &axis)
{
    if (axis.channelType) {
        TableNumberType t;
        if (channelNumberType(config, axis.channel, &t))
            return t;
        return normalized(QStringLiteral("float"), axis.decimalPlaces);
    }
    return normalized(axis.dataType, axis.decimalPlaces);
}

TableNumberType tableValueType(const Configuration &config, const LookupTable &table)
{
    TableNumberType own;
    if (channelNumberType(config, table.outputChannel, &own))
        return own;
    return normalized(table.dataType, table.decimalPlaces);
}

void numberTypeRange(const TableNumberType &type, double *lo, double *hi, double *step)
{
    const TypeInfo *t = typeInfo(type.dataType);
    if (!t || isFloat(type)) {
        *lo = -double(FLT_MAX);
        *hi = double(FLT_MAX);
        if (step)
            *step = 0.0;
        return;
    }
    const double s = 1.0 / scaleOf(type);
    *lo = t->rawMin * s;
    *hi = t->rawMax * s;
    if (step)
        *step = s;
}

bool fitsNumberType(double v, const TableNumberType &type)
{
    if (!std::isfinite(v))
        return false;
    const TypeInfo *t = typeInfo(type.dataType);
    if (!t || isFloat(type))
        return std::fabs(v) <= double(FLT_MAX);
    // A whole number of steps, to the precision the number was typed in: 0.1 x
    // 10 is 1.0000000000000002 in a double and is a whole step all the same.
    const double scaled = v * scaleOf(type);
    const double r = std::round(scaled);
    if (std::fabs(scaled - r) > 1e-7 * qMax(1.0, std::fabs(r)))
        return false;
    return r >= t->rawMin && r <= t->rawMax;
}

quint8 tableTypeCode(const QString &dataType)
{
    if (dataType == QLatin1String("boolean"))
        return TABLE_TYPE_U8;
    const TypeInfo *t = typeInfo(dataType);
    return t ? t->code : TABLE_TYPE_F32;
}

QString tableTypeName(quint8 code)
{
    for (const TypeInfo &t : kTypes)
        if (t.code == code)
            return QLatin1String(t.name);
    return QStringLiteral("float");
}

int maxTableSites(const DeviceCapacity &target, int axes)
{
    if (target.flexibleTables())
        return TABLE_MAX_SITES;
    return axes == 1 ? TABLE_2X16_SITES : axes == 2 ? TABLE_8X8_SITES : 0;
}

void adoptChannelTypes(Configuration &config, int first, int end)
{
    const auto adopt = [&config](TableAxis &axis) {
        if (axis.channelType)
            return;
        TableNumberType own;
        if (!channelNumberType(config, axis.channel, &own)) {
            axis.decimalPlaces = decimalsShowing(axis.sites);
            return;
        }
        bool fits = true;
        for (double s : axis.sites)
            fits = fits && fitsNumberType(s, own);
        axis.dataType = fits ? own.dataType : QStringLiteral("float");
        axis.decimalPlaces = fits ? own.decimalPlaces
                                  : qMax(own.decimalPlaces, decimalsShowing(axis.sites));
        axis.channelType = fits;
    };
    const int stop = end < 0 ? int(config.tables.size()) : qMin(end, int(config.tables.size()));
    for (int i = qMax(0, first); i < stop; ++i) {
        LookupTable &t = config.tables[i];
        adopt(t.x);
        if (t.hasY())
            adopt(t.y);
        if (t.hasZ())
            adopt(t.z);
    }
}

void adoptMatchingTypes(Configuration &config, int first)
{
    const auto adopt = [&config](TableAxis &axis) {
        TableNumberType own;
        if (!axis.channelType && channelNumberType(config, axis.channel, &own)
            && own == normalized(axis.dataType, axis.decimalPlaces))
            axis.channelType = true;
    };
    for (int i = qMax(0, first); i < config.tables.size(); ++i) {
        LookupTable &t = config.tables[i];
        adopt(t.x);
        if (t.hasY())
            adopt(t.y);
        if (t.hasZ())
            adopt(t.z);
    }
}

PackedTable packTable(const Configuration &config, const LookupTable &table)
{
    PackedTable p;
    const bool hasY = table.hasY(), hasZ = table.hasZ();
    const int nx = table.xCount(), ny = table.yCount(), nz = table.zCount();
    if (nx < 1 || ny < 1 || nz < 1) {
        p.error = QStringLiteral("has no sites");
        return p;
    }
    if (nx > TABLE_MAX_SITES || ny > TABLE_MAX_SITES || nz > TABLE_MAX_SITES) {
        p.error = QStringLiteral("has %1 sites on an axis; a table holds at most %2 a side")
                      .arg(qMax(nx, qMax(ny, nz)))
                      .arg(TABLE_MAX_SITES);
        return p;
    }
    const TableNumberType xt = resolveAxisType(config, table.x);
    const TableNumberType yt = hasY ? resolveAxisType(config, table.y) : TableNumberType{};
    const TableNumberType zt = hasZ ? resolveAxisType(config, table.z) : TableNumberType{};
    const auto axisFits = [&](const TableAxis &axis, const TableNumberType &type,
                              const QString &name) {
        for (int i = 0; i < axis.sites.size(); ++i)
            if (!fitsNumberType(axis.sites[i], type)) {
                p.error = QStringLiteral("%1 site %2 (%3) is not a %4 of %5 decimal places")
                              .arg(name)
                              .arg(i + 1)
                              .arg(axis.sites[i])
                              .arg(type.dataType)
                              .arg(type.decimalPlaces);
                return false;
            }
        return true;
    };
    if (!axisFits(table.x, xt, QStringLiteral("X")) || (hasY && !axisFits(table.y, yt, QStringLiteral("Y")))
        || (hasZ && !axisFits(table.z, zt, QStringLiteral("Z"))))
        return p;
    // The values go in the output's type when they all fit it; one that does
    // not (an older document's, typed before the type held them) sends the lot
    // as floats, rather than a value the person did not write.
    TableNumberType vt = tableValueType(config, table);
    const int cells = nx * ny * nz;
    for (int i = 0; i < cells; ++i)
        if (!fitsNumberType(table.values.value(i, 0.0), vt)) {
            vt = normalized(QStringLiteral("float"), vt.decimalPlaces);
            p.floatValues = true;
            break;
        }

    TableDef d{};
    d.flags = quint8(TABLEFLAG_ACTIVE | (table.x.interp ? TABLEFLAG_X_INTERP : 0)
                     | (hasY && table.y.interp ? TABLEFLAG_Y_INTERP : 0)
                     | (hasZ && table.z.interp ? TABLEFLAG_Z_INTERP : 0)
                     | (hasY ? TABLEFLAG_Y_AXIS : 0) | (hasZ ? TABLEFLAG_Z_AXIS : 0));
    d.x_count = quint8(nx);
    d.y_count = quint8(ny);
    d.z_count = quint8(nz);
    d.x_type = tableTypeCode(xt.dataType);
    d.x_dps = quint8(xt.decimalPlaces);
    d.y_type = hasY ? tableTypeCode(yt.dataType) : 0;
    d.y_dps = hasY ? quint8(yt.decimalPlaces) : 0;
    d.z_type = hasZ ? tableTypeCode(zt.dataType) : 0;
    d.z_dps = hasZ ? quint8(zt.decimalPlaces) : 0;
    d.value_type = tableTypeCode(vt.dataType);
    d.value_dps = quint8(vt.decimalPlaces);
    d.x_signal_idx = 0;
    d.y_signal_idx = TABLE_NO_INPUT;
    d.z_signal_idx = TABLE_NO_INPUT;
    uint32_t xo = 0, yo = 0, zo = 0, vo = 0;
    const uint32_t bytes = tableLayout(d, &xo, &yo, &zo, &vo);
    if (bytes == 0) {
        p.error = QStringLiteral("cannot be laid out");
        return p;
    }
    // At most 64^3 values of 4 bytes and the sites: 32,792 chunks, inside the
    // count's 16 bits (the store's room runs out long before).
    const int chunks = int((bytes + TABLE_CHUNK_BYTES - 1) / TABLE_CHUNK_BYTES);
    d.chunk_count = quint16(chunks);
    p.bytes = QByteArray(chunks * TABLE_CHUNK_BYTES, '\0');
    uchar *block = reinterpret_cast<uchar *>(p.bytes.data());
    const uint32_t xb = tableTypeBytes(d.x_type), yb = tableTypeBytes(d.y_type),
                   zb = tableTypeBytes(d.z_type), vb = tableTypeBytes(d.value_type);
    for (int i = 0; i < nx; ++i)
        putNumber(block + xo + uint32_t(i) * xb, d.x_type, table.x.sites[i], scaleOf(xt));
    for (int i = 0; hasY && i < ny; ++i)
        putNumber(block + yo + uint32_t(i) * yb, d.y_type, table.y.sites[i], scaleOf(yt));
    for (int i = 0; hasZ && i < nz; ++i)
        putNumber(block + zo + uint32_t(i) * zb, d.z_type, table.z.sites[i], scaleOf(zt));
    for (int i = 0; i < cells; ++i)
        putNumber(block + vo + uint32_t(i) * vb, d.value_type, table.values.value(i, 0.0),
                  scaleOf(vt));
    p.def = d;
    return p;
}

bool unpackTable(const TableDef &def, const QByteArray &block, LookupTable *table)
{
    uint32_t xo = 0, yo = 0, zo = 0, vo = 0;
    const uint32_t bytes = tableLayout(def, &xo, &yo, &zo, &vo);
    if (bytes == 0 || bytes > uint32_t(block.size()))
        return false;
    const uchar *b = reinterpret_cast<const uchar *>(block.constData());
    const bool hasY = (def.flags & TABLEFLAG_Y_AXIS) != 0;
    const bool hasZ = (def.flags & TABLEFLAG_Z_AXIS) != 0;
    LookupTable t;
    t.axes = hasZ ? 3 : hasY ? 2 : 1;
    t.active = (def.flags & TABLEFLAG_ACTIVE) != 0;
    const auto axis = [&](TableAxis &a, quint8 code, quint8 dps, uint32_t off, int n, bool interp) {
        a.channelType = false;
        a.dataType = tableTypeName(code);
        a.decimalPlaces = dps;
        a.interp = interp;
        const TableNumberType type = normalized(a.dataType, dps);
        const uint32_t step = tableTypeBytes(code);
        for (int i = 0; i < n; ++i)
            a.sites.append(getNumber(b + off + uint32_t(i) * step, code, scaleOf(type)));
    };
    axis(t.x, def.x_type, def.x_dps, xo, def.x_count, (def.flags & TABLEFLAG_X_INTERP) != 0);
    if (hasY)
        axis(t.y, def.y_type, def.y_dps, yo, def.y_count, (def.flags & TABLEFLAG_Y_INTERP) != 0);
    if (hasZ)
        axis(t.z, def.z_type, def.z_dps, zo, def.z_count, (def.flags & TABLEFLAG_Z_INTERP) != 0);
    const TableNumberType vt = normalized(tableTypeName(def.value_type), def.value_dps);
    const uint32_t vb = tableTypeBytes(def.value_type);
    const int cells = t.cellCount();
    for (int i = 0; i < cells; ++i)
        t.values.append(getNumber(b + vo + uint32_t(i) * vb, def.value_type, scaleOf(vt)));
    // The values' type is not the output's when they went as floats; the
    // output channel says its own, and the caller takes it from there.
    t.dataType = vt.dataType;
    t.decimalPlaces = vt.decimalPlaces;
    *table = t;
    return true;
}

bool tableValueRange(const LookupTable &table, double *lo, double *hi)
{
    const int cells = table.cellCount();
    if (cells <= 0 || table.values.size() < cells)
        return false;
    double a = table.values[0], b = a;
    for (int i = 1; i < cells; ++i) {
        a = qMin(a, table.values[i]);
        b = qMax(b, table.values[i]);
    }
    *lo = a;
    *hi = b;
    return true;
}

namespace {

// One line of a table along the axis solved for: the axis's sites, and the
// values at them for one combination of the other axes' sites.
struct InvertLine {
    QList<double> values;
    QString where; // ", at Pedal 50" — empty for a 1-axis table
};

// The input `sites` give output `u` on a line that only rises or only falls,
// between its sites as the table interpolates them, and held at the line's
// ends (*outside set when u is past them); a site's own output gives that site
// exactly. A flat stretch's output gives its first site, or its last when the
// line starts with it: the site next to the rest of the line, so the inverse
// stays exact beside a stretch at either end of the line.
double solveLine(const QList<double> &sites, const QList<double> &values, double u, bool *outside)
{
    const int n = int(sites.size());
    const double first = values.first(), last = values.last();
    const bool rising = last >= first;
    if (u < qMin(first, last) || u > qMax(first, last)) {
        *outside = true;
        return (u < qMin(first, last)) == rising ? sites.first() : sites.last();
    }
    for (int j = 0; j + 1 < n; ++j) {
        const double a = values[j], b = values[j + 1];
        if (a == b || u < qMin(a, b) || u > qMax(a, b))
            continue;
        if (u == a || u == b)
            return u == a ? sites[j] : sites[j + 1];
        return sites[j] + (u - a) / (b - a) * (sites[j + 1] - sites[j]);
    }
    return u == first ? sites.first() : sites.last(); // a line flat at u
}

// A number for a message: as few digits as say it.
QString numberText(double v) { return QString::number(v, 'g', 6); }

} // namespace

InvertedTable invertTable(const Configuration &config, const LookupTable &forward,
                          const TableInversion &how)
{
    InvertedTable out;
    const int k = how.axis;
    if (k < 0 || k >= forward.axes) {
        out.error = QStringLiteral("the table has no such axis");
        return out;
    }
    const TableAxis *axes[3] = {&forward.x, &forward.y, &forward.z};
    const TableAxis &solved = *axes[k];
    static const char *const kNames[3] = {"X", "Y", "Z"};
    const QString axisName = QLatin1String(kNames[k]);
    const int n[3] = {forward.xCount(), forward.yCount(), forward.zCount()};
    if (n[k] < 2) {
        out.error = QStringLiteral("%1 has one site, so there is nothing to read back along it")
                        .arg(axisName);
        return out;
    }
    if (forward.values.size() < forward.cellCount()) {
        out.error = QStringLiteral("the table's values are not all there");
        return out;
    }
    for (int j = 0; j + 1 < n[k]; ++j)
        if (!(solved.sites[j + 1] > solved.sites[j])) {
            out.error = QStringLiteral("%1's sites do not ascend").arg(axisName);
            return out;
        }
    if (how.outputChannel.trimmed().isEmpty() || how.inputChannel.trimmed().isEmpty()) {
        out.error = QStringLiteral("the new table needs an input channel and an output channel");
        return out;
    }

    // Every line along the solved axis, in the order the other axes' sites
    // run: each must only rise or only fall.
    const auto cell = [&](int xi, int yi, int zi) {
        return forward.values[(zi * n[1] + yi) * n[0] + xi];
    };
    const auto siteText = [&](int axis, int i) {
        const TableAxis &a = *axes[axis];
        const QString channel = a.channel.isEmpty() ? QLatin1String(kNames[axis]) : a.channel;
        return QStringLiteral("%1 %2").arg(channel, numberText(a.sites.value(i)));
    };
    const int o1 = k == 0 ? 1 : 0, o2 = k == 2 ? 1 : 2; // the other two axes, in order
    QList<InvertLine> lines;
    int flats = 0;     // flat stretches, over every line
    QString firstFlat; // the first of them, said in full
    for (int b = 0; b < n[o2]; ++b)
        for (int a = 0; a < n[o1]; ++a) {
            InvertLine line;
            for (int j = 0; j < n[k]; ++j) {
                int at[3] = {0, 0, 0};
                at[k] = j;
                at[o1] = a;
                at[o2] = b;
                line.values.append(cell(at[0], at[1], at[2]));
            }
            QStringList where;
            if (o1 < forward.axes)
                where << siteText(o1, a);
            if (o2 < forward.axes)
                where << siteText(o2, b);
            if (!where.isEmpty())
                line.where = QStringLiteral(" at %1").arg(where.join(QStringLiteral(", ")));
            lines.append(line);
        }
    for (const InvertLine &line : lines) {
        int dir = 0;
        for (int j = 0; j + 1 < n[k]; ++j) {
            const double d = line.values[j + 1] - line.values[j];
            const int s = d > 0 ? 1 : d < 0 ? -1 : 0;
            // A turn: the step before it went the other way (dir is set, so
            // there was one, and j >= 1).
            if (s != 0 && dir != 0 && s != dir) {
                QStringList turn;
                for (int i = j - 1; i <= j + 1; ++i)
                    turn << QStringLiteral("%1 at %2").arg(numberText(line.values[i]),
                                                           numberText(solved.sites[i]));
                out.error = QStringLiteral("the output rises and falls along %1%2 (%3), so one output "
                                           "comes from more than one %1 — make it only rise or only "
                                           "fall along %1")
                                .arg(axisName, line.where, turn.join(QStringLiteral(", ")));
                return out;
            }
            if (s != 0)
                dir = s;
        }
        if (dir == 0) {
            out.error = QStringLiteral("the output is %1 at every %2%3, so nothing can be read back "
                                       "from it")
                            .arg(numberText(line.values.first()), axisName, line.where);
            return out;
        }
        // Its flat stretches, each from site j to site e, and the site the
        // inverse gives for that output (solveLine).
        int j = 0;
        while (j + 1 < n[k]) {
            int e = j;
            while (e + 1 < n[k] && line.values[e + 1] == line.values[j])
                ++e;
            if (e == j) {
                ++j;
                continue;
            }
            if (flats++ == 0) {
                bool outside = false;
                const double v = line.values[j];
                firstFlat = QStringLiteral("the output is %1 from %2 %3 to %4%5: the inverse gives %6 "
                                           "there")
                                .arg(numberText(v), axisName, numberText(solved.sites[j]),
                                     numberText(solved.sites[e]), line.where,
                                     numberText(solveLine(solved.sites, line.values, v, &outside)));
            }
            j = e;
        }
    }
    if (flats > 0)
        out.problems << firstFlat
                            + (flats > 1 ? QStringLiteral(" (and %1 more flat stretches)").arg(flats - 1)
                                         : QString());

    // The new axis's sites: the values themselves for a 1-axis table when
    // asked, each of which gives its site exactly (solveLine), or evenly
    // spaced.
    QList<double> sites;
    if (forward.axes == 1 && how.atValues) {
        sites = lines[0].values;
        std::sort(sites.begin(), sites.end());
        sites.erase(std::unique(sites.begin(), sites.end()), sites.end());
    } else {
        const int count = qBound(2, how.sites, int(TABLE_MAX_SITES));
        if (!(how.to > how.from)) {
            out.error = QStringLiteral("the new axis's top (%1) must be above its bottom (%2)")
                            .arg(numberText(how.to), numberText(how.from));
            return out;
        }
        for (int i = 0; i < count; ++i)
            sites.append(i + 1 == count ? how.to
                                        : how.from + (how.to - how.from) * double(i) / double(count - 1));
    }

    // The new table: the solved axis replaced by the output's, the values the
    // input each line needs for each of its sites.
    LookupTable t = forward;
    TableAxis axis;
    axis.channel = how.inputChannel.trimmed();
    axis.channelType = false;
    axis.dataType = QStringLiteral("float");
    axis.decimalPlaces = tableValueType(config, forward).decimalPlaces;
    axis.interp = true;
    axis.sites = sites;
    (k == 0 ? t.x : k == 1 ? t.y : t.z) = axis;
    t.outputChannel = how.outputChannel.trimmed();
    t.dataType = QStringLiteral("float");
    t.decimalPlaces = qBound(1, resolveAxisType(config, solved).decimalPlaces + 1, 6);
    t.active = true;
    const int m[3] = {k == 0 ? int(sites.size()) : n[0], k == 1 ? int(sites.size()) : n[1],
                      k == 2 ? int(sites.size()) : n[2]};
    t.values = QList<double>(m[0] * m[1] * m[2], 0.0);
    int outsideLines = 0;
    QString firstOutside;
    int lineIndex = 0;
    for (int b = 0; b < n[o2]; ++b)
        for (int a = 0; a < n[o1]; ++a) {
            const InvertLine &line = lines[lineIndex++];
            bool outside = false;
            for (int i = 0; i < sites.size(); ++i) {
                int at[3] = {0, 0, 0};
                at[k] = i;
                at[o1] = a;
                at[o2] = b;
                t.values[(at[2] * m[1] + at[1]) * m[0] + at[0]] =
                    solveLine(solved.sites, line.values, sites[i], &outside);
            }
            if (outside && outsideLines++ == 0) {
                const auto range = std::minmax({line.values.first(), line.values.last()});
                firstOutside = QStringLiteral("%1: its output reaches only %2 to %3")
                                   .arg(line.where.isEmpty() ? QStringLiteral("the table")
                                                             : line.where.mid(4),
                                        numberText(range.first), numberText(range.second));
            }
        }
    if (outsideLines > 0)
        out.problems << QStringLiteral("past the output a line reaches, the inverse holds that "
                                       "line's end site (%1%2)")
                            .arg(firstOutside,
                                 outsideLines > 1
                                     ? QStringLiteral(", and %1 more lines like it").arg(outsideLines - 1)
                                     : QString());
    if (!solved.interp)
        out.problems << QStringLiteral("%1 holds the nearest site rather than interpolating, and "
                                       "the inverse interpolates: between the steps it answers "
                                       "inputs the table never gives")
                            .arg(axisName);
    out.table = t;
    return out;
}

} // namespace ct
