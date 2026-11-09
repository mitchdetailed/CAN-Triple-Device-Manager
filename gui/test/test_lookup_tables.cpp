// Lookup tables of one kind (schema 26; lookup_table.h): of 1 axis (X), 2 (X, Y)
// or 3 (X, Y, Z: a grid at each Z site over the same X and Y sites), each axis
// with a data type and decimal places of its own (Default: its channel's), the
// values in the output's.
//
//   types        what each type holds, at its decimal places, and the names
//                and codes the unit knows them by;
//   Default      an axis on Default takes its channel's type as the channel is
//                now; a channel the document does not know reads as a float;
//   the file     a table survives JSON in every shape; the 1.2.11 test build's
//                files, which counted the output as an axis, read as they were
//                meant; an older document's 2x16 and 8x8 load as 1-axis and
//                2-axis tables, their axes put on Default where every site fits
//                the channel and left float where one does not;
//   packing      every type packed as the unit lays it out (tableLayout) and
//                read back, the Z sites and grids too, the values going as
//                floats when one does not fit the output, and a site that does
//                not fit its axis refused;
//   the output   the values are kept in the output channel's own type, as Edit
//                Custom Channel sets it, over the type the table was entered
//                in, which counts only until the catalogue holds the channel;
//   the mapper   a CAN Triple 2.0 from 2.0.12 takes every table as a Def and
//                its chunks, and a Get brings it back the same; any other
//                target takes a 2x16 or an 8x8 and refuses a larger table or a
//                3-axis one, by name and the firmware it needs; tables mapped
//                for the one, sent to the other, go down to the 2x16 and 8x8
//                where they fit and are refused where they do not;
//   checks       Check Channels says the same as the mapper, before a Send;
//   the unit     with the CAN Triple 2.0 engine in the build (the private
//                tree): random tables of every shape and type, mapped by the
//                Manager and run by the unit's own engine, read what the
//                arithmetic says.
#include <QByteArray>
#include <QCoreApplication>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

#include <cfloat>
#include <cmath>
#include <cstdio>
#include <random>

#include "../src/model/configuration.h"
#include "../src/model/device_mapper.h"
#include "../src/model/lookup_table.h"
#include "../src/model/validation.h"
#include "../src/protocol/capacity.h"

using namespace ct;

static int fails = 0;
static int checks = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++checks;                                                                        \
        if (!(cond)) {                                                                   \
            ++fails;                                                                     \
            std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);               \
        }                                                                                \
    } while (0)

#ifdef CT_HAS_V2_ORACLE
extern "C" {
const unsigned char *v2o_report(unsigned *size);
long v2o_tables_eval(unsigned short channels, const void *defs, unsigned ndefs, const void *chunks,
                     unsigned nchunks, const unsigned short *inputs, unsigned ninputs,
                     const float *probes, unsigned nprobes, float *out);
}
#endif

namespace {

// A target that keeps tables of any shape: the CAN Triple 2.0's own report
// where the build has the unit, else the built-in numbers with the two tables
// added (all flexibleTables() asks).
DeviceCapacity anyShapeTarget()
{
#ifdef CT_HAS_V2_ORACLE
    unsigned size = 0;
    const unsigned char *report = v2o_report(&size);
    DeviceCapacity unit;
    if (parseCapacityReport(QByteArray(reinterpret_cast<const char *>(report), int(size)), &unit))
        return unit;
    std::printf("  the unit's capacity report did not parse\n");
    ++fails;
#endif
    DeviceCapacity c = DeviceCapacity::builtIn();
    c.tables.resize(DEVICE_TABLE_COUNT);
    c.tables[int(DeviceTable::TableDefs)] = TableCapacity{64, int(sizeof(TableDef))};
    c.tables[int(DeviceTable::TableData)] = TableCapacity{2048, int(sizeof(TableChunk))};
    c.reported = true;
    return c;
}

void addChannel(Configuration &config, const QString &name, const QString &type, int decimals)
{
    Channel c;
    c.name = name;
    c.dataType = type;
    c.decimalPlaces = decimals;
    c.minValue = -1e9;
    c.maxValue = 1e9;
    c.userDefined = true;
    config.catalog().addOrUpdateUserChannel(c);
}

TableNumberType num(const char *type, int decimals)
{
    TableNumberType t;
    t.dataType = QLatin1String(type);
    t.decimalPlaces = decimals;
    return t;
}

bool contains(const QStringList &list, const QString &a, const QString &b = QString())
{
    for (const QString &s : list)
        if (s.contains(a) && (b.isEmpty() || s.contains(b)))
            return true;
    return false;
}

bool sameValues(const QList<double> &a, const QList<double> &b, double tol = 1e-9)
{
    if (a.size() != b.size())
        return false;
    for (int i = 0; i < a.size(); ++i)
        if (std::fabs(a[i] - b[i]) > tol)
            return false;
    return true;
}

// ------------------------------------------------------------------ types
void testTypes()
{
    CHECK(fitsNumberType(0, num("u8", 0)) && fitsNumberType(255, num("u8", 0)));
    CHECK(!fitsNumberType(256, num("u8", 0)) && !fitsNumberType(-1, num("u8", 0)));
    CHECK(!fitsNumberType(1.5, num("u8", 0)));
    CHECK(fitsNumberType(25.5, num("u8", 1)) && !fitsNumberType(25.6, num("u8", 1)));
    CHECK(fitsNumberType(0.1, num("u8", 1)) && !fitsNumberType(0.15, num("u8", 1)));
    CHECK(fitsNumberType(-327.68, num("s16", 2)) && fitsNumberType(327.67, num("s16", 2)));
    CHECK(!fitsNumberType(327.68, num("s16", 2)));
    CHECK(fitsNumberType(4294967295.0, num("u32", 0)) && !fitsNumberType(4294967296.0, num("u32", 0)));
    CHECK(fitsNumberType(-2147483648.0, num("s32", 0)));
    CHECK(fitsNumberType(1e30, num("float", 2)) && !fitsNumberType(INFINITY, num("float", 2))
          && !fitsNumberType(NAN, num("float", 2)));
    double lo = 0, hi = 0, step = 0;
    numberTypeRange(num("u8", 1), &lo, &hi, &step);
    CHECK(lo == 0.0 && std::fabs(hi - 25.5) < 1e-12 && std::fabs(step - 0.1) < 1e-12);
    numberTypeRange(num("float", 3), &lo, &hi, &step);
    CHECK(hi == double(FLT_MAX) && step == 0.0);
    CHECK(tableTypeCode(QStringLiteral("boolean")) == TABLE_TYPE_U8);
    CHECK(tableTypeCode(QStringLiteral("float")) == TABLE_TYPE_F32);
    CHECK(tableTypeCode(QStringLiteral("nonsense")) == TABLE_TYPE_F32);
    CHECK(tableTypeName(TABLE_TYPE_S16) == QStringLiteral("s16"));
    CHECK(tableAxisTypes().size() == 7 && !tableAxisTypes().contains(QStringLiteral("boolean")));
    // The most sites an axis has, by target and shape.
    CHECK(maxTableSites(DeviceCapacity::builtIn(), 1) == TABLE_2X16_SITES);
    CHECK(maxTableSites(DeviceCapacity::builtIn(), 2) == TABLE_8X8_SITES);
    CHECK(maxTableSites(DeviceCapacity::builtIn(), 3) == 0);
    CHECK(maxTableSites(anyShapeTarget(), 3) == TABLE_MAX_SITES);
}

// ---------------------------------------------------------------- Default
void testDefault()
{
    Configuration config;
    addChannel(config, QStringLiteral("RPM"), QStringLiteral("u16"), 0);
    addChannel(config, QStringLiteral("MAP"), QStringLiteral("u16"), 1);
    addChannel(config, QStringLiteral("Flag"), QStringLiteral("boolean"), 0);
    TableAxis a;
    a.channel = QStringLiteral("rpm"); // names match case-insensitively
    CHECK(resolveAxisType(config, a) == num("u16", 0));
    a.channel = QStringLiteral("MAP");
    CHECK(resolveAxisType(config, a) == num("u16", 1));
    a.channel = QStringLiteral("Flag");
    CHECK(resolveAxisType(config, a) == num("u8", 0));
    a.channel = QStringLiteral("Nope");
    a.decimalPlaces = 2;
    CHECK(resolveAxisType(config, a) == num("float", 2));
    a.channel = QStringLiteral("RPM");
    a.channelType = false;
    a.dataType = QStringLiteral("s8");
    a.decimalPlaces = 1;
    CHECK(resolveAxisType(config, a) == num("s8", 1));
    // The channel changes, and a Default axis follows it.
    a.channelType = true;
    addChannel(config, QStringLiteral("RPM"), QStringLiteral("u32"), 2);
    CHECK(resolveAxisType(config, a) == num("u32", 2));
}

// --------------------------------------------------------------- the file
// A 2-axis table: X on RPM (Default), Y on MAP kept as a u16 of 1 dp.
LookupTable twoAxisExample()
{
    LookupTable t;
    t.axes = 2;
    t.outputChannel = QStringLiteral("Spark");
    t.dataType = QStringLiteral("s16");
    t.decimalPlaces = 1;
    t.x.channel = QStringLiteral("RPM");
    t.x.sites = {500, 1000, 2000, 4000, 7000};
    t.x.interp = true;
    t.y.channel = QStringLiteral("MAP");
    t.y.channelType = false;
    t.y.dataType = QStringLiteral("u16");
    t.y.decimalPlaces = 1;
    t.y.interp = false;
    t.y.sites = {20.5, 60, 100.5};
    for (int j = 0; j < 3; ++j)
        for (int i = 0; i < 5; ++i)
            t.values << (i * 2.5 - j * 1.1);
    return t;
}

// The same with a Z axis on Gear (an s8, discrete): a grid at each of four Z
// sites, the values telling the grids apart.
LookupTable threeAxisExample()
{
    LookupTable t = twoAxisExample();
    t.axes = 3;
    t.z.channel = QStringLiteral("Gear");
    t.z.channelType = false;
    t.z.dataType = QStringLiteral("s8");
    t.z.decimalPlaces = 0;
    t.z.interp = false;
    t.z.sites = {-1, 1, 2, 5};
    t.values.clear();
    for (int k = 0; k < 4; ++k)
        for (int j = 0; j < 3; ++j)
            for (int i = 0; i < 5; ++i)
                t.values << (i * 2.5 - j * 1.1 + k * 10.0);
    return t;
}

void testJson()
{
    {
        const LookupTable t = twoAxisExample();
        const QJsonObject o = t.toJson();
        CHECK(o["axes"].toInt() == 2 && o.contains(QStringLiteral("y")) && !o.contains(QStringLiteral("z")));
        CHECK(o["x"].toObject()["type"].toString() == QStringLiteral("default"));
        CHECK(o["y"].toObject()["type"].toString() == QStringLiteral("u16"));
        const LookupTable back = LookupTable::fromJson(o);
        CHECK(back.axes == 2 && back.hasY() && !back.hasZ() && back.outputChannel == t.outputChannel);
        CHECK(back.dataType == t.dataType && back.decimalPlaces == t.decimalPlaces);
        CHECK(back.x.channelType && back.x.channel == t.x.channel && back.x.sites == t.x.sites);
        CHECK(!back.y.channelType && back.y.dataType == QStringLiteral("u16")
              && back.y.decimalPlaces == 1 && !back.y.interp && back.y.sites == t.y.sites);
        CHECK(back.values == t.values && back.active && back.cellCount() == 15);
    }
    {
        const LookupTable t = threeAxisExample();
        const QJsonObject o = t.toJson();
        CHECK(o["axes"].toInt() == 3 && o.contains(QStringLiteral("z")));
        const LookupTable back = LookupTable::fromJson(o);
        CHECK(back.axes == 3 && back.hasZ() && back.z.channel == QStringLiteral("Gear"));
        CHECK(!back.z.channelType && back.z.dataType == QStringLiteral("s8") && !back.z.interp
              && back.z.sites == t.z.sites);
        CHECK(back.values == t.values && back.cellCount() == 60 && back.zCount() == 4);
    }
    {
        LookupTable one;
        one.outputChannel = QStringLiteral("Fan");
        one.x.channel = QStringLiteral("CLT");
        one.x.sites = {80, 90, 100};
        one.values = {0, 50, 100};
        const QJsonObject o = one.toJson();
        CHECK(o["axes"].toInt() == 1 && !o.contains(QStringLiteral("y"))
              && !o.contains(QStringLiteral("z")));
        const LookupTable back = LookupTable::fromJson(o);
        CHECK(back.axes == 1 && back.values == one.values && back.yCount() == 1 && back.zCount() == 1);
    }
    // The 1.2.11 test build counted the output as an axis: its "axes" 2 was
    // X -> Y (no "y" key), its 3 was X, Y -> Z (no "z" key).
    {
        QJsonObject x;
        x["channel"] = QStringLiteral("CLT");
        x["type"] = QStringLiteral("default");
        x["sites"] = QJsonArray{80, 90, 100};
        QJsonObject oldTwo;
        oldTwo["axes"] = 2;
        oldTwo["output"] = QStringLiteral("Fan");
        oldTwo["x"] = x;
        oldTwo["values"] = QJsonArray{0, 50, 100};
        const LookupTable a = LookupTable::fromJson(oldTwo);
        CHECK(a.axes == 1 && a.cellCount() == 3 && a.x.sites.size() == 3);
        QJsonObject y = x;
        y["channel"] = QStringLiteral("MAP");
        y["sites"] = QJsonArray{20, 40};
        QJsonObject oldThree = oldTwo;
        oldThree["axes"] = 3;
        oldThree["y"] = y;
        oldThree["values"] = QJsonArray{1, 2, 3, 4, 5, 6};
        const LookupTable b = LookupTable::fromJson(oldThree);
        CHECK(b.axes == 2 && b.y.channel == QStringLiteral("MAP") && b.cellCount() == 6);
    }
}

// An older document's 2x16 and 8x8, opened: 1-axis and 2-axis tables, the axes
// whose sites fit their channel on Default, the one that does not left float.
void testMigration()
{
    QJsonObject rpm, map;
    rpm["name"] = QStringLiteral("RPM");
    rpm["dataType"] = QStringLiteral("u16");
    rpm["decimalPlaces"] = 0;
    rpm["userDefined"] = true;
    map["name"] = QStringLiteral("MAP");
    map["dataType"] = QStringLiteral("u16");
    map["decimalPlaces"] = 1;
    map["userDefined"] = true;

    QJsonObject t2;
    t2["output"] = QStringLiteral("Fuel");
    t2["dataType"] = QStringLiteral("u8");
    t2["xChannel"] = QStringLiteral("RPM");
    t2["xSites"] = QJsonArray{500, 1000, 2000};
    t2["outputs"] = QJsonArray{10, 20, 30};
    QJsonObject t2odd = t2;
    t2odd["output"] = QStringLiteral("Odd");
    t2odd["xSites"] = QJsonArray{500.25, 1000, 2000}; // a quarter RPM: not a u16
    QJsonObject t8;
    t8["output"] = QStringLiteral("Spark");
    t8["dataType"] = QStringLiteral("float");
    t8["xChannel"] = QStringLiteral("RPM");
    t8["yChannel"] = QStringLiteral("MAP");
    t8["xSites"] = QJsonArray{1000, 3000};
    t8["ySites"] = QJsonArray{20.5, 100};
    t8["outputs"] = QJsonArray{1, 2, 3, 4};

    QJsonObject root;
    root["fileType"] = QStringLiteral("CANTripleConfig");
    root["fileVersion"] = 25;
    root["userChannels"] = QJsonArray{rpm, map};
    root["tables2x16"] = QJsonArray{t2, t2odd};
    root["tables8x8"] = QJsonArray{t8};

    // Saved as every release up to 1.1.3 wrote a .ct3: indented JSON.
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("older.ct3"));
    QFile file(path);
    CHECK(file.open(QIODevice::WriteOnly));
    file.write(QJsonDocument(root).toJson());
    file.close();
    Configuration config;
    QString error;
    const bool loaded = config.loadFromFile(path, &error);
    if (!loaded)
        std::printf("  the older document did not open: %s\n", qPrintable(error));
    CHECK(loaded);
    CHECK(config.tables.size() == 3);
    if (config.tables.size() == 3) {
        CHECK(config.tables[0].axes == 1 && config.tables[0].x.channelType);
        CHECK(!config.tables[1].x.channelType
              && config.tables[1].x.dataType == QStringLiteral("float")
              && config.tables[1].x.decimalPlaces == 2); // what 500.25 needs
        CHECK(config.tables[2].axes == 2 && config.tables[2].x.channelType
              && config.tables[2].y.channelType); // 20.5 is a u16 of 1 decimal place
        CHECK(config.tables[2].values == QList<double>({1, 2, 3, 4}));
    }
}

// ---------------------------------------------------------------- packing
void testPacking()
{
    Configuration config;
    addChannel(config, QStringLiteral("RPM"), QStringLiteral("u16"), 0);
    addChannel(config, QStringLiteral("MAP"), QStringLiteral("u16"), 1);
    {
        const LookupTable t = twoAxisExample();
        const PackedTable p = packTable(config, t);
        CHECK(p.error.isEmpty() && !p.floatValues);
        CHECK(p.def.flags == (TABLEFLAG_ACTIVE | TABLEFLAG_X_INTERP | TABLEFLAG_Y_AXIS));
        CHECK(p.def.x_count == 5 && p.def.y_count == 3 && p.def.z_count == 1);
        CHECK(p.def.x_type == TABLE_TYPE_U16 && p.def.x_dps == 0);
        CHECK(p.def.y_type == TABLE_TYPE_U16 && p.def.y_dps == 1);
        CHECK(p.def.value_type == TABLE_TYPE_S16 && p.def.value_dps == 1);
        uint32_t xo = 0, yo = 0, zo = 0, vo = 0;
        const uint32_t bytes = tableLayout(p.def, &xo, &yo, &zo, &vo);
        // X 5 x 2 = 10, Y from 10: 3 x 2 = 6, values from 16: 15 x 2 = 30.
        CHECK(bytes == 46u && xo == 0u && yo == 10u && vo == 16u);
        CHECK(p.def.chunk_count == 2 && p.bytes.size() == 64);
        // The stored numbers, little-endian: X site 4 (7000), Y site 0 (205 =
        // 20.5 x 10), value 14 (4 x 2.5 - 2 x 1.1 = 7.8 -> 78).
        const auto u16At = [&](uint32_t off) {
            return int(uchar(p.bytes[int(off)])) | (int(uchar(p.bytes[int(off) + 1])) << 8);
        };
        CHECK(u16At(xo + 8) == 7000 && u16At(yo) == 205 && u16At(vo + 28) == 78);
        LookupTable back;
        CHECK(unpackTable(p.def, p.bytes, &back));
        CHECK(back.axes == 2 && back.x.sites == t.x.sites && back.y.sites == t.y.sites);
        CHECK(sameValues(back.values, t.values));

        // A value the output's type does not hold sends the lot as floats.
        LookupTable odd = t;
        odd.values[3] = 1.25; // s16 of 1 decimal place holds 1.2 or 1.3
        const PackedTable q = packTable(config, odd);
        CHECK(q.error.isEmpty() && q.floatValues && q.def.value_type == TABLE_TYPE_F32);
        LookupTable oddBack;
        CHECK(unpackTable(q.def, q.bytes, &oddBack) && std::fabs(oddBack.values[3] - 1.25) < 1e-6);

        // A site its axis does not hold is refused, by name.
        LookupTable wide = t;
        wide.x.sites[4] = 70000; // past a u16
        const PackedTable w = packTable(config, wide);
        CHECK(w.error.contains(QStringLiteral("X site 5")) && w.bytes.isEmpty());
    }
    {
        // 3 axes: the Z sites after the Y, a grid at each, the grid at Z site
        // 3 where the arithmetic puts it.
        const LookupTable t = threeAxisExample();
        const PackedTable p = packTable(config, t);
        CHECK(p.error.isEmpty() && !p.floatValues);
        CHECK(p.def.flags == (TABLEFLAG_ACTIVE | TABLEFLAG_X_INTERP | TABLEFLAG_Y_AXIS | TABLEFLAG_Z_AXIS));
        CHECK(p.def.z_count == 4 && p.def.z_type == TABLE_TYPE_S8 && p.def.z_dps == 0);
        uint32_t xo = 0, yo = 0, zo = 0, vo = 0;
        const uint32_t bytes = tableLayout(p.def, &xo, &yo, &zo, &vo);
        // X 10, Y 6 (to 16), Z 4 bytes from 16 (to 20), values from 20: 60 x 2.
        CHECK(bytes == 140u && zo == 16u && vo == 20u && p.def.chunk_count == 5);
        CHECK(qint8(p.bytes[int(zo)]) == -1 && qint8(p.bytes[int(zo) + 3]) == 5);
        // Value (i 2, j 1, k 3): 5 - 1.1 + 30 = 33.9 -> 339, at ((3*3+1)*5+2) = 52.
        const auto s16At = [&](uint32_t off) {
            return qint16(quint16(uchar(p.bytes[int(off)])) | (quint16(uchar(p.bytes[int(off) + 1])) << 8));
        };
        CHECK(s16At(vo + 2 * 52) == 339);
        LookupTable back;
        CHECK(unpackTable(p.def, p.bytes, &back));
        CHECK(back.axes == 3 && back.z.sites == t.z.sites && !back.z.interp);
        CHECK(sameValues(back.values, t.values));
        // A Z site past its type, refused by name.
        LookupTable wide = t;
        wide.z.sites[3] = 200; // past an s8
        CHECK(packTable(config, wide).error.contains(QStringLiteral("Z site 4")));
    }

    // Every type round-trips, at its decimals, on every axis.
    const char *types[] = {"u8", "u16", "u32", "s8", "s16", "s32", "float"};
    for (const char *xtName : types)
        for (const char *vtName : types) {
            LookupTable r;
            r.axes = 3;
            r.outputChannel = QStringLiteral("Out");
            r.dataType = QLatin1String(vtName);
            r.decimalPlaces = (QLatin1String(vtName) == QLatin1String("float")) ? 3 : 1;
            for (TableAxis *a : {&r.x, &r.y, &r.z}) {
                a->channel = QStringLiteral("Nope");
                a->channelType = false;
                a->dataType = QLatin1String(xtName);
                a->decimalPlaces = 1;
            }
            r.x.sites = {0.0, 1.5, 12.7};
            r.y.sites = {0.5, 9.9};
            r.z.sites = {0.0, 2.5};
            const bool signedValues = vtName[0] == 's' || vtName[0] == 'f';
            for (int k = 0; k < 2; ++k)
                for (int j = 0; j < 2; ++j)
                    r.values << (signedValues ? -3.2 : 3.2) << 0.0 << 12.5 - k - j;
            const PackedTable pr = packTable(config, r);
            LookupTable rb;
            const bool ok = pr.error.isEmpty() && !pr.floatValues && unpackTable(pr.def, pr.bytes, &rb);
            const bool equal = ok && sameValues(rb.x.sites, r.x.sites, 1e-5)
                               && sameValues(rb.y.sites, r.y.sites, 1e-5)
                               && sameValues(rb.z.sites, r.z.sites, 1e-5)
                               && sameValues(rb.values, r.values, 1e-5);
            if (!equal)
                std::printf("  %s axes, %s values: did not round-trip (%s)\n", xtName, vtName,
                            qPrintable(pr.error));
            CHECK(equal);
        }
}

// ------------------------------------------------------------- the output
void testOutputType()
{
    Configuration config;
    config.setCapacity(anyShapeTarget());
    addChannel(config, QStringLiteral("RPM"), QStringLiteral("u16"), 0);
    LookupTable t;
    t.outputChannel = QStringLiteral("Boost Target");
    t.dataType = QStringLiteral("float");
    t.decimalPlaces = 3;
    t.x.channel = QStringLiteral("RPM");
    t.x.sites = {1000, 3000, 5000};
    t.values = {100.5, 150, 200.5};
    // Not in the catalogue yet: the type it was entered in.
    CHECK(tableValueType(config, t) == num("float", 3));
    CHECK(packTable(config, t).def.value_type == TABLE_TYPE_F32);
    // In the catalogue as a u16 of 1 dp: that, whatever the table says.
    addChannel(config, QStringLiteral("Boost Target"), QStringLiteral("u16"), 1);
    CHECK(tableValueType(config, t) == num("u16", 1));
    const PackedTable p = packTable(config, t);
    CHECK(p.error.isEmpty() && !p.floatValues);
    CHECK(p.def.value_type == TABLE_TYPE_U16 && p.def.value_dps == 1);
    // Retyped in Edit Custom Channel as a u8 of no decimals, which does not
    // hold 100.5: the values go as floats, and Check Channels says so.
    addChannel(config, QStringLiteral("Boost Target"), QStringLiteral("u8"), 0);
    CHECK(tableValueType(config, t) == num("u8", 0));
    const PackedTable q = packTable(config, t);
    CHECK(q.error.isEmpty() && q.floatValues && q.def.value_type == TABLE_TYPE_F32);
    config.tables << t;
    bool warned = false;
    for (const ValidationIssue &vi : validateConfiguration(config))
        warned = warned
                 || (vi.severity == ValidationIssue::Warning && vi.location == QStringLiteral("Table 1")
                     && vi.message.contains("keeps its values as floats"));
    CHECK(warned);
    // A boolean output is a u8 of no decimals.
    addChannel(config, QStringLiteral("Boost Target"), QStringLiteral("boolean"), 0);
    CHECK(tableValueType(config, t) == num("u8", 0));
    // And the mapper sends the channel's type.
    addChannel(config, QStringLiteral("Boost Target"), QStringLiteral("s16"), 1);
    const MappingResult mr = mapToDevice(config);
    if (!mr.ok())
        std::printf("  %s\n", qPrintable(mr.errors.join(QStringLiteral("; "))));
    CHECK(mr.ok() && mr.tables.tableDefs.size() == 1);
    if (mr.tables.tableDefs.size() == 1)
        CHECK(mr.tables.tableDefs[0].value_type == TABLE_TYPE_S16
              && mr.tables.tableDefs[0].value_dps == 1);
}

// ----------------------------------------------------------------- mapper
// A document (a QObject, so filled in place) for `target`: a 1-axis table of
// n1 sites and a 2-axis one of nx2 x ny2, on RPM (u16) and MAP (u16, 1 dp), and
// with nz3 > 0 a 3-axis one of 4 x 3 x nz3 on RPM, MAP and Gear (s8).
void mapperDocument(Configuration &config, const DeviceCapacity &target, int n1, int nx2, int ny2,
                    int nz3 = 0)
{
    config.setCapacity(target);
    addChannel(config, QStringLiteral("RPM"), QStringLiteral("u16"), 0);
    addChannel(config, QStringLiteral("MAP"), QStringLiteral("u16"), 1);
    addChannel(config, QStringLiteral("Gear"), QStringLiteral("s8"), 0);
    LookupTable one;
    one.outputChannel = QStringLiteral("Fuel Trim");
    one.dataType = QStringLiteral("u8");
    one.decimalPlaces = 1;
    one.x.channel = QStringLiteral("RPM");
    for (int i = 0; i < n1; ++i) {
        one.x.sites << 500 + 250 * i;
        one.values << (i % 20) * 0.5;
    }
    LookupTable two;
    two.axes = 2;
    two.outputChannel = QStringLiteral("Spark");
    two.dataType = QStringLiteral("s16");
    two.decimalPlaces = 1;
    two.x.channel = QStringLiteral("RPM");
    two.y.channel = QStringLiteral("MAP");
    for (int i = 0; i < nx2; ++i)
        two.x.sites << 600 + 500 * i;
    for (int j = 0; j < ny2; ++j)
        two.y.sites << 20.5 + 10 * j;
    for (int j = 0; j < ny2; ++j)
        for (int i = 0; i < nx2; ++i)
            two.values << (i - j) * 1.5;
    config.tables << one << two;
    if (nz3 > 0) {
        LookupTable three;
        three.axes = 3;
        three.outputChannel = QStringLiteral("Boost Target");
        three.dataType = QStringLiteral("u16");
        three.decimalPlaces = 1;
        three.x.channel = QStringLiteral("RPM");
        three.y.channel = QStringLiteral("MAP");
        three.z.channel = QStringLiteral("Gear");
        three.z.interp = false;
        three.x.sites = {1000, 2000, 4000, 6000};
        three.y.sites = {30, 60, 90};
        for (int k = 0; k < nz3; ++k)
            three.z.sites << k + 1;
        for (int k = 0; k < nz3; ++k)
            for (int j = 0; j < 3; ++j)
                for (int i = 0; i < 4; ++i)
                    three.values << 100 + 10 * k + 2.5 * j + 0.5 * i;
        config.tables << three;
    }
}

void testMapper()
{
    // A target that keeps tables of any shape: every table a Def and chunks.
    const DeviceCapacity anyShape = anyShapeTarget();
    CHECK(anyShape.flexibleTables());
    {
        Configuration config;
        mapperDocument(config, anyShape, 20, 12, 10, 6);
        // And a table reading the first's output, a u8 of 1 decimal place,
        // registered as the Tables dialog's OK registers it: over its type's
        // range, which is what a Get reads its type back from.
        Channel trim;
        trim.name = QStringLiteral("Fuel Trim");
        trim.dataType = QStringLiteral("u8");
        trim.decimalPlaces = 1;
        trim.minValue = 0;
        trim.maxValue = 25.5;
        trim.userDefined = true;
        config.catalog().addOrUpdateUserChannel(trim);
        LookupTable chained;
        chained.outputChannel = QStringLiteral("Trim Scale");
        chained.dataType = QStringLiteral("u16");
        chained.decimalPlaces = 2;
        chained.x.channel = QStringLiteral("Fuel Trim");
        chained.x.sites = {0, 2.5, 9.5};
        chained.values = {1, 1.5, 2};
        config.tables << chained;
        const MappingResult mr = mapToDevice(config);
        if (!mr.ok())
            std::printf("  %s\n", qPrintable(mr.errors.join(QStringLiteral("; "))));
        CHECK(mr.ok());
        CHECK(mr.tables.tableDefs.size() == 4);
        CHECK(mr.tables.tables2x16Def.isEmpty() && mr.tables.tables8x8Def.isEmpty());
        if (mr.tables.tableDefs.size() == 4) {
            const TableDef &a = mr.tables.tableDefs[0];
            const TableDef &b = mr.tables.tableDefs[1];
            const TableDef &c = mr.tables.tableDefs[2];
            const TableDef &d = mr.tables.tableDefs[3];
            CHECK(a.first_chunk == 0 && b.first_chunk == a.chunk_count
                  && c.first_chunk == b.first_chunk + b.chunk_count
                  && d.first_chunk == c.first_chunk + c.chunk_count);
            CHECK(int(d.first_chunk) + d.chunk_count == int(mr.tables.tableData.size()));
            CHECK(a.x_count == 20 && !(a.flags & (TABLEFLAG_Y_AXIS | TABLEFLAG_Z_AXIS))
                  && a.y_signal_idx == TABLE_NO_INPUT && a.z_signal_idx == TABLE_NO_INPUT);
            CHECK(b.x_count == 12 && b.y_count == 10 && (b.flags & TABLEFLAG_Y_AXIS)
                  && !(b.flags & TABLEFLAG_Z_AXIS) && b.z_signal_idx == TABLE_NO_INPUT);
            CHECK(c.x_count == 4 && c.y_count == 3 && c.z_count == 6
                  && (c.flags & TABLEFLAG_Y_AXIS) && (c.flags & TABLEFLAG_Z_AXIS)
                  && !(c.flags & TABLEFLAG_Z_INTERP) && c.z_type == TABLE_TYPE_S8);
            CHECK(a.x_type == TABLE_TYPE_U16 && a.value_type == TABLE_TYPE_U8 && a.value_dps == 1);
            CHECK(b.y_type == TABLE_TYPE_U16 && b.y_dps == 1 && b.value_type == TABLE_TYPE_S16);
            CHECK(a.x_signal_idx == b.x_signal_idx && c.x_signal_idx == a.x_signal_idx
                  && c.y_signal_idx == b.y_signal_idx); // one channel, one slot
            CHECK(c.z_signal_idx != TABLE_NO_INPUT && c.z_signal_idx != c.x_signal_idx);
            CHECK(d.x_signal_idx == a.dest_signal_idx && d.x_type == TABLE_TYPE_U8 && d.x_dps == 1);
        }
        // A Get: the same tables and numbers. An axis comes back on Default
        // where the unit keeps its channel's type and it is the axis's: table
        // 4's, on table 1's output. RPM, MAP and Gear are written by nothing
        // here, so the unit keeps no type for them (they come back as floats),
        // and their axes come back in their own types, spelled out.
        Configuration back;
        mapFromDevice(mr.tables, back);
        CHECK(back.tables.size() == 4);
        if (back.tables.size() == 4) {
            for (int k = 0; k < 4; ++k) {
                const LookupTable &want = config.tables[k];
                const LookupTable &got = back.tables[k];
                CHECK(got.axes == want.axes && got.outputChannel == want.outputChannel);
                CHECK(got.dataType == want.dataType && got.decimalPlaces == want.decimalPlaces);
                CHECK(got.x.channel == want.x.channel && got.x.sites == want.x.sites);
                CHECK(got.x.interp == want.x.interp);
                CHECK(sameValues(got.values, want.values));
            }
            const auto spelled = [](const TableAxis &a, const char *type, int dps) {
                return !a.channelType && a.dataType == QLatin1String(type) && a.decimalPlaces == dps;
            };
            CHECK(spelled(back.tables[0].x, "u16", 0) && spelled(back.tables[1].x, "u16", 0));
            CHECK(back.tables[1].y.channel == QStringLiteral("MAP")
                  && spelled(back.tables[1].y, "u16", 1));
            CHECK(back.tables[1].y.sites == config.tables[1].y.sites);
            CHECK(back.tables[2].z.channel == QStringLiteral("Gear")
                  && spelled(back.tables[2].z, "s8", 0) && !back.tables[2].z.interp
                  && back.tables[2].z.sites == config.tables[2].z.sites);
            if (!back.tables[3].x.channelType) {
                TableNumberType own;
                const bool known = channelNumberType(back, back.tables[3].x.channel, &own);
                std::printf("  table 4 came back: X %s %d dp; its channel %s %s %d dp\n",
                            qPrintable(back.tables[3].x.dataType), back.tables[3].x.decimalPlaces,
                            known ? "known as" : "unknown", qPrintable(own.dataType),
                            own.decimalPlaces);
            }
            CHECK(back.tables[3].x.channelType);
        }
    }

    // Any other target: a 2x16 and an 8x8; a larger table, or one of 3 axes,
    // refused by name.
    {
        Configuration fits;
        mapperDocument(fits, DeviceCapacity::builtIn(), 16, 8, 8);
        const MappingResult mr = mapToDevice(fits);
        CHECK(mr.ok() && mr.tables.tableDefs.isEmpty());
        CHECK(mr.tables.tables2x16Def.size() == 1 && mr.tables.tables8x8Def.size() == 1);
        if (mr.tables.tables2x16Def.size() == 1)
            CHECK(mr.tables.tables2x16Def[0].x_count == 16
                  && std::fabs(mr.tables.tables2x16Def[0].x_sites[15] - 4250.0f) < 1e-3f);
        Configuration big;
        mapperDocument(big, DeviceCapacity::builtIn(), 20, 9, 8, 2);
        const MappingResult refused = mapToDevice(big);
        CHECK(!refused.ok());
        CHECK(contains(refused.errors, QStringLiteral("Table 1: 20 X sites"), QStringLiteral("2.0.12")));
        CHECK(contains(refused.errors, QStringLiteral("Table 2: 9 x 8 sites"), QStringLiteral("2.0.12")));
        CHECK(contains(refused.errors, QStringLiteral("Table 3: a 3-axis table"), QStringLiteral("2.0.12")));
    }

    // Mapped for a 2.0.12, sent to an older unit: down to the 2x16 and 8x8
    // where they fit (the same numbers, as floats), refused where they do not.
    {
        Configuration small;
        mapperDocument(small, anyShape, 10, 4, 3);
        const MappingResult mr = mapToDevice(small);
        CHECK(mr.ok());
        const DeviceCapacity older = DeviceCapacity::builtIn();
        CHECK(!contains(tablesExceeding(mr.tables, older), QStringLiteral("lookup table")));
        const DeviceTables sent = tablesForUnit(mr.tables, older);
        CHECK(sent.tableDefs.isEmpty() && sent.tableData.isEmpty());
        CHECK(sent.tables2x16Def.size() == 1 && sent.tables8x8Def.size() == 1
              && sent.tables8x8Row.size() == TABLE_8X8_SITES);
        if (sent.tables2x16Def.size() == 1 && sent.tables8x8Def.size() == 1) {
            const TableDef &d = mr.tables.tableDefs[0];
            CHECK(sent.tables2x16Def[0].x_count == 10
                  && sent.tables2x16Def[0].x_signal_idx == d.x_signal_idx
                  && sent.tables2x16Def[0].dest_signal_idx == d.dest_signal_idx);
            CHECK(std::fabs(sent.tables2x16Def[0].x_sites[9] - 2750.0f) < 1e-3f);
            CHECK(std::fabs(sent.tables2x16Out[0].outputs[3] - 1.5f) < 1e-6f);
            CHECK(sent.tables8x8Def[0].x_count == 4 && sent.tables8x8Def[0].y_count == 3);
            CHECK(std::fabs(sent.tables8x8Def[0].y_sites[2] - 40.5f) < 1e-4f);
            CHECK(std::fabs(sent.tables8x8Row[2].v[3] - 1.5f) < 1e-6f); // (3 - 2) x 1.5
        }
        Configuration large;
        mapperDocument(large, anyShape, 30, 4, 3, 2);
        const MappingResult lm = mapToDevice(large);
        CHECK(lm.ok());
        const QStringList exceeding = tablesExceeding(lm.tables, older);
        CHECK(contains(exceeding, QStringLiteral("1-axis lookup table of 30 sites")));
        CHECK(contains(exceeding, QStringLiteral("3-axis lookup table of 4 x 3 x 2 sites")));
    }
}

// ----------------------------------------------------------------- checks
void testChecks()
{
    // Too large for its target, or of 3 axes where it runs none: an error
    // before any Send.
    {
        Configuration big;
        mapperDocument(big, DeviceCapacity::builtIn(), 20, 4, 4, 2);
        bool tooBig = false, noThree = false;
        for (const ValidationIssue &vi : validateConfiguration(big)) {
            tooBig = tooBig
                     || (vi.severity == ValidationIssue::Error && vi.message.contains("20 sites")
                         && vi.message.contains("1-axis") && vi.message.contains("2.0.12"));
            noThree = noThree
                      || (vi.severity == ValidationIssue::Error && vi.location == QStringLiteral("Table 3")
                          && vi.message.contains("3-axis") && vi.message.contains("2.0.12"));
        }
        CHECK(tooBig);
        CHECK(noThree);
    }
    // A site its axis's type does not hold: an error, on any axis; a value
    // the output's does not: a warning (the table keeps its values as floats).
    {
        Configuration config;
        mapperDocument(config, anyShapeTarget(), 4, 3, 3, 3);
        config.tables[0].x.channelType = false;
        config.tables[0].x.dataType = QStringLiteral("u8");
        config.tables[0].x.decimalPlaces = 0;
        config.tables[0].x.sites = {10, 20, 300, 400};
        config.tables[1].values[0] = 0.25;
        config.tables[2].z.sites[2] = 300; // past Gear's s8
        bool siteError = false, valueWarning = false, zError = false;
        for (const ValidationIssue &vi : validateConfiguration(config)) {
            siteError = siteError
                        || (vi.severity == ValidationIssue::Error && vi.location == QStringLiteral("Table 1")
                            && vi.message.contains("X site 3") && vi.message.contains("u8"));
            valueWarning = valueWarning
                           || (vi.severity == ValidationIssue::Warning
                               && vi.location == QStringLiteral("Table 2")
                               && vi.message.contains("keeps its values as floats"));
            zError = zError
                     || (vi.severity == ValidationIssue::Error && vi.location == QStringLiteral("Table 3")
                         && vi.message.contains("Z site 3") && vi.message.contains("s8"));
        }
        CHECK(siteError);
        CHECK(valueWarning);
        CHECK(zError);
    }
    // A 3-axis table with a value short: the grid count is checked.
    {
        Configuration config;
        mapperDocument(config, anyShapeTarget(), 4, 3, 3, 2);
        config.tables[2].values.removeLast();
        bool said = false;
        for (const ValidationIssue &vi : validateConfiguration(config))
            said = said || (vi.severity == ValidationIssue::Error && vi.location == QStringLiteral("Table 3")
                            && vi.message.contains("each Z site's grid"));
        CHECK(said);
    }
}

#ifdef CT_HAS_V2_ORACLE
// ------------------------------------------------------------- the unit

// The unit's arithmetic for one table, in double precision past the one
// rounding the unit makes before its lookup: an input in an axis's stored
// units is the channel's float times 10^dps, in float.
double reference(const Configuration &config, const LookupTable &t, float x, float y, float z)
{
    const auto scale = [](const TableNumberType &n) {
        return n.dataType == QLatin1String("float") ? 1.0 : std::pow(10.0, n.decimalPlaces);
    };
    const auto stored = [&](double v, const TableNumberType &n) {
        return n.dataType == QLatin1String("float") ? double(float(v)) : std::round(v * scale(n));
    };
    const auto input = [&](float v, const TableNumberType &n) {
        return n.dataType == QLatin1String("float") ? double(v)
                                                    : double(v * float(scale(n)));
    };
    const auto resolve = [](double v, const QList<double> &s, bool interp, int *i0, int *i1,
                            double *w) {
        const int n = int(s.size());
        if (n <= 1 || v <= s[0]) {
            *i0 = *i1 = 0;
            *w = 0;
            return;
        }
        if (v >= s[n - 1]) {
            *i0 = *i1 = n - 1;
            *w = 0;
            return;
        }
        int i = 0;
        while (i < n - 1 && v >= s[i + 1])
            ++i;
        const double frac = (v - s[i]) / (s[i + 1] - s[i]);
        if (interp) {
            *i0 = i;
            *i1 = i + 1;
            *w = frac;
        } else {
            *i0 = *i1 = frac < 0.5 ? i : i + 1;
            *w = 0;
        }
    };
    const auto storedSites = [&](const TableAxis &a, const TableNumberType &n) {
        QList<double> out;
        for (double s : a.sites)
            out << stored(s, n);
        return out;
    };
    TableNumberType vt = tableValueType(config, t);
    for (double v : t.values)
        if (!fitsNumberType(v, vt)) {
            vt.dataType = QStringLiteral("float");
            break;
        }
    int xi0, xi1, yi0 = 0, yi1 = 0, zi0 = 0, zi1 = 0;
    double xw, yw = 0, zw = 0;
    const TableNumberType xt = resolveAxisType(config, t.x);
    resolve(input(x, xt), storedSites(t.x, xt), t.x.interp, &xi0, &xi1, &xw);
    if (t.hasY()) {
        const TableNumberType yt = resolveAxisType(config, t.y);
        resolve(input(y, yt), storedSites(t.y, yt), t.y.interp, &yi0, &yi1, &yw);
    }
    if (t.hasZ()) {
        const TableNumberType zt = resolveAxisType(config, t.z);
        resolve(input(z, zt), storedSites(t.z, zt), t.z.interp, &zi0, &zi1, &zw);
    }
    const int nx = t.xCount(), ny = t.yCount();
    const auto cell = [&](int i, int j, int k) { return stored(t.values.value((k * ny + j) * nx + i), vt); };
    const auto grid = [&](int k) {
        const double top = cell(xi0, yi0, k) * (1 - xw) + cell(xi1, yi0, k) * xw;
        const double bot = cell(xi0, yi1, k) * (1 - xw) + cell(xi1, yi1, k) * xw;
        return top * (1 - yw) + bot * yw;
    };
    return (grid(zi0) * (1 - zw) + grid(zi1) * zw) / scale(vt);
}

// Random tables of every shape and type, mapped by the Manager and run by the
// unit.
void testTheUnit()
{
    std::mt19937 rng(20261102u);
    const auto below = [&rng](int n) { return int(rng() % unsigned(n)); };
    const auto chance = [&](int percent) { return below(100) < percent; };
    struct In {
        const char *name;
        const char *type;
        int dps;
    };
    const In inputs[] = {{"In A", "u16", 0}, {"In B", "u16", 1}, {"In C", "s16", 2},
                         {"In D", "float", 3}, {"In E", "u8", 0}};
    const char *valueTypes[] = {"u8", "u16", "u32", "s8", "s16", "s32", "float"};
    const DeviceCapacity unit = anyShapeTarget();
    int shapesRun[4] = {0, 0, 0, 0};

    for (int round = 0; round < 40; ++round) {
        Configuration config;
        config.setCapacity(unit);
        for (const In &in : inputs)
            addChannel(config, QLatin1String(in.name), QLatin1String(in.type), in.dps);
        // Sites ascending in an axis type, inside its range, and stored as
        // integers a float holds exactly (under 2^24), as the unit reads them.
        // A stride of at most span / (n + 1), from at most one stride in: the
        // last site stays inside the span.
        const auto sitesFor = [&](const TableNumberType &type, int n) {
            double lo = 0, hi = 0, step = 0;
            numberTypeRange(type, &lo, &hi, &step);
            if (step == 0) { // float: 0.125 steps, exact in a float
                step = 0.125;
                lo = -500;
                hi = 500;
            }
            lo = qMax(lo, -8e6 * step);
            hi = qMin(hi, 8e6 * step);
            const double span = qMin(hi - lo, step * 4000.0);
            const int stride = qMax(1, int(span / step / (n + 1)));
            QList<double> s;
            double at = lo + step * below(stride);
            for (int i = 0; i < n; ++i) {
                s << at;
                at += step * (1 + below(stride));
            }
            return s;
        };
        const int ntables = 1 + below(6);
        for (int k = 0; k < ntables; ++k) {
            LookupTable t;
            t.axes = 1 + below(3);
            ++shapesRun[t.axes];
            t.outputChannel = QStringLiteral("Out %1").arg(k);
            const char *vtName = valueTypes[below(7)];
            t.dataType = QLatin1String(vtName);
            const int maxDps = (t.dataType == QLatin1String("u8") || t.dataType == QLatin1String("s8")) ? 2 : 3;
            t.decimalPlaces = below(maxDps + 1);
            const auto axisFor = [&](TableAxis &a, int n) {
                const In &in = inputs[below(5)];
                a.channel = QLatin1String(in.name);
                a.channelType = chance(70);
                if (!a.channelType) {
                    const char *axisTypes[] = {"u8", "u16", "u32", "s8", "s16", "s32", "float"};
                    a.dataType = QLatin1String(axisTypes[below(7)]);
                    a.decimalPlaces = below(3);
                }
                a.interp = chance(70);
                a.sites = sitesFor(resolveAxisType(config, a), n);
            };
            // The first may be large; a 3-axis table stays smaller a side.
            const int big = (k == 0 && chance(25)) ? (t.axes == 3 ? 16 : TABLE_MAX_SITES)
                                                   : (t.axes == 3 ? 5 : 12);
            axisFor(t.x, 1 + below(t.axes == 1 ? qMax(big, 24) : big));
            if (t.hasY())
                axisFor(t.y, 1 + below(big));
            if (t.hasZ())
                axisFor(t.z, 1 + below(big));
            double lo = 0, hi = 0, step = 0;
            numberTypeRange(tableValueType(config, t), &lo, &hi, &step);
            if (step == 0) {
                step = 0.001;
                lo = -1000;
                hi = 1000;
            }
            lo = qMax(lo, -1e6);
            hi = qMin(hi, 1e6);
            for (int c = 0; c < t.cellCount(); ++c)
                t.values << lo + step * std::floor(double(rng() % 100000u) / 100000.0 * ((hi - lo) / step));
            config.tables << t;
        }
        const MappingResult mr = mapToDevice(config);
        if (!mr.ok()) {
            std::printf("  round %d: %s\n", round, qPrintable(mr.errors.join(QStringLiteral("; "))));
            CHECK(false);
            continue;
        }
        // The inputs the tables read, and the probes: on, between and past the
        // sites of the axes that read each.
        QList<unsigned short> inIdx;
        for (const TableDef &d : mr.tables.tableDefs) {
            for (const quint16 s : {d.x_signal_idx, d.y_signal_idx, d.z_signal_idx})
                if (s != TABLE_NO_INPUT && !inIdx.contains(s))
                    inIdx << s;
        }
        const int probes = 60;
        QVector<float> probe(probes * inIdx.size());
        for (int p = 0; p < probes; ++p)
            for (int k = 0; k < inIdx.size(); ++k) {
                // An axis that reads this input, and a value on it.
                QList<double> sites;
                for (int t = 0; t < config.tables.size(); ++t) {
                    const TableDef &d = mr.tables.tableDefs[t];
                    if (d.x_signal_idx == inIdx[k])
                        sites = config.tables[t].x.sites;
                    else if (d.y_signal_idx == inIdx[k] && config.tables[t].hasY())
                        sites = config.tables[t].y.sites;
                    else if (d.z_signal_idx == inIdx[k] && config.tables[t].hasZ())
                        sites = config.tables[t].z.sites;
                }
                const double a = sites.first(), b = sites.last();
                const double span = qMax(1.0, b - a);
                double v = 0;
                switch (below(4)) {
                case 0: v = sites[below(int(sites.size()))]; break;
                case 1: v = a - span * 0.1 * (1 + below(3)); break;
                case 2: v = b + span * 0.1 * (1 + below(3)); break;
                default: v = a + span * double(below(10000)) / 10000.0; break;
                }
                probe[p * inIdx.size() + k] = float(v);
            }
        const unsigned short channels = (unsigned short)mr.tables.signalConfigs.size();
        QVector<float> out(probes * channels);
        const long rc = v2o_tables_eval(channels, mr.tables.tableDefs.constData(),
                                        unsigned(mr.tables.tableDefs.size()),
                                        mr.tables.tableData.constData(),
                                        unsigned(mr.tables.tableData.size()), inIdx.constData(),
                                        unsigned(inIdx.size()), probe.constData(), probes, out.data());
        if (rc != 0) {
            std::printf("  round %d: the unit refused the tables (%ld)\n", round, rc);
            CHECK(false);
            continue;
        }
        const auto probeOf = [&](int p, quint16 signal) {
            const int k = int(inIdx.indexOf(signal));
            return k >= 0 ? probe[p * inIdx.size() + k] : 0.0f;
        };
        for (int p = 0; p < probes; ++p)
            for (int t = 0; t < config.tables.size(); ++t) {
                const TableDef &d = mr.tables.tableDefs[t];
                const LookupTable &lt = config.tables[t];
                const float x = probeOf(p, d.x_signal_idx);
                const float y = lt.hasY() ? probeOf(p, d.y_signal_idx) : 0.0f;
                const float z = lt.hasZ() ? probeOf(p, d.z_signal_idx) : 0.0f;
                const double want = reference(config, lt, x, y, z);
                const double got = out[p * channels + d.dest_signal_idx];
                double magnitude = 1;
                for (double v : lt.values)
                    magnitude = qMax(magnitude, std::fabs(v));
                ++checks;
                if (!(std::fabs(got - want) <= 4e-6 * magnitude + 1e-9)) {
                    ++fails;
                    std::printf("  round %d probe %d table %d (%d-axis %dx%dx%d, %s %d dp): unit %.9g, "
                                "arithmetic %.9g\n",
                                round, p, t, lt.axes, lt.xCount(), lt.yCount(), lt.zCount(),
                                qPrintable(lt.dataType), lt.decimalPlaces, got, want);
                    return;
                }
            }
    }
    std::printf("  the unit ran %d 1-axis, %d 2-axis and %d 3-axis tables\n", shapesRun[1],
                shapesRun[2], shapesRun[3]);
    CHECK(shapesRun[1] > 10 && shapesRun[2] > 10 && shapesRun[3] > 10);
}
#endif

// A line of sites and values read as the unit reads an interpolated axis:
// between sites linearly, held at the ends.
double readLine(const QList<double> &sites, const QList<double> &values, double u)
{
    if (u <= sites.first())
        return values.first();
    if (u >= sites.last())
        return values.last();
    int i = 0;
    while (i + 2 < sites.size() && u >= sites[i + 1])
        ++i;
    const double w = (u - sites[i]) / (sites[i + 1] - sites[i]);
    return values[i] * (1.0 - w) + values[i + 1] * w;
}

LookupTable oneAxis(std::initializer_list<double> x, std::initializer_list<double> v)
{
    LookupTable t;
    t.axes = 1;
    t.outputChannel = QStringLiteral("Torque");
    t.x.channel = QStringLiteral("Throttle");
    t.x.channelType = false;
    t.x.dataType = QStringLiteral("float");
    t.x.decimalPlaces = 1;
    t.x.sites = x;
    t.values = v;
    return t;
}

TableInversion inversionOf(int axis, const QString &out = QStringLiteral("Throttle from Torque"))
{
    TableInversion h;
    h.axis = axis;
    h.inputChannel = QStringLiteral("Torque Wanted");
    h.outputChannel = out;
    return h;
}

// ----------------------------------------------------------------- invert
void testInvert()
{
    std::printf("invert: a table read the other way round\n");
    Configuration config;
    config.setCapacity(anyShapeTarget());
    addChannel(config, QStringLiteral("Throttle"), QStringLiteral("float"), 1);
    addChannel(config, QStringLiteral("Torque"), QStringLiteral("float"), 2);

    // A 1-axis table at its own values: exact, every site of it, both ways
    // round, rising or falling.
    for (bool falling : {false, true}) {
        const LookupTable fwd = falling ? oneAxis({0, 10, 20, 30}, {175, 150, 100, 0})
                                        : oneAxis({0, 10, 20, 30}, {0, 100, 150, 175});
        const InvertedTable inv = invertTable(config, fwd, inversionOf(0));
        CHECK(inv.error.isEmpty() && inv.problems.isEmpty());
        const LookupTable &t = inv.table;
        CHECK(t.axes == 1 && t.outputChannel == QStringLiteral("Throttle from Torque"));
        CHECK(t.x.channel == QStringLiteral("Torque Wanted") && !t.x.channelType
              && t.x.dataType == QStringLiteral("float") && t.x.interp);
        CHECK(sameValues(t.x.sites, {0, 100, 150, 175}));
        CHECK(sameValues(t.values, falling ? QList<double>{30, 20, 10, 0} : QList<double>{0, 10, 20, 30}));
        CHECK(t.dataType == QStringLiteral("float") && t.decimalPlaces == 2);
        // Read the one through the other: the input back, everywhere between.
        double worst = 0;
        for (double u = 0; u <= 175; u += 0.25)
            worst = qMax(worst, std::fabs(readLine(fwd.x.sites, fwd.values,
                                                   readLine(t.x.sites, t.values, u))
                                          - u));
        for (double x = 0; x <= 30; x += 0.125)
            worst = qMax(worst, std::fabs(readLine(t.x.sites, t.values,
                                                   readLine(fwd.x.sites, fwd.values, x))
                                          - x));
        CHECK(worst < 1e-9);
        // And it packs for the unit.
        CHECK(packTable(config, t).error.isEmpty());
    }

    // A flat stretch: the first site with that output, said so.
    {
        const InvertedTable inv =
            invertTable(config, oneAxis({0, 10, 20, 30}, {0, 100, 100, 150}), inversionOf(0));
        CHECK(inv.error.isEmpty());
        CHECK(sameValues(inv.table.x.sites, {0, 100, 150}) && sameValues(inv.table.values, {0, 10, 30}));
        CHECK(contains(inv.problems, QStringLiteral("the output is 100 from X 10 to 20"),
                       QStringLiteral("the inverse gives 10 there")));
    }
    // One the line starts with (a deadband): its LAST site, where the line
    // leaves it, so every output reads back exactly, rising or falling. A
    // first site there would put the inverse a stretch out all the way to the
    // next value.
    for (bool falling : {false, true}) {
        const LookupTable fwd = falling ? oneAxis({0, 10, 20, 30}, {150, 150, 100, 0})
                                        : oneAxis({0, 10, 20, 30}, {0, 0, 100, 150});
        const InvertedTable inv = invertTable(config, fwd, inversionOf(0));
        CHECK(inv.error.isEmpty() && inv.problems.size() == 1);
        CHECK(sameValues(inv.table.x.sites, {0, 100, 150})
              && sameValues(inv.table.values, falling ? QList<double>{30, 20, 10}
                                                      : QList<double>{10, 20, 30}));
        CHECK(contains(inv.problems,
                       falling ? QStringLiteral("the output is 150 from X 0 to 10")
                               : QStringLiteral("the output is 0 from X 0 to 10"),
                       QStringLiteral("the inverse gives 10 there")));
        double worst = 0;
        for (double u = 0; u <= 150; u += 0.25)
            worst = qMax(worst, std::fabs(readLine(fwd.x.sites, fwd.values,
                                                   readLine(inv.table.x.sites, inv.table.values, u))
                                          - u));
        CHECK(worst < 1e-9);
        // Evenly spaced, the same site for that output.
        TableInversion h = inversionOf(0);
        h.atValues = false;
        h.sites = 4;
        h.from = 0;
        h.to = 150;
        const InvertedTable spaced = invertTable(config, fwd, h);
        CHECK(spaced.error.isEmpty() && spaced.table.values.value(falling ? 3 : 0) == 10.0);
    }
    // A stretch over several sites is one note, naming the site the inverse
    // gives.
    {
        const InvertedTable inv = invertTable(
            config, oneAxis({0, 10, 20, 30, 40}, {0, 100, 100, 100, 150}), inversionOf(0));
        CHECK(inv.error.isEmpty() && inv.problems.size() == 1
              && contains(inv.problems, QStringLiteral("the output is 100 from X 10 to 30: the "
                                                       "inverse gives 10 there")));
        CHECK(sameValues(inv.table.values, {0, 10, 40}));
    }
    // What has no inverse.
    {
        InvertedTable inv =
            invertTable(config, oneAxis({0, 10, 20, 30}, {0, 100, 50, 150}), inversionOf(0));
        CHECK(inv.error.contains(QStringLiteral("rises and falls along X"))
              && inv.error.contains(QStringLiteral("0 at 0, 100 at 10, 50 at 20")));
        inv = invertTable(config, oneAxis({0, 10, 20}, {5, 5, 5}), inversionOf(0));
        CHECK(inv.error.contains(QStringLiteral("at every X")));
        inv = invertTable(config, oneAxis({0}, {5}), inversionOf(0));
        CHECK(inv.error.contains(QStringLiteral("one site")));
        inv = invertTable(config, oneAxis({0, 10}, {0, 5}), inversionOf(1));
        CHECK(inv.error.contains(QStringLiteral("no such axis")));
        inv = invertTable(config, oneAxis({0, 10}, {0, 5}), inversionOf(0, QString()));
        CHECK(!inv.error.isEmpty());
        inv = invertTable(config, oneAxis({0, 10, 5}, {0, 5, 7}), inversionOf(0));
        CHECK(inv.error.contains(QStringLiteral("do not ascend")));
    }

    // Evenly spaced, for a 1-axis table too when asked.
    {
        TableInversion h = inversionOf(0);
        h.atValues = false;
        h.sites = 8;
        h.from = 0;
        h.to = 175;
        const InvertedTable inv = invertTable(config, oneAxis({0, 10, 20, 30}, {0, 100, 150, 175}), h);
        CHECK(inv.error.isEmpty() && inv.table.x.sites.size() == 8 && inv.table.x.sites.last() == 175.0);
        h.to = h.from;
        CHECK(invertTable(config, oneAxis({0, 10}, {0, 5}), h).error.contains(QStringLiteral("above")));
    }
    // Past the outputs a line reaches, the end site that gives the nearest:
    // below the least output and above the most, rising or falling.
    for (bool falling : {false, true}) {
        TableInversion h = inversionOf(0);
        h.atValues = false;
        h.sites = 5; // 0, 50, 100, 150, 200
        h.from = 0;
        h.to = 200;
        const LookupTable fwd = falling ? oneAxis({0, 10, 20, 30}, {175, 150, 100, 50})
                                        : oneAxis({0, 10, 20, 30}, {50, 100, 150, 175});
        const InvertedTable inv = invertTable(config, fwd, h);
        CHECK(inv.error.isEmpty() && contains(inv.problems, QStringLiteral("holds that line's end site")));
        CHECK(inv.table.values.value(0) == (falling ? 30.0 : 0.0));
        CHECK(inv.table.values.value(4) == (falling ? 0.0 : 30.0));
    }
    // Sites a double does not add up to: each read back as itself, not an ulp
    // off (0.2 + (0.9 - 0.2) is 0.8999999999999999).
    {
        const InvertedTable inv = invertTable(config, oneAxis({0.2, 0.9, 1.6}, {1, 2, 4}), inversionOf(0));
        CHECK(inv.error.isEmpty() && inv.table.values == QList<double>({0.2, 0.9, 1.6}));
    }

    // A 2-axis torque map read back along Pedal: Pedal from RPM and torque.
    {
        addChannel(config, QStringLiteral("RPM"), QStringLiteral("u16"), 0);
        addChannel(config, QStringLiteral("Pedal"), QStringLiteral("u8"), 0);
        LookupTable map;
        map.axes = 2;
        map.outputChannel = QStringLiteral("Torque");
        map.x.channel = QStringLiteral("RPM");
        map.x.sites = {1000, 3000, 5000};
        map.y.channel = QStringLiteral("Pedal");
        map.y.sites = {0, 50, 100};
        map.values = {0, 0, 0, 40, 120, 150, 90, 260, 330};
        TableInversion h = inversionOf(1, QStringLiteral("Pedal from Torque"));
        h.atValues = false;
        h.sites = 12;
        h.from = 0;
        h.to = 330;
        const InvertedTable inv = invertTable(config, map, h);
        CHECK(inv.error.isEmpty());
        const LookupTable &t = inv.table;
        CHECK(t.axes == 2 && sameValues(t.x.sites, map.x.sites) && t.x.channel == map.x.channel);
        CHECK(t.y.channel == QStringLiteral("Torque Wanted") && t.y.sites.size() == 12
              && t.values.size() == 3 * 12);
        // Each RPM line read back, where its torque reaches: Pedal for torque
        // u, put through the map at that RPM, is u again.
        double worst = 0;
        for (int xi = 0; xi < 3; ++xi) {
            QList<double> line, back;
            for (int yi = 0; yi < 3; ++yi)
                line << map.values[yi * 3 + xi];
            double top = 0; // the last new site the line's torque reaches
            for (int yi = 0; yi < 12; ++yi) {
                back << t.values[yi * 3 + xi];
                if (t.y.sites[yi] <= line.last())
                    top = t.y.sites[yi];
            }
            for (double u = 0; u <= top; u += 0.5)
                worst = qMax(worst, std::fabs(readLine(map.y.sites, line,
                                                       readLine(t.y.sites, back, u))
                                              - u));
        }
        // Between the new sites the inverse is a chord of the true one: close,
        // not exact (here 1.3 Nm at RPM 1000's bend, between sites 30 apart).
        // On them, exact.
        CHECK(worst < 2.0);
        for (int xi = 0; xi < 3; ++xi)
            for (int yi = 0; yi < 12; ++yi) {
                const double u = t.y.sites[yi];
                QList<double> line;
                for (int k = 0; k < 3; ++k)
                    line << map.values[k * 3 + xi];
                if (u <= line.last())
                    CHECK(std::fabs(readLine(map.y.sites, line, t.values[yi * 3 + xi]) - u) < 1e-9);
            }
        // RPM 1000 reaches only 90: past it, held at 100 % pedal, and said.
        CHECK(contains(inv.problems, QStringLiteral("holds that line's end site"),
                       QStringLiteral("RPM 1000: its output reaches only 0 to 90")));
        CHECK(t.values[11 * 3 + 0] == 100.0);
        CHECK(packTable(config, t).error.isEmpty());
        // Read back along RPM instead, the line at Pedal 0 is flat: no inverse.
        TableInversion byRpm = h;
        byRpm.axis = 0;
        CHECK(invertTable(config, map, byRpm).error.contains(QStringLiteral("at every X at Pedal 0")));
    }

    // A deadband on every line: one note, the first said and the rest counted,
    // and torque 0 reads back on each as where the line leaves it.
    {
        LookupTable map;
        map.axes = 2;
        map.outputChannel = QStringLiteral("Torque");
        map.x.channel = QStringLiteral("RPM");
        map.x.sites = {1000, 3000, 5000};
        map.y.channel = QStringLiteral("Pedal");
        map.y.sites = {0, 10, 50, 100};
        map.values = {0, 0, 0, 0, 0, 0, 40, 120, 150, 90, 260, 330};
        TableInversion h = inversionOf(1, QStringLiteral("Pedal from Torque"));
        h.atValues = false;
        h.sites = 12;
        h.from = 0;
        h.to = 330;
        const InvertedTable inv = invertTable(config, map, h);
        CHECK(inv.error.isEmpty());
        CHECK(contains(inv.problems, QStringLiteral("the output is 0 from Y 0 to 10 at RPM 1000: the "
                                                    "inverse gives 10 there (and 2 more flat "
                                                    "stretches)")));
        CHECK(inv.table.values.value(0) == 10.0 && inv.table.values.value(1) == 10.0
              && inv.table.values.value(2) == 10.0);
    }

    // A 3-axis table read back along X, a Z axis held: kept as it was.
    {
        LookupTable spark;
        spark.axes = 3;
        spark.outputChannel = QStringLiteral("Torque");
        spark.x.channel = QStringLiteral("Throttle");
        spark.x.sites = {0, 50, 100};
        spark.y.channel = QStringLiteral("RPM");
        spark.y.sites = {1000, 4000};
        spark.z.channel = QStringLiteral("Pedal");
        spark.z.sites = {1, 3};
        spark.z.interp = false;
        spark.values = {0, 60, 100, 0, 80, 140, 0, 50, 90, 0, 70, 130};
        TableInversion h = inversionOf(0);
        h.atValues = false;
        h.sites = 5;
        h.from = 0;
        h.to = 140;
        const InvertedTable inv = invertTable(config, spark, h);
        CHECK(inv.error.isEmpty());
        CHECK(inv.table.axes == 3 && inv.table.x.sites.size() == 5 && !inv.table.z.interp
              && sameValues(inv.table.z.sites, {1, 3}) && inv.table.values.size() == 5 * 2 * 2);
        // At RPM 4000, Pedal 1: torque 70 is halfway from 0 to 50 throttle... of
        // 0 -> 80: 70 / 80 of the way, 43.75.
        CHECK(std::fabs(inv.table.values[(0 * 2 + 1) * 5 + 2] - 43.75) < 1e-9);
    }
    // The range a table's values span, for the dialog's defaults.
    double lo = 0, hi = 0;
    CHECK(tableValueRange(oneAxis({0, 1, 2}, {5, -3, 9}), &lo, &hi) && lo == -3 && hi == 9);
    CHECK(!tableValueRange(LookupTable(), &lo, &hi));
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    testTypes();
    testDefault();
    testJson();
    testMigration();
    testPacking();
    testOutputType();
    testMapper();
    testChecks();
    testInvert();
#ifdef CT_HAS_V2_ORACLE
    testTheUnit();
#else
    std::printf("test_lookup_tables: no CAN Triple 2.0 engine in this build; its check skipped\n");
#endif
    if (fails == 0) {
        std::printf("test_lookup_tables: all checks passed (%d)\n", checks);
        return 0;
    }
    std::printf("test_lookup_tables: %d of %d checks FAILED\n", fails, checks);
    return 1;
}
