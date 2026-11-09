// Dev check run by --screenshots: is every input field wide enough for the
// values it holds?
//
// Mitch, 2026-11-05: "some of the input fields are not big enough for the
// values input". A clipped number reads as a different number (56 as 5),
// nothing errors, and the offscreen tests cannot see it (they have no fonts).
// So the screenshot helper, which shows the dialogs with real fonts, also
// measures every field it shows: the widest text the field can hold against
// the room its edit area actually has, as laid out — so a table column, a
// grid or a fixed width that squeezes a field shows up the same as a bad size
// hint. One line per field goes to <dir>/input_audit.tsv; CLIP is a field to
// fix, wide is information.
//
// "The widest text":
//  - a spin box: the text it shows at its minimum and its maximum (prefix,
//    suffix and special value text included) and its current value — level
//    "range"; a decimal box also a value that uses every decimal place,
//    ±(1 - 10^-decimals) — level "decimals", the shape a small factor takes;
//    and the longest value it can hold at all — level "full", reported as
//    information only: a ±1e9 range with 6 decimals is wider than anything
//    anyone types;
//  - a line edit with a validator: its text, its placeholder and the ends of
//    an int or double validator ("range"); a free-text one only its
//    placeholder, as information;
//  - a combo box: the item it shows ("range") and every other item ("item"):
//    each list box is as wide as its longest item (Mitch 2026-11-06).
// "The room": what the field's style actually leaves its text, worked out by
// field_widths.h's field_room sums — QLineEdit::paintEvent's for a line edit,
// a spin box's or an editable list box's (the Windows 11 style keeps 8 px clear
// at each end of every one), the edit field less a pixel each end for a closed
// list box. They are the sums the rule sizes fields by; whether the sums match
// what Qt draws is test_field_widths' business, which compares pixels.
// Every tab page of the window is measured, not just the current one.
#pragma once

#include <QAbstractItemView>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QDoubleValidator>
#include <QFile>
#include <QGroupBox>
#include <QIntValidator>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QRegularExpressionValidator>
#include <QSet>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStackedWidget>
#include <QStyle>
#include <QStyleOptionComboBox>
#include <QTabWidget>
#include <QTextStream>

#include <climits>
#include <cmath>
#include <functional>

#include "field_widths.h"

namespace ct::input_audit {

struct Row {
    QString window;
    QString field;
    QString kind;  // spin, line, combo
    QString level; // range, decimals, full, text, item
    QString sample;
    int need = 0;
    int room = 0;
    bool fault = true; // false: reported as information
    // Why it is that wide: the widget as laid out, its size hint, its
    // minimum width and its horizontal size policy.
    QString geometry;
};

inline QString geometryOf(const QWidget *w)
{
    QString policy;
    switch (w->sizePolicy().horizontalPolicy()) {
    case QSizePolicy::Fixed: policy = QStringLiteral("Fixed"); break;
    case QSizePolicy::Minimum: policy = QStringLiteral("Minimum"); break;
    case QSizePolicy::Maximum: policy = QStringLiteral("Maximum"); break;
    case QSizePolicy::Preferred: policy = QStringLiteral("Preferred"); break;
    case QSizePolicy::MinimumExpanding: policy = QStringLiteral("MinimumExpanding"); break;
    case QSizePolicy::Expanding: policy = QStringLiteral("Expanding"); break;
    case QSizePolicy::Ignored: policy = QStringLiteral("Ignored"); break;
    }
    return QStringLiteral("w %1 hint %2 min %3 %4")
        .arg(w->width())
        .arg(w->sizeHint().width())
        .arg(w->minimumWidth())
        .arg(policy);
}

inline QString clean(QString s)
{
    s.remove(QLatin1Char('&'));
    s.replace(QLatin1Char('\n'), QLatin1Char(' '));
    s = s.trimmed();
    if (s.endsWith(QLatin1Char(':')))
        s.chop(1);
    return s.size() > 48 ? s.left(45) + QStringLiteral("...") : s;
}

// How wide a text a line edit shows, as laid out now, without scrolling it.
inline int textRoom(const QLineEdit *edit)
{
    return field_room::lineEdit(edit, edit->size());
}

// Where a field is, in words: its tab and group, then its label — a buddy, else
// the nearest label to its left on the same row — or the column it sits in when
// it is a table cell, else its object name.
inline QString describe(QWidget *w, QWidget *root)
{
    QStringList where;
    for (QWidget *p = w; p && p != root; p = p->parentWidget()) {
        QWidget *parent = p->parentWidget();
        if (auto *group = qobject_cast<QGroupBox *>(parent); group && !group->title().isEmpty())
            where.prepend(clean(group->title()));
        if (auto *stack = qobject_cast<QStackedWidget *>(parent))
            if (auto *tabs = qobject_cast<QTabWidget *>(stack->parentWidget()))
                if (const int i = tabs->indexOf(p); i >= 0)
                    where.prepend(QStringLiteral("[%1]").arg(clean(tabs->tabText(i))));
    }
    for (QWidget *p = w->parentWidget(); p && p != root; p = p->parentWidget()) {
        auto *view = qobject_cast<QAbstractItemView *>(p);
        if (!view || !view->model())
            continue;
        const QModelIndex index =
            view->indexAt(w->mapTo(view->viewport(), w->rect().center()));
        if (index.isValid()) {
            where << QStringLiteral("%1 row %2")
                         .arg(clean(view->model()
                                        ->headerData(index.column(), Qt::Horizontal)
                                        .toString()))
                         .arg(index.row() + 1);
            return where.join(QStringLiteral(" > "));
        }
    }
    QString label;
    int best = INT_MAX;
    const QRect wr(w->mapTo(root, QPoint(0, 0)), w->size());
    for (QLabel *l : root->findChildren<QLabel *>()) {
        if (!l->isVisibleTo(root) || l->text().isEmpty() || l->window() != root)
            continue;
        if (l->buddy() == w) {
            label = clean(l->text());
            break;
        }
        const QRect lr(l->mapTo(root, QPoint(0, 0)), l->size());
        if (lr.right() > wr.left() + 2 || lr.bottom() < wr.top() + 2 || lr.top() > wr.bottom() - 2)
            continue;
        if (const int gap = wr.left() - lr.right(); gap < best) {
            best = gap;
            label = clean(l->text());
        }
    }
    if (label.isEmpty())
        label = w->objectName().isEmpty() ? QStringLiteral("(%1)").arg(QLatin1String(w->metaObject()->className()))
                                          : w->objectName();
    where << label;
    return where.join(QStringLiteral(" > "));
}

// The text a spin box shows for `value`, read off the box itself so prefix,
// suffix, special value text and any textFromValue() override all count.
// Signals are blocked and the value put back: nothing outside sees it.
inline QString shownAt(QAbstractSpinBox *spin, double value)
{
    const QSignalBlocker block(spin);
    QString text;
    if (auto *s = qobject_cast<QSpinBox *>(spin)) {
        const int old = s->value();
        s->setValue(int(std::llround(qBound(double(s->minimum()), value, double(s->maximum())))));
        text = s->text();
        s->setValue(old);
    } else if (auto *d = qobject_cast<QDoubleSpinBox *>(spin)) {
        const double old = d->value();
        d->setValue(qBound(d->minimum(), value, d->maximum()));
        text = d->text();
        d->setValue(old);
    } else {
        text = spin->text();
    }
    return text;
}

inline void measureSpin(QAbstractSpinBox *spin, QList<Row> &rows, const Row &base)
{
    auto *edit = spin->findChild<QLineEdit *>();
    if (!edit)
        return;
    const QFont font = edit->font();
    const int room = textRoom(edit);
    auto add = [&](const QString &level, const QString &text, bool fault) {
        Row r = base;
        r.kind = QStringLiteral("spin");
        r.level = level;
        r.sample = text;
        r.need = field_room::textWidth(font, text);
        r.room = room;
        r.fault = fault;
        rows << r;
    };
    // A range end past ±1e12 is a "no limit" (a float channel's ±3.4e38), not a
    // value anyone types: reported, not a fault. Qt's own hint stops at 18
    // characters for the same reason.
    QStringList range{spin->text()};
    auto end = [&](double v) {
        if (std::fabs(v) < 1e12)
            range << shownAt(spin, v);
        else
            add(QStringLiteral("full"), shownAt(spin, v), false);
    };
    if (auto *s = qobject_cast<QSpinBox *>(spin)) {
        end(s->minimum());
        end(s->maximum());
    } else if (auto *d = qobject_cast<QDoubleSpinBox *>(spin)) {
        end(d->minimum());
        end(d->maximum());
        if (d->decimals() > 0) {
            const double step = std::pow(10.0, -d->decimals());
            const bool negative = d->minimum() < 0 && -d->minimum() >= d->maximum();
            const double small = (negative ? -1.0 : 1.0) * (1.0 - step);
            if (small >= d->minimum() && small <= d->maximum())
                add(QStringLiteral("decimals"), shownAt(spin, small), true);
            const double bound = negative ? d->minimum() : d->maximum();
            const double full = negative ? bound + step : bound - step;
            if (std::fabs(bound) < 1e12 && full >= d->minimum() && full <= d->maximum())
                add(QStringLiteral("full"), shownAt(spin, full), false);
        }
    }
    QString widest;
    for (const QString &t : range)
        if (field_room::textWidth(font, t) > field_room::textWidth(font, widest))
            widest = t;
    add(QStringLiteral("range"), widest, true);
}

inline void measureLine(QLineEdit *edit, QList<Row> &rows, const Row &base)
{
    const QFont font = edit->font();
    const int room = textRoom(edit);
    const QValidator *v = edit->validator();
    QStringList samples{edit->displayText(), edit->placeholderText()};
    if (auto *iv = qobject_cast<const QIntValidator *>(v)) {
        samples << QString::number(iv->bottom()) << QString::number(iv->top());
    } else if (auto *dv = qobject_cast<const QDoubleValidator *>(v)) {
        for (double x : {dv->bottom(), dv->top()})
            if (std::fabs(x) < 1e12)
                samples << QString::number(x, 'f', qBound(0, dv->decimals(), 12));
    }
    QString widest;
    for (const QString &t : samples)
        if (field_room::textWidth(font, t) > field_room::textWidth(font, widest))
            widest = t;
    if (widest.isEmpty())
        return;
    Row r = base;
    r.kind = QStringLiteral("line");
    r.level = v ? QStringLiteral("range") : QStringLiteral("text");
    r.sample = widest;
    r.need = field_room::textWidth(font, widest);
    r.room = room;
    // A free-text field scrolls by design; only a validated (number-like) one
    // has to show all of its value.
    r.fault = v != nullptr || edit->isReadOnly();
    rows << r;
}

inline void measureCombo(QComboBox *combo, QList<Row> &rows, const Row &base)
{
    const QLineEdit *edit = combo->isEditable() ? combo->lineEdit() : nullptr;
    // An editable box: its line edit as laid out; a closed one: its edit field.
    const int room = edit ? textRoom(edit) : field_room::comboBox(combo, combo->width());
    const QFont font = edit ? edit->font() : combo->font();
    auto itemWidth = [&](int i) {
        int w = field_room::textWidth(font, combo->itemText(i));
        if (!edit && !combo->itemIcon(i).isNull())
            w += combo->iconSize().width() + 4;
        return w;
    };
    if (combo->currentIndex() >= 0) {
        Row r = base;
        r.kind = QStringLiteral("combo");
        r.level = QStringLiteral("range");
        r.sample = combo->currentText();
        r.need = itemWidth(combo->currentIndex());
        r.room = room;
        rows << r;
    }
    int widest = -1;
    for (int i = 0; i < combo->count(); ++i)
        if (widest < 0 || itemWidth(i) > itemWidth(widest))
            widest = i;
    if (widest >= 0 && widest != combo->currentIndex()) {
        Row r = base;
        r.kind = QStringLiteral("combo");
        r.level = QStringLiteral("item");
        r.sample = combo->itemText(widest);
        r.need = itemWidth(widest);
        r.room = room;
        rows << r;
    }
}

// Every input of `root` that is on screen now and not yet measured.
inline void measureVisible(QWidget *root, const QString &window, QSet<QWidget *> &done, QList<Row> &rows)
{
    for (QWidget *w : root->findChildren<QWidget *>()) {
        if (done.contains(w) || !w->isVisibleTo(root) || w->window() != root)
            continue;
        QWidget *parent = w->parentWidget();
        if (qobject_cast<QAbstractSpinBox *>(parent) || qobject_cast<QComboBox *>(parent))
            continue; // the box's own editor: measured through the box
        Row base;
        base.window = window;
        base.geometry = geometryOf(w);
        if (auto *spin = qobject_cast<QAbstractSpinBox *>(w)) {
            done.insert(w);
            base.field = describe(w, root);
            measureSpin(spin, rows, base);
        } else if (auto *edit = qobject_cast<QLineEdit *>(w)) {
            done.insert(w);
            base.field = describe(w, root);
            measureLine(edit, rows, base);
        } else if (auto *combo = qobject_cast<QComboBox *>(w)) {
            done.insert(w);
            base.field = describe(w, root);
            measureCombo(combo, rows, base);
        }
    }
}

// Measure a shown window: the page each tab widget is on, then every other
// page in turn (each laid out by showing it), then the original pages back.
// `onPage`, when given, is called on each page shown (to grab it).
inline QList<Row> measure(QWidget *root, const QString &window,
                          const std::function<void(const QString &page)> &onPage = {})
{
    QList<Row> rows;
    QSet<QWidget *> done;
    QApplication::processEvents();
    measureVisible(root, window, done, rows);
    for (QTabWidget *tabs : root->findChildren<QTabWidget *>()) {
        if (!tabs->isVisibleTo(root) || tabs->window() != root)
            continue;
        const int was = tabs->currentIndex();
        for (int i = 0; i < tabs->count(); ++i) {
            if (i == was || !tabs->isTabEnabled(i))
                continue;
            tabs->setCurrentIndex(i);
            QApplication::processEvents();
            measureVisible(root, window, done, rows);
            if (onPage)
                onPage(clean(tabs->tabText(i)));
        }
        tabs->setCurrentIndex(was);
        QApplication::processEvents();
    }
    return rows;
}

// Append to <file> (a header first when it is new). Returns the CLIP count.
inline int write(const QString &file, const QList<Row> &rows)
{
    QFile f(file);
    const bool fresh = !f.exists();
    if (!f.open(QIODevice::Append | QIODevice::Text))
        return 0;
    QTextStream out(&f);
    if (fresh)
        out << "verdict\twindow\tfield\tkind\tlevel\tneed_px\troom_px\tsample\tgeometry\n";
    int clips = 0;
    for (const Row &r : rows) {
        const bool clip = r.need > r.room;
        const QString verdict = clip ? (r.fault ? QStringLiteral("CLIP") : QStringLiteral("wide"))
                                     : QStringLiteral("ok");
        if (clip && r.fault)
            ++clips;
        out << verdict << '\t' << r.window << '\t' << r.field << '\t' << r.kind << '\t' << r.level
            << '\t' << r.need << '\t' << r.room << '\t' << r.sample << '\t' << r.geometry << '\n';
    }
    return clips;
}

} // namespace ct::input_audit
