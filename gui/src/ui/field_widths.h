// Application-wide rule for the input fields: a numeric field has no up/down
// arrows, and every number field and list box is wide enough to show each
// value it can hold, whole — in every theme.
//
// Mitch, 2026-11-05: "as a rule, none of the numerical input fields need an up
// or down arrow attached" and "some of the input fields are not big enough for
// the values input"; 2026-11-06: "the combo boxes need the same treatment" —
// each list box as wide as its longest item, keeping its drop-down arrow (the
// sign that it opens a list). A clipped value reads as a different value: 56
// as 5, "Not watched" as "t watched", a bit rate as nothing at all.
//
// Why a rule rather than per-field sizes: how much of a field's width its text
// gets is the style's business, and the styles disagree. The Windows 11 style
// (Windows Default on Windows 11, the theme most people run) keeps 8 px clear
// inside each end of every line edit — a spin box's and an editable list
// box's included — and no size hint allows for it, so a spin box sized by its
// hint came out 16 px short; its up/down arrows sat side by side and took up
// to 48 px more. A width worked out for one style clips in another.
//
// So the width a field needs is worked out the way Qt lays it out and draws
// it, through the style the field actually has (field_room below):
//  - a spin box: the style's edit field for the box (QAbstractSpinBox puts its
//    line edit there), then what that line edit leaves for text — the sums
//    in QLineEdit::paintEvent: the style's contents rect, less the text
//    margins, 2 px each side and a pixel for the cursor;
//  - a closed list box: the style's edit field, less the pixel each side the
//    label is drawn in from (CE_ComboBoxLabel);
//  - an editable list box: its line edit, as for a spin box.
// The field's minimum width is then the narrowest width at which its widest
// text fits. A spin box's widest text is the larger of its minimum and its
// maximum (prefix and suffix included, the number cut to 18 characters as in
// Qt's own hint — a float's ±3.4e38 means "no limit", not a value anyone
// types), its special value text, four digits (a field one digit wide reads
// as a mark, not a place to type) and, for a decimal box, "0." with every
// decimal place it takes, signed when it can go negative. A list box's is its
// longest item, its current text and its placeholder — and a closed one keeps
// two spaces clear of its arrow, which the Windows 11 style draws into the
// edit field's margin.
// The minimum is never below the size hint (spin box) or minimum size hint
// (list box) either: an explicit minimum replaces those in Qt's layouts, so
// one below them would let a tight dialog squeeze the field (seen: a factor
// box laid out 3 px short of -1000000000). A minimum the dialog set itself is
// kept as a lower bound, and a maximum below what the field needs is raised
// to it — otherwise the layout would place the field narrower than it is.
//
// It is worked out again whenever what it measures can have changed: when the
// field is shown, when its style or font changes (a theme switch), when a
// range, decimals, suffix or special text set later posts a layout request to
// its parent, and when a list box's items change — Qt's own hint follows the
// items only under AdjustToContents, so the rule watches the box's model, one
// refit per pass of the event loop however many items arrive.
//
// A field inside an item view is left alone — it is a cell editor or a cell
// widget, and the column decides its width.
//
// Spin box arrows: every QAbstractSpinBox gets NoButtons when it is polished,
// before it is first measured. The arrow keys still step a focused field; the
// wheel never does (wheel_guard.h). A box must not set its arrows back, and a
// dialog need not size any field for its values or its arrows.
//
// Installed in main() beside WheelGuard. input_audit.h (run by --screenshots)
// measures every field the dialogs show against its values.
#pragma once

#include <QAbstractItemModel>
#include <QAbstractItemView>
#include <QAbstractSpinBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QEvent>
#include <QFontMetrics>
#include <QFontMetricsF>
#include <QLineEdit>
#include <QObject>
#include <QSpinBox>
#include <QStringList>
#include <QStyle>
#include <QStyleOptionComboBox>
#include <QStyleOptionFrame>
#include <QStyleOptionSpinBox>
#include <QTimer>
#include <QToolButton>
#include <QVariant>

#include <algorithm>
#include <cmath>
#include <initializer_list>

namespace ct {

namespace field_room {

// The width `text` takes in `font`, rounded up: Qt lays text out in fractions
// of a pixel at some display scales.
inline int textWidth(const QFont &font, const QString &text)
{
    return int(std::ceil(QFontMetricsF(font).horizontalAdvance(text)));
}

// How wide a text a line edit of `size` shows without scrolling it — the sums
// of QLineEdit::paintEvent: the style's contents rect for the edit (from the
// same option QLineEdit::initStyleOption fills), less the text margins and any
// visible clear button or action, less the 2 px it keeps clear at each end and
// a pixel for the cursor.
inline int lineEdit(const QLineEdit *edit, const QSize &size)
{
    QStyleOptionFrame panel;
    panel.initFrom(edit);
    panel.rect = QRect(QPoint(0, 0), size).marginsRemoved(edit->contentsMargins());
    panel.lineWidth = edit->hasFrame()
                          ? edit->style()->pixelMetric(QStyle::PM_DefaultFrameWidth, &panel, edit)
                          : 0;
    panel.midLineWidth = 0;
    panel.state |= QStyle::State_Sunken;
    if (edit->isReadOnly())
        panel.state |= QStyle::State_ReadOnly;
    panel.features = QStyleOptionFrame::None;
    const QRect contents = edit->style()->subElementRect(QStyle::SE_LineEditContents, &panel, edit);
    const QMargins margins = edit->textMargins();
    int sideWidgets = 0;
    for (const QToolButton *button : edit->findChildren<QToolButton *>(Qt::FindDirectChildrenOnly))
        if (button->isVisibleTo(edit))
            sideWidgets += edit->style()->pixelMetric(QStyle::PM_LineEditIconMargin, nullptr, edit)
                           + edit->style()->pixelMetric(QStyle::PM_LineEditIconSize, nullptr, edit) + 6;
    return contents.width() - margins.left() - margins.right() - sideWidgets - 2 * 2 - 1;
}

// The room a spin box `width` wide gives its text.
inline int spinBox(const QAbstractSpinBox *spin, int width)
{
    QStyleOptionSpinBox opt; // as QAbstractSpinBox::initStyleOption fills it
    opt.initFrom(spin);
    opt.rect = QRect(0, 0, width, qMax(spin->height(), 1));
    opt.buttonSymbols = spin->buttonSymbols();
    opt.subControls = QStyle::SC_SpinBoxEditField;
    if (spin->style()->styleHint(QStyle::SH_SpinBox_ButtonsInsideFrame, nullptr, spin))
        opt.subControls |= QStyle::SC_SpinBoxFrame;
    if (spin->buttonSymbols() != QAbstractSpinBox::NoButtons)
        opt.subControls |= QStyle::SC_SpinBoxUp | QStyle::SC_SpinBoxDown;
    opt.frame = spin->hasFrame();
    const QRect field =
        spin->style()->subControlRect(QStyle::CC_SpinBox, &opt, QStyle::SC_SpinBoxEditField, spin);
    if (const auto *edit = spin->findChild<QLineEdit *>(Qt::FindDirectChildrenOnly))
        return lineEdit(edit, field.size());
    return field.width() - 2 * 2 - 1;
}

// The room a list box `width` wide gives its text: a closed one draws it 1 px
// in from each end of the style's edit field (a style sheet's box rule draws
// it flush, so this errs a pixel wide); an editable one has its line edit
// there, narrower by the icon's room when the item shown has one.
inline int comboBox(const QComboBox *combo, int width)
{
    QStyleOptionComboBox opt; // as QComboBox::initStyleOption fills it
    opt.initFrom(combo);
    opt.rect = QRect(0, 0, width, qMax(combo->height(), 1));
    opt.editable = combo->isEditable();
    opt.frame = combo->hasFrame();
    opt.iconSize = combo->iconSize();
    opt.subControls = QStyle::SC_All;
    const QRect field =
        combo->style()->subControlRect(QStyle::CC_ComboBox, &opt, QStyle::SC_ComboBoxEditField, combo);
    if (const QLineEdit *edit = combo->isEditable() ? combo->lineEdit() : nullptr) {
        QSize size = field.size();
        if (!combo->itemIcon(combo->currentIndex()).isNull())
            size.rwidth() -= combo->iconSize().width() + 4;
        return lineEdit(edit, size);
    }
    return field.width() - 2;
}

// The narrowest width at which `room(width)` reaches `need`. A style's edit
// field grows one for one with its box, so the overhead read off at a generous
// width gives the answer straight away; it is checked, and any shortfall
// added, in case a style rounds or scales.
template <typename Room>
int widthFor(const Room &room, int need)
{
    constexpr int generous = 1000;
    int width = qMax(0, need + generous - room(generous));
    for (int i = 0; i < 8; ++i) {
        const int shortfall = need - room(width);
        if (shortfall <= 0)
            break;
        width += shortfall;
    }
    return width;
}

// QSpinBox::textFromValue() is protected. A pointer to it formed through a
// subclass is not, and calling through it still reaches the box's own
// override (the hex boxes').
struct SpinBoxText : QSpinBox
{
    static QString of(const QSpinBox *spin, int value)
    {
        return (spin->*(&SpinBoxText::textFromValue))(value);
    }
};

} // namespace field_room

class FieldWidths : public QObject
{
public:
    using QObject::QObject;

    // ---- spin boxes ----

    // The width a box needs to show `textWidth` px of text whole.
    static int widthForText(const QAbstractSpinBox *spin, int textWidth)
    {
        return field_room::widthFor([spin](int width) { return field_room::spinBox(spin, width); },
                                    textWidth);
    }

    // The narrowest a box may be whatever its values: four digits, or for a
    // decimal box "0." and its decimal places (signed when it can go negative)
    // if that is wider.
    static int floorWidth(const QAbstractSpinBox *spin)
    {
        int width = field_room::textWidth(spin->font(), QStringLiteral("0000"));
        if (const auto *d = qobject_cast<const QDoubleSpinBox *>(spin); d && d->decimals() > 0) {
            const QString fraction = (d->minimum() < 0 ? QStringLiteral("-0.") : QStringLiteral("0."))
                                     + QString(qMin(d->decimals(), 10), QLatin1Char('0'));
            width = qMax(width, field_room::textWidth(spin->font(), fraction));
        }
        return widthForText(spin, width);
    }

    // Every text the box has to show whole: what it shows now, its minimum and
    // its maximum as it shows them (the number cut to 18 characters, as Qt's
    // own size hint cuts it), and its special value text.
    static QStringList spinTexts(const QAbstractSpinBox *spin)
    {
        QStringList texts{spin->text(), spin->specialValueText()};
        const auto shown = [](const QString &prefix, QString number, const QString &suffix) {
            number.truncate(18);
            return prefix + number + suffix;
        };
        if (const auto *s = qobject_cast<const QSpinBox *>(spin)) {
            for (const int v : {s->minimum(), s->maximum()})
                texts << shown(s->prefix(), field_room::SpinBoxText::of(s, v), s->suffix());
        } else if (const auto *d = qobject_cast<const QDoubleSpinBox *>(spin)) {
            for (const double v : {d->minimum(), d->maximum()})
                texts << shown(d->prefix(), d->textFromValue(v), d->suffix());
        }
        return texts;
    }

    static int spinNeeded(const QAbstractSpinBox *spin)
    {
        int text = 0;
        for (const QString &t : spinTexts(spin))
            text = qMax(text, field_room::textWidth(spin->font(), t));
        return std::max({floorWidth(spin), spin->sizeHint().width(), widthForText(spin, text)});
    }

    // ---- list boxes ----

    // The widest text the box has to show whole: every item (with its icon,
    // when closed), what it shows now and its placeholder.
    static int comboText(const QComboBox *combo)
    {
        const QLineEdit *edit = combo->isEditable() ? combo->lineEdit() : nullptr;
        const QFont font = edit ? edit->font() : combo->font();
        int text = qMax(field_room::textWidth(font, combo->currentText()),
                        field_room::textWidth(font, combo->placeholderText()));
        if (edit)
            text = qMax(text, field_room::textWidth(font, edit->placeholderText()));
        const int icon = combo->iconSize().width() + 4;
        for (int i = 0; i < combo->count(); ++i)
            text = qMax(text, field_room::textWidth(font, combo->itemText(i))
                                  + (!edit && !combo->itemIcon(i).isNull() ? icon : 0));
        return text;
    }

    // A closed box keeps its longest item two spaces clear of the arrow: the
    // Windows 11 style draws its arrow 4 px into the edit field's margin, so an
    // item that only just fits ran into it ("Off (classic)⌄").
    static int arrowGap(const QComboBox *combo)
    {
        return combo->isEditable() ? 0 : field_room::textWidth(combo->font(), QStringLiteral("  "));
    }

    static int comboNeeded(const QComboBox *combo)
    {
        const int width = field_room::widthFor(
            [combo](int w) { return field_room::comboBox(combo, w); }, comboText(combo) + arrowGap(combo));
        return qMax(width, combo->minimumSizeHint().width());
    }

    // ---- both ----

    static bool isField(const QObject *o)
    {
        return qobject_cast<const QAbstractSpinBox *>(o) || qobject_cast<const QComboBox *>(o);
    }

    static bool inItemView(const QWidget *w)
    {
        const QWidget *parent = w->parentWidget();
        const auto *view = parent ? qobject_cast<const QAbstractItemView *>(parent->parentWidget())
                                  : nullptr;
        return view && view->viewport() == parent;
    }

    static int neededWidth(const QWidget *field)
    {
        if (const auto *spin = qobject_cast<const QAbstractSpinBox *>(field))
            return spinNeeded(spin);
        if (const auto *combo = qobject_cast<const QComboBox *>(field))
            return comboNeeded(combo);
        return 0;
    }

    // Set the field's minimum width to what it needs. A minimum the dialog set
    // (one this did not set) is remembered and kept as a lower bound; a
    // maximum below the need is raised to it.
    static void fit(QWidget *field)
    {
        if (inItemView(field))
            return;
        const QVariant applied = field->property("ctFitWidth");
        int own = field->property("ctOwnMinWidth").toInt();
        if (!applied.isValid() || field->minimumWidth() != applied.toInt())
            own = field->minimumWidth(); // first fit, or the dialog set one since
        const int want = qMax(own, neededWidth(field));
        field->setProperty("ctOwnMinWidth", own);
        field->setProperty("ctFitWidth", want);
        if (field->maximumWidth() < want)
            field->setMaximumWidth(want);
        if (field->minimumWidth() != want)
            field->setMinimumWidth(want);
    }

    // Refit a list box when its items change, once per pass of the event loop.
    static void watchItems(QComboBox *combo)
    {
        QAbstractItemModel *model = combo->model();
        if (!model || combo->property("ctFitModel").value<QObject *>() == model)
            return;
        combo->setProperty("ctFitModel", QVariant::fromValue<QObject *>(model));
        const auto refit = [combo, model]() {
            if (combo->model() != model || combo->property("ctFitPending").toBool())
                return;
            combo->setProperty("ctFitPending", true);
            QTimer::singleShot(0, combo, [combo]() {
                combo->setProperty("ctFitPending", false);
                if (combo->testAttribute(Qt::WA_WState_Polished))
                    fit(combo);
            });
        };
        connect(model, &QAbstractItemModel::rowsInserted, combo, refit);
        connect(model, &QAbstractItemModel::rowsRemoved, combo, refit);
        connect(model, &QAbstractItemModel::dataChanged, combo, refit);
        connect(model, &QAbstractItemModel::modelReset, combo, refit);
        connect(model, &QAbstractItemModel::layoutChanged, combo, refit);
        // A later model at the same address must be watched afresh.
        connect(model, &QObject::destroyed, combo,
                [combo]() { combo->setProperty("ctFitModel", QVariant()); });
    }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        switch (event->type()) {
        case QEvent::Polish:
            if (auto *spin = qobject_cast<QAbstractSpinBox *>(watched)) {
                if (spin->buttonSymbols() != QAbstractSpinBox::NoButtons)
                    spin->setButtonSymbols(QAbstractSpinBox::NoButtons);
                fit(spin);
            } else if (auto *combo = qobject_cast<QComboBox *>(watched)) {
                watchItems(combo);
                fit(combo);
            }
            break;
        case QEvent::Show:
        case QEvent::StyleChange:
        case QEvent::FontChange:
            // Again once the field has finished polishing and is on screen
            // (its style's own polish can change what it measures), and after
            // a theme or font change.
            if (isField(watched) && static_cast<QWidget *>(watched)->testAttribute(Qt::WA_WState_Polished)) {
                if (auto *combo = qobject_cast<QComboBox *>(watched))
                    watchItems(combo); // the model may have been replaced
                fit(static_cast<QWidget *>(watched));
            }
            break;
        case QEvent::LayoutRequest:
            // A child's size hint may have changed (a range, decimals, suffix
            // or special text set after the first show): fit its fields again.
            for (QObject *child : watched->children())
                if (isField(child) && static_cast<QWidget *>(child)->testAttribute(Qt::WA_WState_Polished))
                    fit(static_cast<QWidget *>(child));
            break;
        default:
            break;
        }
        return QObject::eventFilter(watched, event);
    }
};

} // namespace ct
