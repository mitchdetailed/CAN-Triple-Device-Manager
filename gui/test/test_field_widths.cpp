// Every number field and list box shows each value it can hold whole, and no
// number field has up/down arrows (field_widths.h; Mitch 2026-11-05 and
// 2026-11-06).
//
// The rule is an application event filter, so it is installed here exactly as
// main() installs it, and the fields are the kinds the editors use: plain Qt
// boxes, the trimmed decimal box, the hex box, special value text longer than
// the numbers, a one-digit range, a range that grows after the dialog shows,
// a minimum of the dialog's own; list boxes with short items (bit rates), with
// items added after they are shown, an editable one, one its policy squeezes
// to three characters, one given a fixed width too narrow for its items; and a
// spin box and a list box in table cells, which are their column's business.
//
// It all runs twice: in Fusion (the four colour themes) and in the Windows 11
// style (Windows Default on Windows 11), whose line edits keep 8 px clear at
// each end that no size hint allows for — and once more across a switch from
// one to the other with the dialog open, as Tools > Theme does.
//
// "Shows whole" is read off the pixels Qt draws, not the rule's own sums:
//  - a line edit (a spin box's, an editable list box's) scrolls a text it
//    cannot show whole to keep its cursor in view, so the field is grabbed
//    with the cursor at the start of the text and at its end: the same pixels
//    both ways means nothing was scrolled out of sight;
//  - a closed list box clips its label at its edit field, so the ink the last
//    character adds (the item drawn with it and without it) must be the same
//    at the field's laid-out width as at a width far wider than it needs.
// Offscreen fonts draw boxes rather than letters; a box is ink all the same.
#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLineEdit>
#include <QPushButton>
#include <QSignalBlocker>
#include <QStyle>
#include <QStyleFactory>
#include <QTableWidget>
#include <QVBoxLayout>
#include <climits>
#include <cmath>
#include <cstdio>

#include "../src/ui/field_widths.h"
#include "../src/ui/hex_input.h"
#include "../src/ui/input_audit.h"
#include "../src/ui/trimmed_spin_box.h"

using namespace ct;

static int fails = 0;
static QString where; // the style being run, for the failure lines
#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::printf("FAIL %s:%d [%s] %s\n", __FILE__, __LINE__, qPrintable(where), #cond); \
            ++fails;                                                                 \
        }                                                                            \
    } while (0)

namespace {

void settle()
{
    for (int i = 0; i < 3; ++i)
        QApplication::processEvents();
}

QImage shot(QWidget *w)
{
    return w->grab().toImage();
}

int differingPixels(const QImage &a, const QImage &b)
{
    if (a.size() != b.size())
        return -1;
    int n = 0;
    for (int y = 0; y < a.height(); ++y)
        for (int x = 0; x < a.width(); ++x)
            n += a.pixel(x, y) != b.pixel(x, y);
    return n;
}

// Whether a line edit shows its whole text as laid out now: the same pixels
// with the cursor at the start and at the end. Its signals are held so a spin
// box does not move the cursor off its suffix.
bool lineShowsWhole(QLineEdit *edit)
{
    const QSignalBlocker block(edit);
    const int was = edit->cursorPosition();
    edit->setCursorPosition(0);
    const QImage start = shot(edit);
    edit->setCursorPosition(int(edit->text().size()));
    const QImage end = shot(edit);
    edit->setCursorPosition(was);
    return start == end;
}

// Whether `spin` shows `value` whole.
bool spinShowsWhole(QAbstractSpinBox *spin, double value)
{
    const QSignalBlocker block(spin);
    bool whole = false;
    if (auto *s = qobject_cast<QSpinBox *>(spin)) {
        const int old = s->value();
        s->setValue(int(value));
        whole = lineShowsWhole(spin->findChild<QLineEdit *>());
        s->setValue(old);
    } else if (auto *d = qobject_cast<QDoubleSpinBox *>(spin)) {
        const double old = d->value();
        d->setValue(value);
        whole = lineShowsWhole(spin->findChild<QLineEdit *>());
        d->setValue(old);
    }
    if (!whole)
        std::printf("  not whole: spin box '%s' at %g\n", qPrintable(spin->objectName()), value);
    return whole;
}

// Its minimum, its maximum and, for a decimal box, ±0.99… with every decimal
// place.
bool spinShowsAll(QAbstractSpinBox *spin)
{
    bool all = true;
    if (auto *s = qobject_cast<QSpinBox *>(spin)) {
        all &= spinShowsWhole(spin, s->minimum());
        all &= spinShowsWhole(spin, s->maximum());
    } else if (auto *d = qobject_cast<QDoubleSpinBox *>(spin)) {
        all &= spinShowsWhole(spin, d->minimum());
        all &= spinShowsWhole(spin, d->maximum());
        const double nines = 1.0 - std::pow(10.0, -d->decimals());
        all &= spinShowsWhole(spin, d->minimum() < 0 ? -nines : nines);
    }
    return all;
}

// The ink the last character of item `index` adds to the closed box at its
// present width.
int lastCharacterInk(QComboBox *combo, int index)
{
    const QSignalBlocker block(combo);
    const QString text = combo->itemText(index);
    combo->setCurrentIndex(index);
    const QImage with = shot(combo);
    combo->setItemText(index, text.chopped(1));
    const QImage without = shot(combo);
    combo->setItemText(index, text);
    return differingPixels(with, without);
}

// Whether every item of a list box shows whole: an editable one through its
// line edit, a closed one by its last character's ink.
bool comboShowsAll(QComboBox *combo)
{
    bool all = true;
    const int was = combo->currentIndex();
    for (int i = 0; i < combo->count(); ++i) {
        bool whole;
        if (combo->isEditable()) {
            const QSignalBlocker block(combo);
            combo->setEditText(combo->itemText(i));
            whole = lineShowsWhole(combo->lineEdit());
        } else {
            const QSize laidOut = combo->size();
            const int there = lastCharacterInk(combo, i);
            const int maximum = combo->maximumWidth(); // a fixed width would stop the wide look
            combo->setMaximumWidth(QWIDGETSIZE_MAX);
            combo->resize(laidOut.width() + 400, laidOut.height());
            const int wide = lastCharacterInk(combo, i);
            combo->setMaximumWidth(maximum);
            combo->resize(laidOut);
            whole = wide > 0 && there == wide;
        }
        if (!whole)
            std::printf("  not whole: list box '%s' item '%s' at %d px\n", qPrintable(combo->objectName()),
                        qPrintable(combo->itemText(i)), combo->width());
        all &= whole;
    }
    const QSignalBlocker block(combo);
    combo->setCurrentIndex(was);
    return all;
}

bool showsAll(QWidget *field)
{
    if (auto *spin = qobject_cast<QAbstractSpinBox *>(field))
        return spinShowsAll(spin);
    if (auto *combo = qobject_cast<QComboBox *>(field))
        return comboShowsAll(combo);
    return true;
}

// Every measured row of `window` that is a fault and does not fit, by the
// --screenshots helper's own check.
int clipped(QWidget *window, const QString &name)
{
    int n = 0;
    for (const input_audit::Row &r : input_audit::measure(window, name))
        if (r.fault && r.need > r.room) {
            std::printf("  audit clip: %s %s '%s' need %d room %d\n", qPrintable(r.field),
                        qPrintable(r.level), qPrintable(r.sample), r.need, r.room);
            ++n;
        }
    return n;
}

template <typename T>
T *named(T *widget, const char *name)
{
    widget->setObjectName(QLatin1String(name));
    return widget;
}

QComboBox *listBox(const char *name, const QStringList &items)
{
    auto *combo = named(new QComboBox, name);
    combo->addItems(items);
    return combo;
}

void testRule()
{
    QDialog dialog;
    auto *form = new QFormLayout(&dialog);
    // Every field at its own size hint: a form that stretched the fields to the
    // widest one would hide a field sized too small.
    form->setFieldGrowthPolicy(QFormLayout::FieldsStayAtSizeHint);

    auto *plain = named(new QSpinBox, "plain");
    plain->setRange(0, 65535);
    form->addRow(QStringLiteral("Plain"), plain);
    auto *wide = named(new QSpinBox, "wide");
    wide->setRange(INT_MIN, INT_MAX);
    form->addRow(QStringLiteral("Wide"), wide);
    auto *decimal = named(new QDoubleSpinBox, "decimal");
    decimal->setRange(-1000, 1000);
    decimal->setDecimals(3);
    form->addRow(QStringLiteral("Decimal"), decimal);
    auto *factor = named(new TrimmedDoubleSpinBox, "factor");
    factor->setRange(-1e6, 1e6);
    factor->setDecimals(8);
    factor->setValue(0.00390625);
    form->addRow(QStringLiteral("Factor"), factor);
    auto *hex = named(new HexSpinBox, "hex");
    hex->setRange(0, 0x7FF);
    form->addRow(QStringLiteral("Identifier"), hex);
    // Qt's hint measures special value text bare, without the line edit's
    // margins: longer than its numbers, it was what clipped.
    auto *words = named(new QDoubleSpinBox, "words");
    words->setRange(0, 65.5);
    words->setDecimals(1);
    words->setSuffix(QStringLiteral(" s"));
    words->setSpecialValueText(QStringLiteral("Not watched at all"));
    words->setValue(12.5); // showing a number: the special text must be fitted for itself
    form->addRow(QStringLiteral("Sleep"), words);
    auto *digit = named(new QSpinBox, "digit");
    digit->setRange(0, 7);
    form->addRow(QStringLiteral("Bit"), digit);
    auto *grows = named(new QSpinBox, "grows");
    grows->setRange(0, 9);
    form->addRow(QStringLiteral("Grows"), grows);
    auto *own = named(new QSpinBox, "own");
    own->setRange(0, 9);
    own->setMinimumWidth(300);
    form->addRow(QStringLiteral("Own minimum"), own);

    auto *rate = listBox("rate", {QStringLiteral("125k"), QStringLiteral("250k"), QStringLiteral("500k"),
                                  QStringLiteral("1M"), QStringLiteral("83.3k")});
    rate->setCurrentIndex(3);
    form->addRow(QStringLiteral("Rate"), rate);
    auto *late = listBox("late", {});
    form->addRow(QStringLiteral("Late items"), late);
    auto *editable = listBox("editable", {QStringLiteral("Engine RPM"),
                                          QStringLiteral("Engine Temperature Sensor 2")});
    editable->setEditable(true);
    form->addRow(QStringLiteral("Editable"), editable);
    auto *squeezed = listBox("squeezed", {QStringLiteral("Off (classic)"),
                                          QStringLiteral("On (FD, 2 Mbit/s data)")});
    squeezed->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    squeezed->setMinimumContentsLength(3);
    form->addRow(QStringLiteral("Squeezed"), squeezed);
    auto *fixed = listBox("fixed", {QStringLiteral("CRC"), QStringLiteral("Sum"),
                                    QStringLiteral("XOR checksum")});
    fixed->setFixedWidth(30);
    form->addRow(QStringLiteral("Fixed"), fixed);
    auto *ownList = listBox("ownList", {QStringLiteral("A"), QStringLiteral("B")});
    ownList->setMinimumWidth(320);
    form->addRow(QStringLiteral("Own list minimum"), ownList);

    auto *table = new QTableWidget(1, 2);
    auto *cellSpin = new QSpinBox;
    cellSpin->setRange(0, 9);
    table->setCellWidget(0, 0, cellSpin);
    auto *cellList = listBox("cell", {QStringLiteral("Cell")});
    table->setCellWidget(0, 1, cellList);
    form->addRow(table);
    auto *ok = new QPushButton(QStringLiteral("OK"));
    form->addRow(ok);

    // Before the first show nothing has been polished yet; showing does it.
    dialog.show();
    settle();
    ok->setFocus(); // no field draws a cursor into its grabs
    settle();

    for (QAbstractSpinBox *spin : dialog.findChildren<QAbstractSpinBox *>())
        CHECK(spin->buttonSymbols() == QAbstractSpinBox::NoButtons);

    // The one-digit box is four digits wide, room and all.
    CHECK(digit->minimumWidth() == FieldWidths::floorWidth(digit));
    CHECK(input_audit::textRoom(digit->findChild<QLineEdit *>())
          >= field_room::textWidth(digit->font(), QStringLiteral("0000")));
    CHECK(plain->minimumWidth() >= plain->sizeHint().width());
    // A minimum the dialog set is kept; a fixed width too narrow is widened.
    CHECK(own->minimumWidth() == 300);
    CHECK(ownList->minimumWidth() == 320);
    CHECK(fixed->width() > 30 && fixed->maximumWidth() >= fixed->minimumWidth());
    // A table cell is the column's to size, not the rule's.
    CHECK(cellSpin->minimumWidth() == 0);
    CHECK(cellList->minimumWidth() == 0);

    // Every field shows every value whole.
    for (QWidget *field : {static_cast<QWidget *>(plain), static_cast<QWidget *>(wide),
                           static_cast<QWidget *>(decimal), static_cast<QWidget *>(factor),
                           static_cast<QWidget *>(hex), static_cast<QWidget *>(words),
                           static_cast<QWidget *>(digit), static_cast<QWidget *>(rate),
                           static_cast<QWidget *>(editable), static_cast<QWidget *>(squeezed),
                           static_cast<QWidget *>(fixed)})
        CHECK(showsAll(field));
    CHECK(clipped(&dialog, QStringLiteral("rule")) == 0);
    // A closed list box keeps its longest item two spaces clear of its arrow.
    CHECK(field_room::comboBox(rate, rate->width())
          >= field_room::textWidth(rate->font(), QStringLiteral("83.3k"))
                 + field_room::textWidth(rate->font(), QStringLiteral("  ")));

    // A range that grows after the first show widens the box with it.
    grows->setRange(0, 999999);
    settle();
    CHECK(showsAll(grows));
    // Items that arrive after the first show widen the list box with them.
    late->addItems({QStringLiteral("Short"), QStringLiteral("An item much longer than the box was")});
    settle();
    CHECK(showsAll(late));
    // And a text changed in place.
    rate->setItemText(0, QStringLiteral("125 kbit/s"));
    settle();
    CHECK(showsAll(rate));
    CHECK(clipped(&dialog, QStringLiteral("grown")) == 0);

    // A minimum the dialog sets later is kept as well.
    own->setMinimumWidth(320);
    grows->setRange(0, 9999999);
    settle();
    CHECK(own->minimumWidth() == 320);

    // A field added to a dialog already on screen gets the same rule.
    auto *lateSpin = named(new QSpinBox, "lateSpin");
    lateSpin->setRange(0, 255);
    form->addRow(QStringLiteral("Late"), lateSpin);
    auto *lateList = listBox("lateList", {QStringLiteral("Byte 0"), QStringLiteral("Byte 63")});
    form->addRow(QStringLiteral("Late list"), lateList);
    settle();
    ok->setFocus();
    settle();
    CHECK(lateSpin->buttonSymbols() == QAbstractSpinBox::NoButtons);
    CHECK(lateSpin->minimumWidth() >= FieldWidths::floorWidth(lateSpin));
    CHECK(showsAll(lateSpin));
    CHECK(showsAll(lateList));
}

// A window made narrower than its row must not squeeze a field below what it
// needs: Qt's layouts would, down to the minimum width, once one is set at all.
void testNoSqueeze()
{
    QWidget window;
    auto *row = new QHBoxLayout(&window);
    auto *name = new QLineEdit(QStringLiteral("a channel with a long name"));
    row->addWidget(name);
    auto *value = named(new TrimmedDoubleSpinBox, "value");
    value->setRange(-1e9, 1e9);
    value->setDecimals(1);
    row->addWidget(value);
    auto *mode = listBox("mode", {QStringLiteral("Off"), QStringLiteral("CAN FD")});
    row->addWidget(mode);
    auto *button = new QPushButton(QStringLiteral("Go"));
    row->addWidget(button);
    window.show();
    settle();
    window.resize(10, window.height());
    button->setFocus();
    settle();
    CHECK(value->width() >= value->sizeHint().width());
    CHECK(showsAll(value));
    CHECK(showsAll(mode));
    CHECK(clipped(&window, QStringLiteral("squeezed")) == 0);
}

// Tools > Theme switches the style with the dialogs open: every field is
// fitted again for the new one.
void testThemeSwitch(const QString &from, const QString &to)
{
    QApplication::setStyle(QStyleFactory::create(from));
    QDialog dialog;
    auto *form = new QFormLayout(&dialog);
    form->setFieldGrowthPolicy(QFormLayout::FieldsStayAtSizeHint);
    auto *value = named(new QDoubleSpinBox, "switchValue");
    value->setRange(-1e9, 1e9);
    value->setDecimals(2);
    form->addRow(QStringLiteral("Value"), value);
    auto *sleep = named(new QSpinBox, "switchSleep");
    sleep->setRange(0, 600);
    sleep->setSpecialValueText(QStringLiteral("Not watched"));
    form->addRow(QStringLiteral("Sleep"), sleep);
    auto *rate = listBox("switchRate", {QStringLiteral("1M"), QStringLiteral("83.3k")});
    form->addRow(QStringLiteral("Rate"), rate);
    auto *editable = listBox("switchEditable", {QStringLiteral("Engine Temperature Sensor 2")});
    editable->setEditable(true);
    form->addRow(QStringLiteral("Editable"), editable);
    auto *ok = new QPushButton(QStringLiteral("OK"));
    form->addRow(ok);
    dialog.show();
    settle();
    ok->setFocus();
    settle();
    QApplication::setStyle(QStyleFactory::create(to));
    settle();
    ok->setFocus();
    settle();
    for (QWidget *field : {static_cast<QWidget *>(value), static_cast<QWidget *>(sleep),
                           static_cast<QWidget *>(rate), static_cast<QWidget *>(editable)})
        CHECK(showsAll(field));
}

// Without the filter a box keeps Qt's arrows: the rule is the filter, nothing
// else — so main() must install it (it does, beside WheelGuard).
void testOnlyTheFilter(FieldWidths *rule)
{
    qApp->removeEventFilter(rule);
    QDialog dialog;
    auto *layout = new QVBoxLayout(&dialog);
    auto *spin = new QSpinBox;
    layout->addWidget(spin);
    dialog.show();
    QApplication::processEvents();
    CHECK(spin->buttonSymbols() == QAbstractSpinBox::UpDownArrows);
    qApp->installEventFilter(rule);
}

} // namespace

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    auto *rule = new FieldWidths(&app);
    app.installEventFilter(rule);

    QStringList styles{QStringLiteral("fusion")};
    if (QStyleFactory::keys().contains(QStringLiteral("windows11"), Qt::CaseInsensitive))
        styles << QStringLiteral("windows11");
#ifdef Q_OS_WIN
    // The style Windows Default draws with on Windows 11 must be tested, not
    // skipped: it is the one that clipped.
    CHECK(styles.size() == 2);
#endif
    for (const QString &style : styles) {
        where = style;
        QApplication::setStyle(QStyleFactory::create(style));
        testRule();
        testNoSqueeze();
    }
    if (styles.size() == 2) {
        where = QStringLiteral("fusion to windows11");
        testThemeSwitch(styles[0], styles[1]);
        where = QStringLiteral("windows11 to fusion");
        testThemeSwitch(styles[1], styles[0]);
    }
    where = QStringLiteral("filter");
    testOnlyTheFilter(rule);
    if (fails) {
        std::printf("%d check(s) FAILED\n", fails);
        return 1;
    }
    std::printf("test_field_widths: all checks passed (%s)\n", qPrintable(styles.join(QStringLiteral(", "))));
    return 0;
}
