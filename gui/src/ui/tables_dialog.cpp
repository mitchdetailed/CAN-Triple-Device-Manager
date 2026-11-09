// Calculations > Tables — lookup tables of one kind, of 1 axis (X), 2 axes
// (X, Y) or 3 (X, Y, Z), of any size the target runs (lookup_table.h).
#include "tables_dialog.h"
#include "window_memory.h"
#include "name_limits.h"

#include <QAbstractButton>
#include <QButtonGroup>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QEvent>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QRadioButton>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QSet>
#include <QSpinBox>
#include <QTabWidget>
#include <QTableWidget>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>

#include "../model/channel_catalog.h"
#include "../model/lookup_table.h"
#include "../model/target_features.h"
#include "../protocol/wire_structs.h"
#include "axis_setup_dialog.h"
#include "channel_field.h"
#include "edit_channel_dialog.h"
#include "numeric_grid.h"
#include "select_channel_dialog.h"
#include "trimmed_spin_box.h"

namespace ct {

namespace {

// The data types a channel can be (mirrors Edit Custom Channel), with the most
// decimal places each offers and the range a table's output channel is made
// with.
struct DataTypeInfo {
    const char *name;
    double rawMin;
    double rawMax;
    int maxDecimals;
    bool scalesWithResolution;
};
const DataTypeInfo kDataTypes[] = {
    {"boolean", 0.0, 1.0, 0, false},
    {"u8", 0.0, 255.0, 2, true},
    {"u16", 0.0, 65535.0, 4, true},
    {"u32", 0.0, 4294967295.0, 8, true},
    {"s8", -128.0, 127.0, 2, true},
    {"s16", -32768.0, 32767.0, 4, true},
    {"s32", -2147483648.0, 2147483647.0, 8, true},
    {"float", -1e9, 1e9, 8, false},
};
const DataTypeInfo *dataTypeInfo(const QString &name)
{
    for (const DataTypeInfo &t : kDataTypes)
        if (name == QLatin1String(t.name))
            return &t;
    return nullptr;
}
void outputRange(const QString &dataType, int decimals, double *lo, double *hi, double *res)
{
    const DataTypeInfo *t = dataTypeInfo(dataType);
    const double resolution = std::pow(10.0, -decimals);
    const double scale = (t && t->scalesWithResolution) ? resolution : 1.0;
    if (res)
        *res = resolution;
    *lo = t ? t->rawMin * scale : -1e9;
    *hi = t ? t->rawMax * scale : 1e9;
}

// The catalogue channel a table's output is made as, when the catalogue has
// none by its name: of the type the table was entered in, over that type's
// range. From then on it is the catalogue's, typed in Edit Custom Channel.
Channel channelForOutput(const QString &name, const QString &dataType, int decimals)
{
    Channel c;
    c.name = name;
    c.quantity = QStringLiteral("Unitless");
    c.unit.clear();
    c.dataType = dataType;
    c.decimalPlaces = decimals;
    double lo = 0, hi = 0, res = 1.0;
    outputRange(dataType, decimals, &lo, &hi, &res);
    c.baseResolution = res;
    c.minValue = lo;
    c.maxValue = hi;
    c.category = QStringLiteral("User Channels");
    c.userDefined = true;
    return c;
}

// A number's cells: what a type holds, at its decimal places. A float's range
// is held to the editor's ±1e9.
CellSpec typeSpec(const TableNumberType &type)
{
    double lo = 0, hi = 0;
    numberTypeRange(type, &lo, &hi);
    return {qMax(lo, -1e9), qMin(hi, 1e9), type.decimalPlaces, true};
}

bool validateOutputName(QDialog *dlg, const QString &name, const QStringList &reserved,
                        const QStringList &siblingNames, const QStringList &inputs, int nameLimit)
{
    if (name.isEmpty()) {
        QMessageBox::warning(dlg, dlg->windowTitle(),
                             QObject::tr("The output channel name must not be empty."));
        return false;
    }
    if (name.toUtf8().size() > nameLimit) {
        QMessageBox::warning(dlg, dlg->windowTitle(),
                             QObject::tr("Names are limited to %1 bytes on the target unit.")
                                 .arg(nameLimit));
        return false;
    }
    for (const QString &input : inputs)
        if (!input.isEmpty() && name.compare(input, Qt::CaseInsensitive) == 0) {
            QMessageBox::warning(dlg, dlg->windowTitle(),
                                 QObject::tr("The output channel must differ from the axis inputs."));
            return false;
        }
    for (const QString &s : siblingNames)
        if (s.compare(name, Qt::CaseInsensitive) == 0) {
            QMessageBox::warning(dlg, dlg->windowTitle(),
                                 QObject::tr("A table already outputs to \"%1\".").arg(name));
            return false;
        }
    for (const QString &s : reserved)
        if (s.compare(name, Qt::CaseInsensitive) == 0) {
            QMessageBox::warning(dlg, dlg->windowTitle(),
                                 QObject::tr("A channel named \"%1\" already exists. Choose a "
                                             "different name.").arg(name));
            return false;
        }
    return true;
}

// ------------------------------------------------------------- the editor
//
// One table, of any shape: 1 axis (X), 2 axes (X, Y) or 3 (X, Y, Z), in two
// tabs (Mitch, 2026-11-02). INPUTS AND OUTPUT: each axis's channel, the type
// its sites are kept in (Default: the channel's own), how many, how it looks
// up, and its sites themselves in a row right beneath; then the output
// channel's name, whose data type and decimal places are the channel's own,
// set in Edit Custom Channel (Edit Channel…). TABLE: the table itself, its
// sites as the grid's headers, so only the output values are typed there. A
// 3-axis table is a grid at each Z site over the same X and Y sites, the Z
// sites a row beneath the grid; picking one shows its grid ("each Z element
// opening up a X and Y axis table").
//
// Each axis's row of sites holds as many as its Elements, whether the shape
// uses the axis or not, so a Y or a Z put aside by a change of shape comes back
// with it. The grid shows one Z site's values at a time; every Z site's are
// kept as text in m_pages, the one on show written back (syncPage) before
// anything reads them all: a switch of Z site, a sort, a reshape, OK.
class LookupTableEditor : public QDialog
{
public:
    // pendingOutput: the output channel as an Edit Channel… earlier in this
    // Tables dialog left it, stored only on its OK; or none. shapeRefusal(axes):
    // why this table cannot have that many axes (the target runs no such table,
    // or holds no more of them), or empty.
    LookupTableEditor(Configuration *config, const LookupTable &table,
                      const Channel &pendingOutput, const QStringList &reserved,
                      const QStringList &siblingNames, const ConfigPatch &livePatch,
                      const std::function<QString(int)> &shapeRefusal, QWidget *parent)
        : QDialog(parent), m_config(config), m_table(table), m_reserved(reserved),
          m_siblings(siblingNames), m_live(livePatch), m_outDef(pendingOutput)
    {
        setWindowTitle(tr("Lookup Table"));
        setModal(true);

        m_tabs = new QTabWidget(this);

        // ---- Inputs and Output -------------------------------------------
        // It scrolls: three axes and the output want more height than a
        // 150%-scaled 1080p desktop has, and OK must stay reachable.
        auto *inputs = new QWidget;
        auto *left = new QVBoxLayout(inputs);

        // The shape, one row: the axes it has.
        auto *shapeRow = new QHBoxLayout;
        shapeRow->addWidget(new QLabel(tr("Table:"), inputs));
        m_shapes = new QButtonGroup(this);
        const QString shapeTexts[3] = {tr("1 axis: X"), tr("2 axis: X, Y"), tr("3 axis: X, Y, Z")};
        const QString shapeTips[3] = {
            tr("One input, X: an output value at each X site."),
            tr("Two inputs, X and Y: a grid of output values, the X sites across and the Y sites "
               "down."),
            tr("Three inputs, X, Y and Z: a grid of output values at each Z site, every grid over "
               "the same X and Y sites."),
        };
        for (int a = 1; a <= 3; ++a) {
            auto *radio = new QRadioButton(shapeTexts[a - 1], inputs);
            // A shape the target refuses is greyed with the reason: a table
            // already of that shape stays so until changed, and Check Channels
            // says why it cannot go.
            const QString refusal = shapeRefusal ? shapeRefusal(a) : QString();
            radio->setEnabled(refusal.isEmpty());
            radio->setToolTip(refusal.isEmpty() ? shapeTips[a - 1] : refusal);
            m_shapes->addButton(radio, a);
            shapeRow->addWidget(radio);
        }
        shapeRow->addStretch(1);
        left->addLayout(shapeRow);
        m_shapes->button(qBound(1, table.axes, 3))->setChecked(true);

        m_x = buildAxis(inputs, 0, table.x);
        m_y = buildAxis(inputs, 1, table.y);
        m_z = buildAxis(inputs, 2, table.z);
        left->addWidget(m_x.box);
        left->addWidget(m_y.box);
        left->addWidget(m_z.box);

        // The output last: what the table produces reads as the conclusion of
        // the inputs above it. Its name here; its type is the channel's.
        auto *outBox = new QGroupBox(tr("Output Channel"), inputs);
        auto *outGrid = new QGridLayout(outBox);
        const int nameLimit = ct::channelNameLimit(m_config);
        m_outName = new QLineEdit(table.outputChannel, outBox);
        m_outName->setMaxLength(nameLimit); // what the target keeps of a name
        m_outName->setToolTip(
            tr("Up to %1 characters — the most of a channel name the target unit keeps.")
                .arg(nameLimit));
        m_outEdit = new QPushButton(tr("Edit Channel…"), outBox);
        m_outEdit->setToolTip(tr("The output channel's data type, decimal places, units and value "
                                 "names, in Edit Custom Channel. The table's values are kept in "
                                 "its type."));
        m_outInfo = new QLabel(outBox);
        m_outInfo->setWordWrap(true);
        outGrid->addWidget(new QLabel(tr("Channel Name:"), outBox), 0, 0);
        outGrid->addWidget(m_outName, 0, 1);
        outGrid->addWidget(m_outEdit, 0, 2);
        outGrid->addWidget(m_outInfo, 1, 0, 1, 3);
        outGrid->setColumnStretch(1, 1);
        left->addWidget(outBox);
        left->addStretch(1);

        auto *inputsScroll = new QScrollArea;
        inputsScroll->setWidget(inputs);
        inputsScroll->setWidgetResizable(true);
        inputsScroll->setFrameShape(QFrame::NoFrame);
        // The rows of sites own the horizontal axis: a narrow window scrolls
        // them, and the groups keep their full width.
        inputsScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        m_tabs->addTab(inputsScroll, tr("Inputs and Output"));

        // ---- Table -------------------------------------------------------
        auto *tablePage = new QWidget;
        auto *right = new QVBoxLayout(tablePage);
        m_gridNote = new QLabel(tablePage);
        m_gridNote->setWordWrap(true);
        right->addWidget(m_gridNote);
        m_grid = new QTableWidget(tablePage);
        m_grid->setObjectName(QStringLiteral("values"));
        // Fixed-width columns that scroll: a 64-site axis stretched to the
        // window would be a few pixels a column.
        m_grid->horizontalHeader()->setSectionResizeMode(QHeaderView::Fixed);
        m_grid->horizontalHeader()->setDefaultSectionSize(kColumnWidth);
        m_grid->setMinimumHeight(6 * m_grid->verticalHeader()->defaultSectionSize());
        m_grid->setItemDelegate(new GridDelegate([this](int, int) { return m_vSpec; }, m_grid));
        m_grid->installEventFilter(this); // clipboard + Delete, via m_clip
        m_clip = std::make_unique<GridClipboard>(m_grid, [this](int, int) { return m_vSpec; });
        right->addWidget(m_grid, 1);

        // The Z sites, a row beneath the grid, a Z element a column: the grid
        // above is the one at the element picked. Read only here: the sites
        // are set on the other tab.
        m_zRow = new QTableWidget(1, 0, tablePage);
        m_zRow->setObjectName(QStringLiteral("zSelector"));
        m_zRow->setEditTriggers(QAbstractItemView::NoEditTriggers);
        m_zRow->setSelectionMode(QAbstractItemView::SingleSelection);
        m_zRow->horizontalHeader()->setSectionResizeMode(QHeaderView::Fixed);
        m_zRow->horizontalHeader()->setDefaultSectionSize(kColumnWidth);
        m_zRow->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        m_zRow->installEventFilter(this); // its height, via fitStrip
        m_zRow->setToolTip(tr("The Z sites. Pick one to show its grid of values above; every grid "
                              "has the same X and Y sites."));
        right->addWidget(m_zRow);
        m_zLabel = new QLabel(tablePage);
        m_zLabel->setWordWrap(true);
        right->addWidget(m_zLabel);
        auto *help = new QLabel(tr("The sites are set on the Inputs and Output tab. Type the output "
                                   "values here, or paste a block from a spreadsheet; a cell takes "
                                   "only what the output channel's type holds."),
                                tablePage);
        help->setWordWrap(true);
        right->addWidget(help);
        // What a 1-axis table's one row of values leaves, below it all.
        right->addStretch(0);
        m_tabs->addTab(tablePage, tr("Table"));

        // ---- the table into the controls ------------------------------------
        Snapshot s;
        for (double v : table.x.sites)
            s.xs << number(v);
        for (double v : table.y.sites)
            s.ys << number(v);
        for (double v : table.z.sites)
            s.zs << number(v);
        const int nx = qMax(1, table.xCount()), ny = qMax(1, table.yCount()),
                  nz = qMax(1, table.zCount());
        for (int k = 0; k < nz; ++k) {
            Page page;
            for (int j = 0; j < ny; ++j) {
                QStringList row;
                for (int i = 0; i < nx; ++i) {
                    const int at = (k * ny + j) * nx + i;
                    row << (at < table.values.size() ? number(table.values[at]) : QString());
                }
                page << row;
            }
            s.pages << page;
        }
        for (int i = 0; i < 3; ++i)
            refreshAxis(i);
        applyLimits();
        recomputeSpecs();
        reshape(s);
        refreshOutputInfo();

        connect(m_shapes, &QButtonGroup::idToggled, this, [this](int, bool checked) {
            if (!checked)
                return;
            Snapshot s = snapshot();
            // Fewer axes keep the grid on show: the Z site picked (and its first
            // row, down to one axis).
            if (axes() < 3 && m_page > 0 && m_page < s.pages.size())
                s.pages.move(m_page, 0);
            applyLimits();
            reshape(s);
        });
        for (int i = 0; i < 3; ++i) {
            AxisUi &a = axisUi(i);
            connect(a.countSpin, &QSpinBox::valueChanged, this, [this]() { reshape(snapshot()); });
            connect(a.typeCombo, &QComboBox::currentIndexChanged, this, [this, i]() {
                refreshAxis(i);
                recomputeSpecs();
                reformat();
            });
            connect(a.decimalsSpin, &QSpinBox::valueChanged, this, [this]() {
                recomputeSpecs();
                reformat();
            });
            connect(a.editButton, &QPushButton::clicked, this, [this, i]() { openAxisSetup(i); });
            // Each axis ascending: editing a site re-sorts the axis, carrying
            // each site's values with it in every grid; a site already on the
            // axis is cleared.
            connect(a.sites, &QTableWidget::itemChanged, this, [this, i](QTableWidgetItem *item) {
                QTableWidget *sites = axisUi(i).sites;
                if (!cellBlank(sites, 0, item->column()) && duplicateSite(i, item->column())) {
                    {
                        const QSignalBlocker block(sites);
                        item->setText(QString());
                    }
                    refreshHeaders();
                    return;
                }
                sortAxis(i);
            });
        }
        connect(m_zRow, &QTableWidget::currentCellChanged, this,
                [this](int, int column) { showPage(column); });
        // The Table tab's headers are the sites as they stand when it is shown.
        connect(m_tabs, &QTabWidget::currentChanged, this, [this]() { refreshHeaders(); });
        connect(m_outName, &QLineEdit::editingFinished, this, [this]() {
            recomputeSpecs();
            refreshOutputInfo();
        });
        connect(m_outEdit, &QPushButton::clicked, this, [this]() { editOutputChannel(); });

        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
        connect(buttons, &QDialogButtonBox::accepted, this, [this]() { validateAndAccept(); });
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
        auto *outer = new QVBoxLayout(this);
        outer->addWidget(m_tabs, 1);
        outer->addWidget(buttons);

        const QScreen *scr = screen();
        const int available = scr ? scr->availableGeometry().height() : 1040;
        const int wanted = inputs->sizeHint().height() + buttons->sizeHint().height() + 90;
        resize(820, qMin(wanted, available - 80));
        rememberWindowSize(this, QStringLiteral("lookupTable"));
    }

    LookupTable result() const { return m_table; }
    // The output channel as Edit Channel… left it, for the Tables dialog to
    // store on its OK; none when Edit Channel… was not used.
    Channel pendingOutput() const { return m_outDef; }

private:
    // One axis's controls, its row of sites among them.
    struct AxisUi {
        QGroupBox *box = nullptr;
        QString baseTitle;
        QString letter; // "X", "Y", "Z"
        QLineEdit *channelEdit = nullptr;
        QComboBox *typeCombo = nullptr; // 0: Default (the channel's); then tableAxisTypes()
        QSpinBox *decimalsSpin = nullptr;
        QSpinBox *countSpin = nullptr;
        QRadioButton *interpRadio = nullptr;
        QRadioButton *discreteRadio = nullptr;
        QPushButton *editButton = nullptr;
        QTableWidget *sites = nullptr; // one row: the sites
        std::unique_ptr<GridClipboard> clip;
        CellSpec spec;
    };

    // A Z site's values, as text: a row per Y site (one without a Y axis), a
    // value per X site.
    using Page = QList<QStringList>;

    // What the editor holds, as text: what a reshape carries over.
    struct Snapshot {
        QStringList xs, ys, zs;
        QList<Page> pages; // [zi][yi][xi]
    };

    // An axis with no sites yet (a new table) starts with this many, blank.
    static constexpr int kNewSites = 8;
    static constexpr int kColumnWidth = 64;

    static QString number(double v) { return QString::number(v, 'g', 15); }

    // A one-row table's height: a header and its row, and a scroll bar under
    // them only while its cells run past its width (one not on show is taken
    // to have room). Again whenever it is shown or resized: see eventFilter.
    static void fitStrip(QTableWidget *t)
    {
        const int room =
            t->width() - t->verticalHeader()->sizeHint().width() - 2 * t->frameWidth();
        const bool scrolls = t->isVisible() && t->horizontalHeader()->length() > room;
        t->setFixedHeight(t->horizontalHeader()->sizeHint().height()
                          + t->verticalHeader()->defaultSectionSize() + 2 * t->frameWidth()
                          + (scrolls ? t->horizontalScrollBar()->sizeHint().height() : 0));
    }

    // The tables kept to one row's height: every axis's sites, the Z sites
    // beneath the grid, and the grid itself while it is one row of values.
    bool isStrip(const QObject *obj) const
    {
        return obj == m_x.sites || obj == m_y.sites || obj == m_z.sites || obj == m_zRow
               || (obj == m_grid && m_layAxes == 1);
    }

    AxisUi &axisUi(int i) { return i == 0 ? m_x : i == 1 ? m_y : m_z; }
    const AxisUi &axisUi(int i) const { return i == 0 ? m_x : i == 1 ? m_y : m_z; }

    AxisUi buildAxis(QWidget *parent, int index, const TableAxis &axis)
    {
        AxisUi a;
        a.letter = index == 0 ? QStringLiteral("X") : index == 1 ? QStringLiteral("Y")
                                                                : QStringLiteral("Z");
        a.baseTitle = tr("%1 Axis").arg(a.letter);
        a.box = new QGroupBox(a.baseTitle, parent);
        auto *grid = new QGridLayout(a.box);
        // Displays "Coolant Temp °C", remembers "Coolant Temp": read it back
        // with channelField(), never with text().
        a.channelEdit = new QLineEdit(a.box);
        a.channelEdit->setReadOnly(true);
        setChannelField(a.channelEdit, axis.channel, m_config->catalog());
        auto *pick = new QPushButton(tr("Select…"), a.box);
        a.editButton = new QPushButton(tr("Edit Axis…"), a.box);
        a.editButton->setToolTip(tr("Set this axis's sites in a window of their own: insert, "
                                    "delete, space them evenly, or generate them from a start, "
                                    "an end and a count."));
        grid->addWidget(new QLabel(tr("Input:"), a.box), 0, 0);
        grid->addWidget(a.channelEdit, 0, 1, 1, 3);
        grid->addWidget(pick, 0, 4);
        grid->addWidget(a.editButton, 0, 5);

        a.typeCombo = new QComboBox(a.box);
        a.typeCombo->addItem(tr("Default")); // its text says the channel's type (refreshAxis)
        for (const QString &t : tableAxisTypes())
            a.typeCombo->addItem(t);
        a.typeCombo->setCurrentIndex(axis.channelType
                                         ? 0
                                         : qMax(1, a.typeCombo->findText(axis.dataType)));
        a.typeCombo->setToolTip(tr("The type this axis keeps its sites in. Default is its input "
                                   "channel's own data type and decimal places, and follows the "
                                   "channel if it changes."));
        a.decimalsSpin = new QSpinBox(a.box);
        a.decimalsSpin->setRange(0, TABLE_MAX_DPS);
        a.decimalsSpin->setValue(axis.decimalPlaces);
        a.countSpin = new QSpinBox(a.box);
        a.countSpin->setRange(1, TABLE_MAX_SITES);
        a.countSpin->setValue(axis.sites.isEmpty() ? kNewSites : int(axis.sites.size()));
        a.countSpin->setAccelerated(true);
        // A one-digit hint would leave the decimals box a sliver: every box is at
        // least four digits wide, and has no arrows (field_widths.h).
        grid->addWidget(new QLabel(tr("Data Type:"), a.box), 1, 0);
        grid->addWidget(a.typeCombo, 1, 1);
        grid->addWidget(new QLabel(tr("Decimal Places:"), a.box), 1, 2);
        grid->addWidget(a.decimalsSpin, 1, 3);
        grid->addWidget(new QLabel(tr("Elements:"), a.box), 1, 4);
        grid->addWidget(a.countSpin, 1, 5);

        auto *modeRow = new QHBoxLayout;
        a.interpRadio = new QRadioButton(tr("Interpolated"), a.box);
        a.discreteRadio = new QRadioButton(tr("Discrete (centered)"), a.box);
        auto *bg = new QButtonGroup(a.box);
        bg->addButton(a.interpRadio);
        bg->addButton(a.discreteRadio);
        a.interpRadio->setChecked(axis.interp);
        a.discreteRadio->setChecked(!axis.interp);
        modeRow->addWidget(a.interpRadio);
        modeRow->addWidget(a.discreteRadio);
        modeRow->addStretch(1);
        grid->addLayout(modeRow, 2, 0, 1, 6);

        // The sites, right beneath: the axis's own row of cells.
        a.sites = new QTableWidget(1, 0, a.box);
        a.sites->setObjectName(a.letter.toLower() + QStringLiteral("Sites"));
        a.sites->horizontalHeader()->setSectionResizeMode(QHeaderView::Fixed);
        a.sites->horizontalHeader()->setDefaultSectionSize(kColumnWidth);
        a.sites->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        a.sites->setToolTip(tr("This axis's sites, ascending: type them in, paste a row from a "
                               "spreadsheet, or use Edit Axis… to generate them. A site takes "
                               "only what the axis's type holds."));
        auto *delegate = new GridDelegate([this, index](int, int) { return axisUi(index).spec; },
                                          a.sites);
        delegate->setHeaderBand([](int, int) { return true; }); // every cell a site
        a.sites->setItemDelegate(delegate);
        a.sites->installEventFilter(this); // clipboard + Delete, via a.clip; its height
        a.clip = std::make_unique<GridClipboard>(
            a.sites, [this, index](int, int) { return axisUi(index).spec; }, [this, index]() {
                sortAxis(index);
                reformat();
            });
        grid->addWidget(a.sites, 3, 0, 1, 6);
        grid->setColumnStretch(1, 1);

        connect(pick, &QPushButton::clicked, this, [this, index]() {
            QLineEdit *edit = axisUi(index).channelEdit;
            const QString picked =
                SelectChannelDialog::pickInput(m_config, channelField(edit), this, m_live);
            if (picked.isEmpty())
                return;
            setChannelField(edit, picked, m_config->catalog());
            refreshAxis(index);
            recomputeSpecs();
            reformat();
        });
        return a;
    }

    TableAxis axisFromUi(const AxisUi &a) const
    {
        TableAxis t;
        t.channel = channelField(a.channelEdit);
        t.channelType = a.typeCombo->currentIndex() == 0;
        t.dataType = t.channelType ? QStringLiteral("float") : a.typeCombo->currentText();
        t.decimalPlaces = a.decimalsSpin->value();
        t.interp = a.interpRadio->isChecked();
        return t;
    }

    // The title names the channel ("X Axis — Manifold Pressure kPa"), the
    // Default entry names the channel's type, and the decimals follow it.
    void refreshAxis(int index)
    {
        AxisUi &a = axisUi(index);
        const QString channel = channelField(a.channelEdit);
        a.box->setTitle(channel.isEmpty()
                            ? a.baseTitle
                            : QStringLiteral("%1 — %2").arg(a.baseTitle,
                                                            m_config->catalog().labelFor(channel)));
        TableNumberType own;
        const bool known = channelNumberType(*m_config, channel, &own);
        a.typeCombo->setItemText(0, known ? tr("Default (%1, %2 dp)")
                                                .arg(own.dataType)
                                                .arg(own.decimalPlaces)
                                          : tr("Default (the channel's)"));
        const bool byDefault = a.typeCombo->currentIndex() == 0;
        const QSignalBlocker block(a.decimalsSpin);
        if (byDefault) {
            // The channel's, whatever a type chosen before held.
            a.decimalsSpin->setMaximum(TABLE_MAX_DPS);
            a.decimalsSpin->setValue(known ? own.decimalPlaces : a.decimalsSpin->value());
        } else {
            const DataTypeInfo *ti = dataTypeInfo(a.typeCombo->currentText());
            a.decimalsSpin->setMaximum(qMin(TABLE_MAX_DPS, ti ? ti->maxDecimals : 8));
        }
        a.decimalsSpin->setEnabled(!byDefault);
    }

    // How many sites the target runs on an axis of this shape, and a word on
    // why when it is the 2x16's or the 8x8's; the axes this shape has.
    void applyLimits()
    {
        const DeviceCapacity &target = m_config->capacity();
        const int most = qMax(1, maxTableSites(target, axes()));
        const QString why =
            targetHas(target, TargetFeature::FlexibleTables)
                ? tr("Up to %1 sites.").arg(most)
                : tr("Up to %1 sites on this configuration's target. More: %2")
                      .arg(most)
                      .arg(targetLacksText(target, TargetFeature::FlexibleTables));
        for (int i = 0; i < 3; ++i) {
            AxisUi &a = axisUi(i);
            const QSignalBlocker block(a.countSpin);
            a.countSpin->setMaximum(most);
            a.countSpin->setToolTip(why);
        }
        m_y.box->setVisible(axes() >= 2);
        m_z.box->setVisible(axes() == 3);
    }

    int axes() const { return qBound(1, m_shapes->checkedId(), 3); }

    // The type the values are in: the output channel's own, as Edit Channel…
    // left it here or the catalogue has it, or for a name the catalogue does
    // not hold yet the one the table was entered in.
    TableNumberType outputType() const
    {
        LookupTable probe = m_table;
        if (m_outDef.isValid()) {
            probe.outputChannel.clear(); // the catalogue's is the old one
            probe.dataType = m_outDef.dataType;
            probe.decimalPlaces = m_outDef.decimalPlaces;
        } else {
            probe.outputChannel = m_outName->text().trimmed();
        }
        return tableValueType(*m_config, probe);
    }

    void recomputeSpecs()
    {
        for (int i = 0; i < 3; ++i)
            axisUi(i).spec = typeSpec(resolveAxisType(*m_config, axisFromUi(axisUi(i))));
        m_vSpec = typeSpec(outputType());
    }

    // What the output's name says of its type, under it.
    void refreshOutputInfo()
    {
        const TableNumberType t = outputType();
        const QString kept = t.dataType == QLatin1String("float")
                                 ? QStringLiteral("float")
                                 : tr("%1, %2 dp").arg(t.dataType).arg(t.decimalPlaces);
        TableNumberType own;
        const bool known = m_outDef.isValid()
                           || channelNumberType(*m_config, m_outName->text().trimmed(), &own);
        m_outInfo->setText(known ? tr("The values are kept as %1, the output channel's own type: "
                                      "Edit Channel… changes it.")
                                       .arg(kept)
                                 : tr("A new channel. The values are kept as %1 until Edit "
                                      "Channel… gives it a type.")
                                       .arg(kept));
    }

    // Whether `name` may be this table's output: a name of its own (no axis's,
    // no other table's, no other channel's) and none of the unit's channels.
    bool outputNameOk(const QString &name)
    {
        const int a = axes();
        const QStringList inputs = {channelField(m_x.channelEdit),
                                    a >= 2 ? channelField(m_y.channelEdit) : QString(),
                                    a == 3 ? channelField(m_z.channelEdit) : QString()};
        if (!validateOutputName(this, name, m_reserved, m_siblings, inputs,
                                ct::channelNameLimit(m_config)))
            return false;
        const Channel existing = m_config->catalog().findByName(name);
        if (existing.isValid() && !existing.userDefined) {
            QMessageBox::warning(this, windowTitle(),
                                 tr("A channel named \"%1\" already exists. Choose a different "
                                    "name.").arg(name));
            return false;
        }
        return true;
    }

    // The output channel as it stands, under the name typed: as Edit Channel…
    // last left it here, else the catalogue's, else a new one of the type the
    // table was entered in.
    Channel outputDefinition(const QString &name) const
    {
        Channel c = m_outDef.isValid() ? m_outDef : m_config->catalog().findByName(name);
        if (!c.isValid() || !c.userDefined)
            c = channelForOutput(name, m_table.dataType, m_table.decimalPlaces);
        c.name = name;
        return c;
    }

    // Edit Custom Channel for the output: its data type, decimal places, units
    // and value names, and its name. Kept here and stored by the Tables
    // dialog's OK, as the table is: a Cancel on either leaves the catalogue as
    // it was.
    void editOutputChannel()
    {
        const QString name = m_outName->text().trimmed();
        if (!outputNameOk(name))
            return;
        EditChannelDialog dlg(m_config, outputDefinition(name), false, this);
        if (dlg.exec() != QDialog::Accepted)
            return;
        m_outDef = dlg.channel();
        m_outName->setText(m_outDef.name);
        recomputeSpecs();
        reformat();
        refreshOutputInfo();
    }

    static QString textAt(QTableWidget *t, int r, int c)
    {
        const QTableWidgetItem *it = t->item(r, c);
        return it ? it->text() : QString();
    }

    static void put(QTableWidget *t, int r, int c, const QString &text, const CellSpec &spec)
    {
        bool ok = false;
        const double v = text.toDouble(&ok);
        t->setItem(r, c, ok ? numItem(v, spec) : blankItem());
    }

    QStringList siteTexts(int index) const
    {
        QStringList out;
        QTableWidget *sites = axisUi(index).sites;
        for (int k = 0; k < sites->columnCount(); ++k)
            out << textAt(sites, 0, k);
        return out;
    }

    QString channelLabel(int index) const
    {
        const QString channel = channelField(axisUi(index).channelEdit);
        return channel.isEmpty() ? tr("no input yet") : m_config->catalog().labelFor(channel);
    }

    int rowsOnShow() const { return m_layAxes >= 2 ? m_layNy : 1; }

    // The values on show back into their Z site's grid.
    void syncPage()
    {
        if (m_page < 0 || m_page >= m_pages.size())
            return;
        Page &page = m_pages[m_page];
        for (int j = 0; j < rowsOnShow() && j < page.size(); ++j)
            for (int i = 0; i < m_layNx && i < page[j].size(); ++i)
                page[j][i] = textAt(m_grid, j, i);
    }

    // Z site m_page's values into the grid.
    void loadPage()
    {
        const QSignalBlocker block(m_grid);
        const Page page = m_pages.value(m_page);
        for (int j = 0; j < rowsOnShow(); ++j)
            for (int i = 0; i < m_layNx; ++i)
                put(m_grid, j, i, page.value(j).value(i), m_vSpec);
    }

    // The grid's headers from the sites, the Z row's elements, and the line
    // above the grid naming its axes.
    void refreshHeaders()
    {
        const auto shown = [](const QString &site) {
            return site.trimmed().isEmpty() ? QStringLiteral("—") : site;
        };
        const QStringList xs = siteTexts(0), ys = siteTexts(1), zs = siteTexts(2);
        QStringList across, down;
        for (int i = 0; i < m_layNx; ++i)
            across << shown(xs.value(i));
        for (int j = 0; m_layAxes >= 2 && j < m_layNy; ++j)
            down << shown(ys.value(j));
        if (m_layAxes == 1)
            down << tr("Output");
        m_grid->setHorizontalHeaderLabels(across);
        m_grid->setVerticalHeaderLabels(down);
        {
            const QSignalBlocker block(m_zRow);
            for (int k = 0; m_layAxes == 3 && k < m_layNz; ++k) {
                auto *item = new QTableWidgetItem(shown(zs.value(k)));
                item->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable); // picked, not typed
                m_zRow->setItem(0, k, item);
            }
        }
        m_gridNote->setText(m_layAxes == 1 ? tr("Across: the X sites (%1); beneath each, its "
                                                "output value.")
                                                 .arg(channelLabel(0))
                                           : tr("Across: the X sites (%1). Down: the Y sites "
                                                "(%2).")
                                                 .arg(channelLabel(0), channelLabel(1)));
        markPage();
    }

    // The Z element whose grid is on show: the current one in the row, in
    // bold, and said beneath it.
    void markPage()
    {
        if (m_layAxes != 3)
            return;
        const QSignalBlocker block(m_zRow);
        for (int k = 0; k < m_zRow->columnCount(); ++k)
            if (QTableWidgetItem *it = m_zRow->item(0, k)) {
                QFont f = it->font();
                f.setBold(k == m_page);
                it->setFont(f);
            }
        m_zRow->setCurrentCell(0, m_page);
        const QString site = siteTexts(2).value(m_page).trimmed();
        m_zLabel->setText(
            site.isEmpty()
                ? tr("Above: the grid of Z element %1 of %2, whose site is not filled in yet. "
                     "Pick a Z element to show its grid.")
                      .arg(m_page + 1)
                      .arg(m_layNz)
                : tr("Above: the grid of Z element %1 of %2, at Z = %3 (%4). Pick a Z element "
                     "to show its grid; every grid has the same X and Y sites.")
                      .arg(m_page + 1)
                      .arg(m_layNz)
                      .arg(site, channelLabel(2)));
    }

    // Show Z site k's grid.
    void showPage(int k)
    {
        if (k < 0 || k >= m_pages.size() || k == m_page)
            return;
        syncPage();
        m_page = k;
        loadPage();
        markPage();
    }

    Snapshot snapshot()
    {
        syncPage();
        Snapshot s;
        s.xs = siteTexts(0);
        s.ys = siteTexts(1);
        s.zs = siteTexts(2);
        s.pages = m_pages;
        return s;
    }

    // A site past the ones there were: one more step of the last interval,
    // where the two before it give one and the result stays inside the type;
    // else blank, for the person (or Edit Axis…) to fill.
    static QString extendSite(const QStringList &sites, int i, const CellSpec &spec)
    {
        if (i < sites.size())
            return sites[i];
        const int n = int(sites.size());
        bool okA = false, okB = false;
        const double a = n >= 2 ? sites[n - 2].toDouble(&okA) : 0.0;
        const double b = n >= 1 ? sites[n - 1].toDouble(&okB) : 0.0;
        if (!okA || !okB || b <= a)
            return QString();
        const double v = b + (b - a) * double(i - n + 1);
        return v <= spec.hi ? trimmedNumber(v, spec.decimals) : QString();
    }

    // Every axis's sites and the grids at the shape and sizes the controls
    // say, carrying over what `s` holds: sites past the old ones extend their
    // axis, values past the old ones repeat their neighbour (the last
    // column's, the last row's, the last Z site's grid).
    void reshape(const Snapshot &s)
    {
        const int a = axes();
        const QStringList *given[3] = {&s.xs, &s.ys, &s.zs};
        for (int i = 0; i < 3; ++i) {
            AxisUi &ax = axisUi(i);
            const int count = ax.countSpin->value();
            const QSignalBlocker block(ax.sites);
            ax.sites->setColumnCount(count);
            QStringList cols;
            for (int k = 0; k < count; ++k) {
                put(ax.sites, 0, k, extendSite(*given[i], k, ax.spec), ax.spec);
                cols << QString::number(k + 1);
            }
            ax.sites->setHorizontalHeaderLabels(cols);
            ax.sites->setVerticalHeaderLabels({ax.letter});
        }
        const int nx = m_x.countSpin->value();
        const int ny = a >= 2 ? m_y.countSpin->value() : 1;
        const int nz = a == 3 ? m_z.countSpin->value() : 1;
        QList<Page> pages;
        for (int k = 0; k < nz; ++k) {
            const Page from = k < s.pages.size() ? s.pages[k]
                                                 : (s.pages.isEmpty() ? Page() : s.pages.last());
            Page page;
            for (int j = 0; j < ny; ++j) {
                const QStringList row =
                    j < from.size() ? from[j] : (from.isEmpty() ? QStringList() : from.last());
                QStringList cells;
                for (int i = 0; i < nx; ++i)
                    cells << (i < row.size() ? row[i] : (row.isEmpty() ? QString() : row.last()));
                page << cells;
            }
            pages << page;
        }
        m_pages = pages;
        m_page = qBound(0, m_page, nz - 1);
        m_layAxes = a;
        m_layNx = nx;
        m_layNy = ny;
        m_layNz = nz;
        {
            const QSignalBlocker block(m_grid);
            m_grid->clear();
            m_grid->setRowCount(ny);
            m_grid->setColumnCount(nx);
        }
        {
            const QSignalBlocker block(m_zRow);
            m_zRow->clear();
            m_zRow->setColumnCount(a == 3 ? nz : 0);
            m_zRow->setVerticalHeaderLabels({tr("Z")});
            QStringList cols;
            for (int k = 0; a == 3 && k < nz; ++k)
                cols << QString::number(k + 1);
            m_zRow->setHorizontalHeaderLabels(cols);
        }
        m_zRow->setVisible(a == 3);
        m_zLabel->setVisible(a == 3);
        // One axis: the grid is one row, held to its height, the room left
        // below it all; more, and the grid takes the room.
        if (a == 1) {
            fitStrip(m_grid);
        } else {
            m_grid->setMinimumHeight(6 * m_grid->verticalHeader()->defaultSectionSize());
            m_grid->setMaximumHeight(QWIDGETSIZE_MAX);
        }
        for (int i = 0; i < 3; ++i)
            fitStrip(axisUi(i).sites);
        fitStrip(m_zRow);
        loadPage();
        refreshHeaders();
    }

    // A number's text clamped and rounded to its cell's type; blank stays blank.
    static QString fitted(const QString &text, const CellSpec &spec)
    {
        bool ok = false;
        const double v = text.trimmed().toDouble(&ok);
        return ok ? trimmedNumber(qBound(spec.lo, v, spec.hi), spec.decimals) : text;
    }

    // Every number clamped and rounded to its cell's type, every axis's sites
    // and every grid's values, after a type, decimals or channel changed
    // under it.
    void reformat()
    {
        syncPage();
        for (Page &page : m_pages)
            for (QStringList &row : page)
                for (QString &cell : row)
                    if (!cell.trimmed().isEmpty())
                        cell = fitted(cell, m_vSpec);
        for (int i = 0; i < 3; ++i) {
            AxisUi &ax = axisUi(i);
            const QSignalBlocker block(ax.sites);
            for (int k = 0; k < ax.sites->columnCount(); ++k)
                if (!cellBlank(ax.sites, 0, k))
                    ax.sites->item(0, k)->setText(fitted(ax.sites->item(0, k)->text(), ax.spec));
        }
        loadPage();
        refreshHeaders();
    }

    bool duplicateSite(int index, int c) const
    {
        QTableWidget *sites = axisUi(index).sites;
        const double v = cellValue(sites, 0, c);
        for (int k = 0; k < sites->columnCount(); ++k)
            if (k != c && !cellBlank(sites, 0, k) && cellValue(sites, 0, k) == v)
                return true;
        return false;
    }

    // Sort an axis's sites ascending (blanks last), and where the table has
    // the axis each site carries its values with it in every grid: an X site
    // its column, a Y site its row, a Z site its whole grid (which stays on
    // show).
    void sortAxis(int index)
    {
        QTableWidget *sites = axisUi(index).sites;
        const int n = sites->columnCount();
        syncPage();
        QList<int> order;
        for (int k = 0; k < n; ++k)
            order << k;
        std::stable_sort(order.begin(), order.end(), [sites](int a, int b) {
            const bool ba = cellBlank(sites, 0, a), bb = cellBlank(sites, 0, b);
            return ba != bb ? bb : cellValue(sites, 0, a) < cellValue(sites, 0, b);
        });
        QStringList sorted;
        for (int k : order)
            sorted << textAt(sites, 0, k);
        {
            const QSignalBlocker block(sites);
            for (int k = 0; k < n; ++k)
                sites->item(0, k)->setText(sorted[k]);
        }
        if (index == 0) {
            for (Page &page : m_pages)
                for (QStringList &row : page) {
                    QStringList moved;
                    for (int k : order)
                        moved << row.value(k);
                    row = moved;
                }
        } else if (index == 1 && m_layAxes >= 2) {
            for (Page &page : m_pages) {
                Page moved;
                for (int k : order)
                    moved << page.value(k);
                page = moved;
            }
        } else if (index == 2 && m_layAxes == 3) {
            QList<Page> moved;
            for (int k : order)
                moved << m_pages.value(k);
            m_page = qMax(0, int(order.indexOf(m_page))); // the grid on show stays on show
            m_pages = moved;
        }
        loadPage();
        refreshHeaders();
    }

    bool eventFilter(QObject *obj, QEvent *event) override
    {
        if ((event->type() == QEvent::Resize || event->type() == QEvent::Show) && isStrip(obj))
            fitStrip(static_cast<QTableWidget *>(obj));
        if (event->type() == QEvent::KeyPress) {
            auto *key = static_cast<QKeyEvent *>(event);
            if (obj == m_grid && m_clip->handleKeyPress(key))
                return true;
            for (int i = 0; i < 3; ++i)
                if (obj == axisUi(i).sites && axisUi(i).clip->handleKeyPress(key))
                    return true;
        }
        return QDialog::eventFilter(obj, event);
    }

    // The Axis Setup window for one axis (0 X, 1 Y, 2 Z), seeded from its
    // sites; on OK the axis takes as many sites as the window has, its values
    // following by position.
    void openAxisSetup(int index)
    {
        AxisUi &a = axisUi(index);
        AxisSetupDialog::Axis ax;
        ax.title = a.baseTitle;
        ax.channel = channelField(a.channelEdit);
        ax.interp = a.interpRadio->isChecked();
        ax.maxSites = a.countSpin->maximum();
        for (int k = 0; k < a.sites->columnCount(); ++k)
            if (!cellBlank(a.sites, 0, k))
                ax.sites.append(cellValue(a.sites, 0, k));
        // The axis's own type, with whichever channel the window settles on.
        const TableAxis base = axisFromUi(a);
        ax.spec = [this, base](const QString &channel) {
            TableAxis t = base;
            t.channel = channel;
            return typeSpec(resolveAxisType(*m_config, t));
        };
        AxisSetupDialog dlg(m_config, ax, m_live, this);
        if (dlg.exec() != QDialog::Accepted)
            return;
        const AxisSetupDialog::Axis r = dlg.result();
        setChannelField(a.channelEdit, r.channel, m_config->catalog());
        a.interpRadio->setChecked(r.interp);
        a.discreteRadio->setChecked(!r.interp);
        refreshAxis(index);
        recomputeSpecs();
        Snapshot s = snapshot();
        QStringList &sites = index == 0 ? s.xs : index == 1 ? s.ys : s.zs;
        sites.clear();
        for (double v : r.sites)
            sites << number(v);
        {
            const QSignalBlocker block(a.countSpin);
            a.countSpin->setValue(qMax(1, int(r.sites.size())));
        }
        reshape(s);
    }

    void validateAndAccept()
    {
        const int a = axes();
        const QString xChannel = channelField(m_x.channelEdit);
        const QString yChannel = a >= 2 ? channelField(m_y.channelEdit) : QString();
        const QString zChannel = a == 3 ? channelField(m_z.channelEdit) : QString();
        const QString name = m_outName->text().trimmed();
        if (!outputNameOk(name)) {
            m_tabs->setCurrentIndex(0);
            return;
        }
        if (xChannel.isEmpty() || (a >= 2 && yChannel.isEmpty()) || (a == 3 && zChannel.isEmpty())) {
            m_tabs->setCurrentIndex(0);
            QMessageBox::warning(this, windowTitle(),
                                 a == 3   ? tr("Select the X, Y and Z axes' input channels.")
                                 : a == 2 ? tr("Select the X and Y axes' input channels.")
                                          : tr("Select the X axis's input channel."));
            return;
        }
        syncPage();
        const auto readAxis = [this](int index, QList<double> *out) {
            const AxisUi &ax = axisUi(index);
            for (int k = 0; k < ax.sites->columnCount(); ++k) {
                if (cellBlank(ax.sites, 0, k)) {
                    m_tabs->setCurrentIndex(0);
                    QMessageBox::warning(this, windowTitle(),
                                         tr("%1 site %2 is empty.").arg(ax.letter).arg(k + 1));
                    return false;
                }
                out->append(cellValue(ax.sites, 0, k));
            }
            for (int k = 0; k + 1 < out->size(); ++k)
                if (out->at(k + 1) <= out->at(k)) {
                    m_tabs->setCurrentIndex(0);
                    QMessageBox::warning(this, windowTitle(),
                                         tr("The %1 sites must strictly ascend (site %2 is not "
                                            "above site %3).")
                                             .arg(ax.letter)
                                             .arg(k + 2)
                                             .arg(k + 1));
                    return false;
                }
            return true;
        };
        QList<double> xs, ys, zs;
        if (!readAxis(0, &xs) || (a >= 2 && !readAxis(1, &ys)) || (a == 3 && !readAxis(2, &zs)))
            return;
        QList<double> values;
        for (int k = 0; k < m_layNz; ++k)
            for (int j = 0; j < rowsOnShow(); ++j)
                for (int i = 0; i < m_layNx; ++i) {
                    const QString text = m_pages.value(k).value(j).value(i).trimmed();
                    bool ok = false;
                    const double v = text.toDouble(&ok);
                    if (!ok) {
                        m_tabs->setCurrentIndex(1);
                        showPage(k); // the grid with the gap, on show
                        m_grid->setCurrentCell(j, i);
                        QMessageBox::warning(
                            this, windowTitle(),
                            a == 3   ? tr("The value at X site %1, Y site %2 of Z site %3 is "
                                          "empty.")
                                           .arg(i + 1)
                                           .arg(j + 1)
                                           .arg(k + 1)
                            : a == 2 ? tr("The value at X site %1, Y site %2 is empty.")
                                           .arg(i + 1)
                                           .arg(j + 1)
                                     : tr("The value at X site %1 is empty.").arg(i + 1));
                        return;
                    }
                    values.append(v);
                }
        m_table.axes = a;
        m_table.outputChannel = name;
        // The type the values were entered in, from the channel where it has
        // one (as Edit Channel… left it, else the catalogue's): what makes the
        // channel, should the catalogue have none yet. A definition left here
        // goes under the name as it now stands.
        if (m_outDef.isValid())
            m_outDef.name = name;
        const Channel output =
            m_outDef.isValid() ? m_outDef : m_config->catalog().findByName(name);
        if (output.isValid() && !output.dataType.isEmpty()) {
            m_table.dataType = output.dataType;
            m_table.decimalPlaces = output.decimalPlaces;
        }
        const auto takeAxis = [this](const AxisUi &ui, const QList<double> &sites, TableAxis *axis) {
            const TableAxis from = axisFromUi(ui);
            axis->channel = from.channel;
            axis->channelType = from.channelType;
            if (!from.channelType)
                axis->dataType = from.dataType;
            axis->decimalPlaces = from.decimalPlaces;
            axis->interp = from.interp;
            axis->sites = sites;
        };
        takeAxis(m_x, xs, &m_table.x);
        if (a >= 2)
            takeAxis(m_y, ys, &m_table.y);
        if (a == 3)
            takeAxis(m_z, zs, &m_table.z);
        m_table.values = values;
        accept();
    }

    Configuration *m_config;
    LookupTable m_table;
    QStringList m_reserved, m_siblings;
    ConfigPatch m_live;
    Channel m_outDef; // the output channel as Edit Channel… left it; none when untouched
    QTabWidget *m_tabs = nullptr;
    QButtonGroup *m_shapes = nullptr; // ids 1, 2, 3: the axes
    AxisUi m_x, m_y, m_z;
    QLineEdit *m_outName = nullptr;
    QPushButton *m_outEdit = nullptr;
    QLabel *m_outInfo = nullptr;
    QLabel *m_gridNote = nullptr;
    QTableWidget *m_grid = nullptr;
    QTableWidget *m_zRow = nullptr;
    QLabel *m_zLabel = nullptr;
    std::unique_ptr<GridClipboard> m_clip;
    CellSpec m_vSpec;
    // The layout the grids hold now, which the controls may already differ
    // from while a reshape is under way; every Z site's values, and which
    // site's grid is on show.
    int m_layAxes = 1;
    int m_layNx = 0, m_layNy = 0, m_layNz = 0;
    QList<Page> m_pages;
    int m_page = 0;
};

// -------------------------------------------------------------------------
// Invert… (lookup_table.h, invertTable): the table that reads the selected one
// the other way round — which input, the new axis's channel and sites, and the
// new table's name — with what the inverse cannot say exactly shown as the
// choices change. The new table joins the list; Change… adjusts it like any.
class InvertTableDialog : public QDialog
{
public:
    InvertTableDialog(Configuration *config, const LookupTable &forward, const QStringList &taken,
                      int maxSites, const ConfigPatch &livePatch, QWidget *parent)
        : QDialog(parent), m_config(config), m_forward(forward), m_taken(taken),
          m_livePatch(livePatch)
    {
        setWindowTitle(QObject::tr("Invert Table"));
        setModal(true);
        auto *layout = new QVBoxLayout(this);
        auto *intro = new QLabel(
            QObject::tr("A new table that reads %1 the other way round: from what this table "
                        "outputs, the input that gives it. It joins the list below the others.")
                .arg(m_config->catalog().labelFor(forward.outputChannel)),
            this);
        intro->setWordWrap(true);
        layout->addWidget(intro);

        auto *form = new QFormLayout;
        m_axisCombo = new QComboBox(this);
        const TableAxis *axes[3] = {&forward.x, &forward.y, &forward.z};
        static const char *const kNames[3] = {"X", "Y", "Z"};
        for (int a = 0; a < forward.axes; ++a)
            m_axisCombo->addItem(QStringLiteral("%1: %2").arg(QLatin1String(kNames[a]),
                                                              m_config->catalog().labelFor(
                                                                  axes[a]->channel)),
                                 a);
        form->addRow(QObject::tr("Read back :"), m_axisCombo);

        m_inputEdit = new QLineEdit(this);
        m_inputEdit->setReadOnly(true);
        auto *pick = new QPushButton(QObject::tr("Select…"), this);
        auto *inputRow = new QHBoxLayout;
        inputRow->addWidget(m_inputEdit, 1);
        inputRow->addWidget(pick);
        ct::setChannelField(m_inputEdit, forward.outputChannel, m_config->catalog());
        m_inputEdit->setToolTip(QObject::tr("The new table's input: what this table outputs, or a "
                                            "channel holding the same quantity."));
        form->addRow(QObject::tr("New table's input :"), inputRow);
        QObject::connect(pick, &QPushButton::clicked, this, [this]() {
            const QString picked = SelectChannelDialog::pickInput(
                m_config, ct::channelField(m_inputEdit), this, m_livePatch);
            if (!picked.isEmpty()) {
                ct::setChannelField(m_inputEdit, picked, m_config->catalog());
                preview();
            }
        });

        m_outputEdit = new QLineEdit(this);
        m_outputEdit->setToolTip(QObject::tr("The new table's output channel: the input it reads "
                                             "back."));
        form->addRow(QObject::tr("New table's output :"), m_outputEdit);

        m_atValues = new QRadioButton(QObject::tr("At this table's values (an exact inverse)"), this);
        m_spaced = new QRadioButton(QObject::tr("Evenly spaced :"), this);
        auto *which = new QButtonGroup(this);
        which->addButton(m_atValues);
        which->addButton(m_spaced);
        m_countSpin = new QSpinBox(this);
        m_countSpin->setRange(2, qMax(2, maxSites));
        m_countSpin->setSuffix(QObject::tr(" sites"));
        // Its size hint holds "64 sites" now that it has no arrows
        // (field_widths.h).
        m_fromSpin = new TrimmedDoubleSpinBox(this);
        m_toSpin = new TrimmedDoubleSpinBox(this);
        for (QDoubleSpinBox *s : {m_fromSpin, m_toSpin}) {
            s->setRange(-1e9, 1e9);
            s->setDecimals(6);
        }
        auto *spacedRow = new QHBoxLayout;
        spacedRow->addWidget(m_spaced);
        spacedRow->addWidget(m_countSpin);
        spacedRow->addWidget(new QLabel(QObject::tr("from"), this));
        spacedRow->addWidget(m_fromSpin, 1);
        spacedRow->addWidget(new QLabel(QObject::tr("to"), this));
        spacedRow->addWidget(m_toSpin, 1);
        auto *sites = new QVBoxLayout;
        sites->addWidget(m_atValues);
        sites->addLayout(spacedRow);
        form->addRow(QObject::tr("New axis's sites :"), sites);
        layout->addLayout(form);

        m_preview = new QLabel(this);
        m_preview->setWordWrap(true);
        m_preview->setTextFormat(Qt::PlainText);
        layout->addWidget(m_preview);
        layout->addStretch(1);

        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
        layout->addWidget(buttons);
        QObject::connect(buttons, &QDialogButtonBox::accepted, this, [this]() { onOk(); });
        QObject::connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);

        // The defaults: the axis's own count of sites over the table's values.
        double lo = 0, hi = 0;
        tableValueRange(forward, &lo, &hi);
        m_fromSpin->setValue(lo);
        m_toSpin->setValue(hi);
        (forward.axes == 1 ? m_atValues : m_spaced)->setChecked(true);
        m_atValues->setEnabled(forward.axes == 1);
        QObject::connect(m_axisCombo, &QComboBox::currentIndexChanged, this, [this]() {
            suggestName();
            m_countSpin->setValue(qBound(2, siteCount(axis()), m_countSpin->maximum()));
            preview();
        });
        QObject::connect(m_outputEdit, &QLineEdit::textChanged, this, [this]() { preview(); });
        for (QAbstractButton *b : {static_cast<QAbstractButton *>(m_atValues),
                                   static_cast<QAbstractButton *>(m_spaced)})
            QObject::connect(b, &QAbstractButton::toggled, this, [this]() { preview(); });
        QObject::connect(m_countSpin, &QSpinBox::valueChanged, this, [this]() { preview(); });
        for (QDoubleSpinBox *s : {m_fromSpin, m_toSpin})
            QObject::connect(s, &QDoubleSpinBox::valueChanged, this, [this]() { preview(); });
        m_countSpin->setValue(qBound(2, siteCount(0), m_countSpin->maximum()));
        suggestName();
        preview();
        resize(620, sizeHint().height());
    }

    LookupTable result() const { return m_result; }

private:
    int axis() const { return m_axisCombo->currentData().toInt(); }
    int siteCount(int a) const
    {
        return a == 0 ? m_forward.xCount() : a == 1 ? m_forward.yCount() : m_forward.zCount();
    }
    const TableAxis &axisOf(int a) const
    {
        return a == 0 ? m_forward.x : a == 1 ? m_forward.y : m_forward.z;
    }

    // "Throttle from Torque": the input read back, from the output it comes
    // from, the first such name no channel and no table has.
    void suggestName()
    {
        const QString base = QObject::tr("%1 from %2")
                                 .arg(axisOf(axis()).channel.isEmpty() ? QObject::tr("Input")
                                                                       : axisOf(axis()).channel,
                                      m_forward.outputChannel);
        QString name = base;
        for (int n = 2; nameTaken(name); ++n)
            name = QStringLiteral("%1 %2").arg(base).arg(n);
        m_outputEdit->setText(name);
    }
    bool nameTaken(const QString &name) const
    {
        return m_taken.contains(name, Qt::CaseInsensitive)
               || m_config->catalog().findByName(name).isValid();
    }

    TableInversion how() const
    {
        TableInversion h;
        h.axis = axis();
        h.inputChannel = ct::channelField(m_inputEdit);
        h.outputChannel = m_outputEdit->text().trimmed();
        h.atValues = m_atValues->isChecked() && m_atValues->isEnabled();
        h.sites = m_countSpin->value();
        h.from = m_fromSpin->value();
        h.to = m_toSpin->value();
        return h;
    }

    void preview()
    {
        const bool spaced = !m_atValues->isChecked() || !m_atValues->isEnabled();
        m_countSpin->setEnabled(spaced);
        m_fromSpin->setEnabled(spaced);
        m_toSpin->setEnabled(spaced);
        const InvertedTable inv = invertTable(*m_config, m_forward, how());
        if (!inv.error.isEmpty()) {
            m_preview->setText(QObject::tr("No inverse: %1.").arg(inv.error));
            return;
        }
        const int a = axis();
        const TableAxis &made = a == 0 ? inv.table.x : a == 1 ? inv.table.y : inv.table.z;
        QString text = QObject::tr("The new table: %1 sites of %2, from %3 to %4.")
                           .arg(made.sites.size())
                           .arg(m_config->catalog().labelFor(made.channel))
                           .arg(made.sites.value(0))
                           .arg(made.sites.isEmpty() ? 0.0 : made.sites.last());
        for (const QString &p : inv.problems)
            text += QStringLiteral("\n• ") + p.left(1).toUpper() + p.mid(1) + QLatin1Char('.');
        m_preview->setText(text);
    }

    void onOk()
    {
        const TableInversion h = how();
        if (h.outputChannel.isEmpty() || nameTaken(h.outputChannel)) {
            QMessageBox::warning(this, windowTitle(),
                                 h.outputChannel.isEmpty()
                                     ? QObject::tr("Please name the new table's output.")
                                     : QObject::tr("'%1' is already a channel or a table's output: "
                                                   "give the new table's output a name of its own.")
                                           .arg(h.outputChannel));
            return;
        }
        const InvertedTable inv = invertTable(*m_config, m_forward, h);
        if (!inv.error.isEmpty()) {
            QMessageBox::warning(this, windowTitle(), QObject::tr("No inverse: %1.").arg(inv.error));
            return;
        }
        m_result = inv.table;
        accept();
    }

    Configuration *m_config;
    LookupTable m_forward;
    QStringList m_taken;
    ConfigPatch m_livePatch;
    LookupTable m_result;
    QComboBox *m_axisCombo = nullptr;
    QLineEdit *m_inputEdit = nullptr;
    QLineEdit *m_outputEdit = nullptr;
    QRadioButton *m_atValues = nullptr;
    QRadioButton *m_spaced = nullptr;
    QSpinBox *m_countSpin = nullptr;
    QDoubleSpinBox *m_fromSpin = nullptr;
    QDoubleSpinBox *m_toSpin = nullptr;
    QLabel *m_preview = nullptr;
};

} // namespace

// -------------------------------------------------------------------------
TablesDialog::TablesDialog(Configuration *config, QWidget *parent)
    : QDialog(parent), m_config(config), m_tables(config->tables)
{
    setWindowTitle(tr("Tables"));
    setModal(true);
    resize(880, 400); // every column, Size and Active included, without scrolling
    rememberWindowSize(this, QStringLiteral("tables")); // the default, until the user changes it

    for (const LookupTable &t : m_tables) {
        m_orig << t.outputChannel;
        m_outDefs << Channel();
    }

    auto *mainLayout = new QVBoxLayout(this);
    auto *topLayout = new QHBoxLayout;

    m_tree = new QTreeWidget(this);
    m_tree->setColumnCount(6);
    m_tree->setHeaderLabels(
        {tr("#"), tr("Table"), tr("Size"), tr("Output"), tr("Axes"), tr("Active")});
    m_tree->setRootIsDecorated(false);
    m_tree->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_tree->setSelectionMode(QAbstractItemView::SingleSelection);
    m_tree->header()->setStretchLastSection(true);
    m_tree->setColumnWidth(0, 36);
    m_tree->setColumnWidth(1, 64);
    m_tree->setColumnWidth(2, 84);
    m_tree->setColumnWidth(3, 170);
    m_tree->setColumnWidth(4, 240);
    topLayout->addWidget(m_tree, 1);

    auto *buttonColumn = new QVBoxLayout;
    m_addButton = new QPushButton(tr("New Table…"), this);
    m_addButton->setToolTip(tr("A table of one, two or three inputs, chosen in the editor."));
    m_changeButton = new QPushButton(tr("Change…"), this);
    m_invertButton = new QPushButton(tr("Invert…"), this);
    m_invertButton->setObjectName(QStringLiteral("invert"));
    m_invertButton->setToolTip(tr("A new table that reads the selected one the other way round: "
                                  "from its output, the input that gives it."));
    m_removeButton = new QPushButton(tr("Remove"), this);
    // Row order is evaluation order — a table that reads another table's
    // output belongs below it. The object names are what the tests press.
    m_upButton = new QPushButton(tr("↑ Move Up"), this);
    m_upButton->setObjectName(QStringLiteral("moveUp"));
    m_downButton = new QPushButton(tr("↓ Move Down"), this);
    m_downButton->setObjectName(QStringLiteral("moveDown"));
    const QString orderTip =
        tr("Tables run in list order, so a table whose axis is another table's output belongs "
           "below it. (A target before CAN Triple 2.0 firmware 2.0.12 runs its 1-axis tables "
           "before its 2-axis ones.)");
    m_upButton->setToolTip(orderTip);
    m_downButton->setToolTip(orderTip);
    connect(m_upButton, &QPushButton::clicked, this, [this]() { onMove(-1); });
    connect(m_downButton, &QPushButton::clicked, this, [this]() { onMove(+1); });
    buttonColumn->addWidget(m_addButton);
    buttonColumn->addWidget(m_changeButton);
    buttonColumn->addWidget(m_invertButton);
    buttonColumn->addWidget(m_upButton);
    buttonColumn->addWidget(m_downButton);
    buttonColumn->addWidget(m_removeButton);
    buttonColumn->addStretch(1);
    topLayout->addLayout(buttonColumn);
    mainLayout->addLayout(topLayout, 1);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    mainLayout->addWidget(buttons);

    connect(m_addButton, &QPushButton::clicked, this, [this]() { onAdd(); });
    connect(m_changeButton, &QPushButton::clicked, this, &TablesDialog::onChange);
    connect(m_invertButton, &QPushButton::clicked, this, &TablesDialog::onInvert);
    connect(m_removeButton, &QPushButton::clicked, this, &TablesDialog::onRemove);
    connect(m_tree, &QTreeWidget::itemDoubleClicked, this, [this]() { onChange(); });
    connect(m_tree, &QTreeWidget::itemSelectionChanged, this, &TablesDialog::updateButtons);
    connect(buttons, &QDialogButtonBox::accepted, this, [this]() {
        commit();
        QDialog::accept();
    });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    // A rename can arrive from an axis picker while these working copies are
    // open — see Configuration::channelRenamed. The rename-tracking names
    // follow too, so commit() compares each edited output against the name the
    // DOCUMENT now uses — otherwise it would "rename" from a name that no
    // longer exists and leave the renamed channel behind in the catalog.
    m_renameConnection = connect(
        m_config, &Configuration::channelRenamed, this,
        [this](const QString &oldName, const QString &newName) {
            renameChannelRefs(m_tables, oldName, newName);
            for (QString &n : m_orig)
                if (n.compare(oldName, Qt::CaseInsensitive) == 0)
                    n = newName;
            for (Channel &c : m_outDefs)
                if (c.name.compare(oldName, Qt::CaseInsensitive) == 0)
                    c.name = newName;
            rebuild();
        });

    rebuild();
    updateButtons();
}

// The Output/Axes columns are DISPLAY ONLY — every row that is acted on
// (onChange, onRemove) is located by its position, which is the table's index,
// never by reading a column back — so the channel names in them carry their
// unit.
void TablesDialog::rebuild()
{
    const int sel = m_tree->currentItem() ? m_tree->indexOfTopLevelItem(m_tree->currentItem()) : -1;
    m_tree->clear();
    const ChannelCatalog &cat = m_config->catalog();
    for (int i = 0; i < m_tables.size(); ++i) {
        const LookupTable &t = m_tables[i];
        auto *item = new QTreeWidgetItem(m_tree);
        item->setText(0, QString::number(i + 1));
        item->setText(1, tr("%1-axis").arg(t.axes));
        item->setText(2, t.hasZ()   ? QStringLiteral("%1 × %2 × %3")
                                          .arg(t.xCount())
                                          .arg(t.yCount())
                                          .arg(t.zCount())
                         : t.hasY() ? QStringLiteral("%1 × %2").arg(t.xCount()).arg(t.yCount())
                                    : QString::number(t.xCount()));
        item->setText(3, cat.labelFor(t.outputChannel));
        QString axesText = QStringLiteral("X %1").arg(cat.labelFor(t.x.channel));
        if (t.hasY())
            axesText += QStringLiteral(", Y %1").arg(cat.labelFor(t.y.channel));
        if (t.hasZ())
            axesText += QStringLiteral(", Z %1").arg(cat.labelFor(t.z.channel));
        item->setText(4, axesText);
        item->setText(5, t.active ? tr("Yes") : tr("No"));
    }
    if (sel >= 0 && sel < m_tree->topLevelItemCount())
        m_tree->setCurrentItem(m_tree->topLevelItem(sel));
    else if (m_tree->topLevelItemCount() > 0)
        m_tree->setCurrentItem(m_tree->topLevelItem(m_tree->topLevelItemCount() - 1));
}

// All output names except those owned by tables (a table output must not collide
// with an unrelated channel — it would overwrite that channel's definition).
QStringList TablesDialog::reservedNames() const
{
    QSet<QString> own;
    for (const LookupTable &t : m_tables)
        own.insert(t.outputChannel.toLower());
    for (const QString &n : m_orig)
        if (!n.isEmpty())
            own.insert(n.toLower());
    QStringList reserved;
    for (const Channel &c : m_config->catalog().userChannels())
        if (!own.contains(c.name.toLower()))
            reserved << c.name;
    return reserved;
}

QStringList TablesDialog::siblingOutputs(int exceptIdx) const
{
    QStringList names;
    for (int i = 0; i < m_tables.size(); ++i)
        if (i != exceptIdx)
            names << m_tables[i].outputChannel;
    return names;
}

ConfigPatch TablesDialog::liveView() const
{
    // By value: the table editor holds the patch for as long as it is open.
    return [tables = m_tables](Configuration &c) { c.tables = tables; };
}

// Why a table of `axes` axes cannot be one of this list (empty when it can):
// tables of any shape on a CAN Triple 2.0 from 2.0.12 share one count, which
// onAdd asks before the editor opens; any other target runs no 3-axis table,
// and its 2x16s and 8x8s, the 1-axis and 2-axis tables, are counted apart.
// `except` is the table being changed, whose own place counts as free.
QString TablesDialog::shapeRefusal(int axes, int except) const
{
    const DeviceCapacity &target = m_config->capacity();
    if (target.flexibleTables())
        return QString();
    if (axes == 3)
        return targetLacksText(target, TargetFeature::FlexibleTables);
    int used = 0;
    for (int i = 0; i < m_tables.size(); ++i)
        used += (i != except && m_tables[i].axes == axes) ? 1 : 0;
    const int limit =
        target.limitOf(axes == 1 ? DeviceTable::Tables2x16Def : DeviceTable::Tables8x8Def);
    return used >= limit ? tr("This configuration's target holds at most %1 %2-axis tables, all "
                              "in use.")
                               .arg(limit)
                               .arg(axes)
                         : QString();
}

void TablesDialog::onAdd()
{
    // How many the target holds: tables of any shape on a CAN Triple 2.0 from
    // 2.0.12, all together; elsewhere a shape at a time (shapeRefusal), so a
    // new table is refused here only when no shape is left.
    const DeviceCapacity &target = m_config->capacity();
    if (target.flexibleTables()) {
        const int limit = target.limitOf(DeviceTable::TableDefs);
        if (m_tables.size() >= limit) {
            QMessageBox::warning(this, windowTitle(),
                                 tr("This configuration's target holds at most %1 tables.")
                                     .arg(limit));
            return;
        }
    } else if (!shapeRefusal(1, -1).isEmpty() && !shapeRefusal(2, -1).isEmpty()) {
        QMessageBox::warning(this, windowTitle(),
                             tr("This configuration's target holds at most %1 1-axis and %2 "
                                "2-axis tables, all in use.")
                                 .arg(target.limitOf(DeviceTable::Tables2x16Def))
                                 .arg(target.limitOf(DeviceTable::Tables8x8Def)));
        return;
    }
    // No sites yet: the editor starts each axis at kNewSites, blank, on
    // Default, and on the first shape the target has room for.
    LookupTable fresh;
    fresh.axes = shapeRefusal(1, -1).isEmpty() ? 1 : 2;
    // Named for the first "Table N" no table and no channel has.
    const QStringList taken = siblingOutputs(-1);
    for (int n = int(m_tables.size()) + 1;; ++n) {
        fresh.outputChannel = tr("Table %1").arg(n);
        if (!taken.contains(fresh.outputChannel, Qt::CaseInsensitive)
            && !m_config->catalog().findByName(fresh.outputChannel).isValid())
            break;
    }
    LookupTableEditor editor(m_config, fresh, Channel(), reservedNames(), siblingOutputs(-1),
                             liveView(), [this](int axes) { return shapeRefusal(axes, -1); },
                             this);
    if (editor.exec() == QDialog::Accepted) {
        m_tables.append(editor.result());
        m_orig.append(QString());
        m_outDefs.append(editor.pendingOutput());
        rebuild();
        updateButtons();
    }
}

void TablesDialog::onChange()
{
    QTreeWidgetItem *item = m_tree->currentItem();
    if (!item)
        return;
    const int idx = m_tree->indexOfTopLevelItem(item);
    if (idx < 0 || idx >= m_tables.size())
        return;
    LookupTableEditor editor(m_config, m_tables[idx], m_outDefs.value(idx), reservedNames(),
                             siblingOutputs(idx), liveView(),
                             [this, idx](int axes) { return shapeRefusal(axes, idx); }, this);
    if (editor.exec() == QDialog::Accepted) {
        m_tables[idx] = editor.result();
        m_outDefs[idx] = editor.pendingOutput();
        rebuild();
        updateButtons();
    }
}

// Invert…: a new table at the end of the list, read the selected one's way
// round (InvertTableDialog). It is a table like any other from then on, of
// the same shape, so the target's room for one is asked first.
void TablesDialog::onInvert()
{
    QTreeWidgetItem *item = m_tree->currentItem();
    if (!item)
        return;
    const int idx = m_tree->indexOfTopLevelItem(item);
    if (idx < 0 || idx >= m_tables.size())
        return;
    const LookupTable &forward = m_tables[idx];
    const DeviceCapacity &target = m_config->capacity();
    const QString refusal = target.flexibleTables()
                                ? (m_tables.size() >= target.limitOf(DeviceTable::TableDefs)
                                       ? tr("This configuration's target holds at most %1 tables.")
                                             .arg(target.limitOf(DeviceTable::TableDefs))
                                       : QString())
                                : shapeRefusal(forward.axes, -1);
    if (!refusal.isEmpty()) {
        QMessageBox::warning(this, windowTitle(), refusal);
        return;
    }
    InvertTableDialog dialog(m_config, forward, siblingOutputs(-1),
                             maxTableSites(target, forward.axes), liveView(), this);
    if (dialog.exec() != QDialog::Accepted)
        return;
    m_tables.append(dialog.result());
    m_orig.append(QString());
    m_outDefs.append(Channel());
    rebuild();
    m_tree->setCurrentItem(m_tree->topLevelItem(m_tree->topLevelItemCount() - 1));
    updateButtons();
}

void TablesDialog::onRemove()
{
    QTreeWidgetItem *item = m_tree->currentItem();
    if (!item)
        return;
    const int idx = m_tree->indexOfTopLevelItem(item);
    if (idx < 0 || idx >= m_tables.size())
        return;
    m_tables.removeAt(idx);
    m_orig.removeAt(idx);
    m_outDefs.removeAt(idx);
    rebuild();
    updateButtons();
}

// Swaps the selected table with its neighbour and follows it. The
// rename-tracking name rides with its row, or commit() would treat the move as
// a rename of whatever used to sit at this index; so does its output's
// definition.
void TablesDialog::onMove(int delta)
{
    QTreeWidgetItem *item = m_tree->currentItem();
    if (!item)
        return;
    const int idx = m_tree->indexOfTopLevelItem(item);
    const int target = idx + delta;
    if (idx < 0 || target < 0 || target >= m_tables.size())
        return;
    m_tables.swapItemsAt(idx, target);
    m_orig.swapItemsAt(idx, target);
    m_outDefs.swapItemsAt(idx, target);
    rebuild();
    m_tree->setCurrentItem(m_tree->topLevelItem(target));
    updateButtons();
}

void TablesDialog::updateButtons()
{
    const bool sel = m_tree->currentItem() != nullptr && !m_tree->selectedItems().isEmpty();
    const int idx = sel ? m_tree->indexOfTopLevelItem(m_tree->currentItem()) : -1;
    m_changeButton->setEnabled(sel);
    // A table with values along an axis of two sites or more to read back.
    const bool invertible = sel && idx >= 0 && idx < m_tables.size()
                            && m_tables[idx].cellCount() > 0
                            && (m_tables[idx].xCount() > 1 || m_tables[idx].yCount() > 1
                                || m_tables[idx].zCount() > 1);
    m_invertButton->setEnabled(invertible);
    m_removeButton->setEnabled(sel);
    m_upButton->setEnabled(sel && idx > 0);
    m_downButton->setEnabled(sel && idx >= 0 && idx < m_tables.size() - 1);
}

void TablesDialog::commit()
{
    // This commit's own renameChannelReferences calls re-emit channelRenamed.
    // The listener exists for renames arriving from OUTSIDE while the copies
    // were open; letting it run now would rewrite m_orig mid-loop, and the
    // catalog sync below would then never drop a renamed table's old channel.
    disconnect(m_renameConnection);

    // Assign the working tables into the document FIRST, so
    // renameChannelReferences can rewrite a sibling table's axis input (a table
    // axis may be another table's output) that was edited in this same session.
    m_config->tables = m_tables;

    // Carry references across any output rename so consumers keep pointing at it.
    for (int i = 0; i < m_tables.size(); ++i) {
        const QString orig = m_orig.value(i);
        if (!orig.isEmpty() && orig.compare(m_tables[i].outputChannel, Qt::CaseInsensitive) != 0)
            m_config->renameChannelReferences(orig, m_tables[i].outputChannel);
    }

    // Sync the catalogue. An output channel is the catalogue's: its data type,
    // decimal places, units and value names are set in Edit Custom Channel —
    // through Edit Channel… in the table's editor, stored now — and kept here
    // otherwise. One the catalogue does not hold is made: from the channel it
    // was renamed from, when it was, else of the type the table was entered
    // in. Then the channels of removed and renamed tables go.
    ChannelCatalog &catalog = m_config->catalog();
    QSet<QString> newNames;
    for (int i = 0; i < m_tables.size(); ++i) {
        const LookupTable &t = m_tables[i];
        if (t.outputChannel.isEmpty())
            continue;
        newNames.insert(t.outputChannel.toLower());
        Channel edited = m_outDefs.value(i);
        if (edited.isValid()) {
            edited.name = t.outputChannel;
            catalog.addOrUpdateUserChannel(edited);
            continue;
        }
        if (catalog.findByName(t.outputChannel).isValid())
            continue;
        const Channel before = catalog.findByName(m_orig.value(i));
        Channel ch = before.isValid() && before.userDefined
                         ? before
                         : channelForOutput(t.outputChannel, t.dataType, t.decimalPlaces);
        ch.name = t.outputChannel;
        catalog.addOrUpdateUserChannel(ch);
    }
    for (const QString &n : m_orig)
        if (!n.isEmpty() && !newNames.contains(n.toLower()))
            catalog.removeUserChannel(n);

    m_config->setDirty();
}

} // namespace ct
