#include "section_editor_dialog.h"
#include "window_memory.h"
#include "hex_input.h"

#include <QButtonGroup>
#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLocale>
#include <QMessageBox>
#include <QPushButton>
#include <QRadioButton>
#include <QRegularExpression>
#include <QRegularExpressionValidator>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStackedWidget>
#include <QStandardItemModel>
#include <QTabWidget>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <QVariant>

#include "../model/channel_catalog.h"
#include "../model/device_mapper.h" // MAX_TX_MUX_IDS: the variants a transmitted message carries
#include "../model/frame_layout.h"
#include "../model/target_features.h"
#include "../protocol/wire_structs.h" // CRC8_ELEM_*; a rule's elements are the target's
#include "add_channel_dialog.h"
#include "channel_field.h"
#include "name_limits.h"
#include "color_item_delegate.h"
#include "select_channel_dialog.h"

namespace ct {

// A UDS request's bytes as the Request field shows them, and back (defined
// with the UDS controls below).
static QString udsHexText(const QByteArray &bytes);
static QByteArray udsParseHex(QString text, bool *ok);

namespace {

// A padding byte as its combo shows it: "0x" and two uppercase digits, as
// every hex label here is (the whole string uppercased read "0X55").
QString padByteText(int byte)
{
    return QStringLiteral("0x%1").arg(
        QString::number(byte & 0xFF, 16).toUpper().rightJustified(2, QLatin1Char('0')));
}

// The frame map draws channel names in its cell tooltips and its caption, but it
// is handed rows — which carry a name and nothing else — and has no route to the
// document's catalogue. So the labels travel to it as a dynamic property,
// name -> "Name Unit"; the key must match kChannelLabelsProperty in
// bit_layout_table.cpp. A map that is never set leaves the widget drawing bare
// names, exactly as it did before.
const char *const kChannelLabelsProperty = "ct_channel_labels";

// Short label for the byte order, so the frame map's title says which way a
// multi-byte field walks — the very thing the map is drawing.
QString alignmentWord(SectionAlignment alignment)
{
    return alignment == SectionAlignment::WordSwap ? QObject::tr("Word Swap (Intel)")
                                                   : QObject::tr("Normal (Motorola)");
}

// The tier's name as the three tick boxes spell it, for prompts that have to say
// which marking is being given up. Not commsProtectionToken() — that is the
// frozen JSON spelling and must never become a display string, or renaming a
// label would rewrite every .ct3 on disk.
QString protectionTierWord(CommsProtection tier)
{
    switch (tier) {
    case CommsProtection::None: return QObject::tr("not protected");
    case CommsProtection::ReadOnly: return QObject::tr("Read Only");
    case CommsProtection::Hidden: return QObject::tr("Hidden");
    case CommsProtection::Protected: return QObject::tr("Protect Communication");
    }
    return QObject::tr("protected");
}

// One byte of hex, 0x-prefixed or bare, the same tolerance the address fields
// give — a user who types "1D" and one who pastes "0x1D" both mean 0x1D, and
// refusing either spelling is a paper cut with no payoff. `ok` reports whether
// the TEXT parsed; the returned value is meaningful only when it did.
int parseHexByte(const QString &text, bool *ok)
{
    QString t = text;
    if (t.startsWith(QLatin1String("0x"), Qt::CaseInsensitive))
        t = t.mid(2);
    bool parsed = false;
    const uint value = t.toUInt(&parsed, 16);
    // The validators cap the field at two digits, but this helper is also fed
    // raw text from accept(), where trusting the widget to have filtered is how
    // an out-of-range byte reaches the model.
    parsed = parsed && value <= 0xFFu;
    if (ok)
        *ok = parsed;
    return parsed ? int(value) : 0;
}

// The 0xNN presentation, mirroring reformatAddress: parse what was typed, fall
// back to `fallback` when it does not parse (initial fill / field cleared
// mid-edit), and rewrite the text in the canonical spelling.
void reformatHexByteEdit(QLineEdit *edit, int fallback)
{
    bool ok = false;
    int value = parseHexByte(edit->text(), &ok);
    if (!ok)
        value = fallback & 0xFF;
    const QSignalBlocker blocker(edit);
    edit->setText(QStringLiteral("0x")
                  + QStringLiteral("%1").arg(value, 2, 16, QLatin1Char('0')).toUpper());
}

// Up to 16 bits of hex, for a checksum rule's polynomial, seed and final XOR
// (2.1.0: a CRC-16's), with parseHexByte's tolerance; and its 0xNN or 0xNNNN
// spelling, four digits where the value needs them or the rule is 16 bits wide.
int parseHexWord(const QString &text, bool *ok)
{
    QString t = text;
    if (t.startsWith(QLatin1String("0x"), Qt::CaseInsensitive))
        t = t.mid(2);
    bool parsed = false;
    const uint value = t.toUInt(&parsed, 16);
    parsed = parsed && value <= 0xFFFFu;
    if (ok)
        *ok = parsed;
    return parsed ? int(value) : 0;
}

void reformatHexWordEdit(QLineEdit *edit, int fallback, bool wide)
{
    bool ok = false;
    int value = parseHexWord(edit->text(), &ok);
    if (!ok)
        value = fallback & 0xFFFF;
    const QSignalBlocker blocker(edit);
    edit->setText(QStringLiteral("0x")
                  + QStringLiteral("%1")
                        .arg(value, (wide || value > 0xFF) ? 4 : 2, 16, QLatin1Char('0'))
                        .toUpper());
}

// A transmit rate as typed (any transmit period, Manager 1.3.0): "50 Hz",
// "12.5 Hz", "40 ms" or a bare number of hertz. A whole number of hertz is a
// rate, its period derived from it as every rate's is; anything else is a
// period, kept exactly (CommsSection::transmitPeriodMs). The device's floor is
// 5 ms, its ceiling 65,535.
bool parseRateText(const QString &text, int *rateHz, int *periodMs)
{
    QString t = text.trimmed().toLower();
    bool ms = false;
    if (t.endsWith(QLatin1String("ms"))) {
        ms = true;
        t.chop(2);
    } else if (t.endsWith(QLatin1String("hz"))) {
        t.chop(2);
    }
    bool ok = false;
    const double v = QLocale::c().toDouble(t.trimmed(), &ok);
    if (!ok || !(v > 0.0))
        return false;
    if (ms) {
        const int p = qRound(v);
        if (p < 5 || p > 65535)
            return false;
        *periodMs = p;
        *rateHz = qBound(1, qRound(1000.0 / p), 200);
        return true;
    }
    const int whole = qRound(v);
    if (whole >= 1 && whole <= 200 && qAbs(v - whole) < 1e-9) {
        *rateHz = whole;
        *periodMs = 0;
        return true;
    }
    const int p = qRound(1000.0 / v);
    if (p < 5 || p > 65535)
        return false;
    *periodMs = p;
    *rateHz = qBound(1, qRound(v), 200);
    return true;
}

// The combo's text for a section's rate: its rate, or the exact period a Get
// or a typed one left when no whole rate says it.
QString rateText(int rateHz, int periodMs)
{
    if (periodMs > 0 && !(1000 % periodMs == 0 && 1000 / periodMs >= 1 && 1000 / periodMs <= 200
                          && 1000 / periodMs == rateHz))
        return QObject::tr("%1 ms").arg(periodMs);
    return QObject::tr("%1 Hz").arg(rateHz);
}

// The sixteen Data IDs as the field shows them, "00 11 22 ...", and back: up to
// sixteen bytes of hex, spaces optional. False for anything else.
QString dataIdsText(const QList<int> &ids)
{
    QStringList parts;
    for (const int id : ids)
        parts << QStringLiteral("%1").arg(id & 0xFF, 2, 16, QLatin1Char('0')).toUpper();
    return parts.join(QLatin1Char(' '));
}

bool parseDataIds(const QString &text, QList<int> *ids)
{
    QString t = text;
    t.remove(QLatin1Char(' '));
    if (t.size() % 2 != 0 || t.size() > 2 * CRC8_DATAID_COUNT)
        return false;
    QList<int> out;
    for (int i = 0; i < t.size(); i += 2) {
        bool ok = false;
        const int v = t.mid(i, 2).toInt(&ok, 16);
        if (!ok)
            return false;
        out << v;
    }
    if (ids)
        *ids = out;
    return true;
}

// Small editor for one compound identifier (Offset / Identifier / Identifier Mask).
class CompoundIdentifierDialog : public QDialog
{
public:
    CompoundIdentifierDialog(const CompoundIdentifier &ident, int messageLenBytes,
                             QWidget *parent)
        : QDialog(parent)
    {
        setWindowTitle(QObject::tr("Compound Message Identifier"));
        auto *layout = new QGridLayout(this);
        layout->addWidget(new QLabel(QObject::tr("Offset :")), 0, 0);
        m_offset = new QSpinBox;
        // The selector window can start at any byte inside the frame.
        m_offset->setRange(0, qBound(1, messageLenBytes, 64) - 1);
        m_offset->setValue(ident.byteOffset);
        layout->addWidget(m_offset, 0, 1);
        // Byte by byte, byte 0 first, as a trace shows them (compoundBytesText):
        // the model keeps what the unit compares, the window read low byte
        // first, and these two fields are the only place it is typed.
        const int shown = compoundSelectorBytes(ident.id, ident.idMask);
        const auto bytesValidator = [this]() {
            return new QRegularExpressionValidator(
                QRegularExpression(QStringLiteral("(0[xX])?[0-9A-Fa-f ]{0,11}")), this);
        };
        layout->addWidget(new QLabel(QObject::tr("Identifier :")), 1, 0);
        m_id = new QLineEdit(compoundBytesText(ident.id, shown));
        m_id->setValidator(bytesValidator());
        layout->addWidget(m_id, 1, 1);
        layout->addWidget(new QLabel(QObject::tr("Identifier Mask :")), 2, 0);
        m_mask = new QLineEdit(compoundBytesText(ident.idMask, shown));
        m_mask->setValidator(bytesValidator());
        layout->addWidget(m_mask, 2, 1);
        auto *hint = new QLabel(QObject::tr(
            "Up to 4 bytes from the offset, byte 0 first, as a trace shows them: the mask "
            "F0 FF FF FF compares the high nibble of the first byte and the three bytes after "
            "it. A CAN Triple 2.0 compares 4 bytes from firmware 2.0.6; a CAN Triple compares "
            "4 on received messages from 1.0.16, the last two by whole hex digits, and 2 "
            "otherwise."));
        hint->setWordWrap(true);
        layout->addWidget(hint, 3, 0, 1, 2);
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        QObject::connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
        QObject::connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
        layout->addWidget(buttons, 4, 0, 1, 2);
    }

    void accept() override
    {
        if (!parseCompoundBytes(m_id->text(), nullptr)
            || !parseCompoundBytes(m_mask->text(), nullptr)) {
            QMessageBox::warning(this, windowTitle(),
                                 QObject::tr("Enter the identifier and its mask as up to 4 bytes, "
                                             "byte 0 first, two hex digits each (for example "
                                             "F0 FF FF FF)."));
            return;
        }
        QDialog::accept();
    }

    void apply(CompoundIdentifier *ident) const
    {
        ident->byteOffset = m_offset->value();
        quint32 v = 0;
        if (parseCompoundBytes(m_id->text(), &v))
            ident->id = v;
        if (parseCompoundBytes(m_mask->text(), &v))
            ident->idMask = v;
        // Accepting the dialog claims the slot even at all-default values
        // (offset 0 / ID 0), so the table row populates either way.
        ident->configured = true;
    }

private:
    QSpinBox *m_offset;
    QLineEdit *m_id;
    QLineEdit *m_mask;
};

// "Coolant Temp °C   (bit 0, 16-bit unsigned, ×0.1 +0)" — the channel named with
// its unit, because a raw count means nothing without one. The list this feeds
// is display only: a row is identified by its POSITION (currentRow() indexes
// activeRowList()), never by an item's text, so the decorated string has nowhere
// to leak into. row.channelName remains the identity.
QString rowSummary(const CommsChannelRow &row, const ChannelCatalog &catalog, bool receive)
{
    static const char *const kType[] = {"unsigned", "signed", "ieee754"};
    const int t = qBound(0, row.dbcType, 2);
    const int len = row.dbcType == int(DbcType::IEEE754) ? 32 : row.bitLength;
    // The roll-over note rides inside the bracket only where it does something.
    // `receive` is passed rather than inferred because a hand-edited .ct3 CAN
    // put the flag on a receive row, and the device ignores it there — the
    // Config Summary withholds it on the same test, and two views of one row
    // disagreeing is worse than either answer alone. Validation is what tells
    // the user about the contradiction.
    const QString wrap =
        (receive || row.clampToRange) ? QString() : QObject::tr(", rolls over");
    return QObject::tr("%1   (bit %2, %3-bit %4, ×%5 %6%7%8)")
        .arg(catalog.labelFor(row.channelName))
        .arg(row.startBit)
        .arg(len)
        .arg(QLatin1String(kType[t]))
        .arg(row.dbcFactor)
        .arg(row.dbcOffset >= 0 ? QStringLiteral("+") : QString())
        .arg(row.dbcOffset)
        .arg(wrap);
}

} // namespace

SectionEditorDialog::SectionEditorDialog(Configuration *config, const CommsSection &section,
                                         int busIndex, const ConfigPatch &livePatch,
                                         int sectionIndex, QWidget *parent,
                                         ProtectedCommsProver prover, int busDataRateKbps)
    : QDialog(parent)
    , m_config(config)
    , m_section(section)
    , m_busIndex(busIndex)
    , m_busDataRateKbps(busDataRateKbps)
    , m_livePatch(livePatch)
    , m_sectionIndex(sectionIndex)
    , m_prover(std::move(prover))
    , m_tier(section.protection)
    , m_openedTier(section.protection)
{
    // Before any of it is drawn: the frame map colours signals by their index
    // in the row list, so the map and the list have to be reading the same
    // order from the first paint.
    sortSectionRows();
    setWindowTitle(tr("CAN Communications Setup — CAN %1").arg(busIndex + 1));
    // Taller than the old 560x520: the Channels tab now carries the frame
    // layout map under both panes, and a squashed map is a useless one.
    resize(720, 700);
    rememberWindowSize(this, QStringLiteral("sectionEditor")); // the default, until the user changes it

    auto *layout = new QVBoxLayout(this);
    m_tabs = new QTabWidget;
    auto *parametersPage = new QWidget;
    buildParametersTab(parametersPage);
    m_tabs->addTab(parametersPage, tr("Parameters"));
    auto *channelsPage = new QWidget;
    buildChannelsTab(channelsPage);
    m_tabs->addTab(channelsPage, m_section.isTransmit() ? tr("Transmitted Channels")
                                                        : tr("Received Channels"));
    // Always ADDED, only sometimes VISIBLE (applyDeviceKindEnablement).
    // setTabVisible hides a tab WITHOUT renumbering — the index stays claimed —
    // which is what lets the tab vanish with the Message Type combo while
    // everything that addresses tabs by index keeps working; removeTab would
    // not have that property.
    auto *crcPage = new QWidget;
    buildCrcTab(crcPage);
    m_tabs->addTab(crcPage, tr("CRC8"));
    // A transmit message's alive counter (2.1.0), the fourth tab: added always
    // and shown for a transmit message alone, as the CRC8 tab is for its type.
    auto *counterPage = new QWidget;
    buildCounterTab(counterPage);
    m_tabs->addTab(counterPage, tr("Alive Counter"));
    layout->addWidget(m_tabs);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, this, &SectionEditorDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);

    // A rename can arrive from a channel row's picker while this working copy
    // is open — see Configuration::channelRenamed. rebuildChannelList()
    // refreshes the frame layout map with it. The identifier table is left
    // alone: it shows no channel names, and rebuilding it would yank the
    // user's identifier selection back to the first row.
    connect(m_config, &Configuration::channelRenamed, this,
            [this](const QString &oldName, const QString &newName) {
                if (renameChannelRefs(m_section, oldName, newName) > 0)
                    rebuildChannelList();
            });

    onDeviceChanged();
    onMessageTypeToggled();
    rebuildChannelList();
    rebuildIdentifierTable();
    // Last word, after every other pass has had its say about the same widgets.
    updateProtectionUi();
}

void SectionEditorDialog::buildParametersTab(QWidget *page)
{
    auto *layout = new QVBoxLayout(page);

    auto *paramGroup = new QGroupBox(tr("Parameters"));
    auto *paramGrid = new QGridLayout(paramGroup);
    int r = 0;

    paramGrid->addWidget(new QLabel(tr("Name :")), r, 0);
    m_nameEdit = new QLineEdit(m_section.name);
    m_nameEdit->setPlaceholderText(tr("(automatic)"));
    // The target stores messageNameLimit() bytes of it: 17 on a CAN Triple
    // (store v18), 32 on a CAN Triple 2.0. Capped here so the field cannot hold
    // a name that would not survive a Send - before this the only sign was a
    // mapper warning at Send time, and a Get that came back with a shorter name
    // than the one on screen.
    ct::limitToUtf8Bytes(m_nameEdit, ct::messageNameLimit(m_config));
    m_nameEdit->setToolTip(
        tr("Up to %1 characters, stored on the device so a Get Configuration "
           "returns it. Accented and non-Latin characters take 2-4 bytes of the "
           "%1, so a name using them holds fewer.")
            .arg(ct::messageNameLimit(m_config)));
    paramGrid->addWidget(m_nameEdit, r, 1, 1, 3);
    ++r;

    paramGrid->addWidget(new QLabel(tr("Message Type :")), r, 0);
    m_deviceCombo = new QComboBox;
    m_deviceCombo->addItem(tr("Off"), int(SectionDevice::Off));
    m_deviceCombo->addItem(tr("Receive Message"), int(SectionDevice::ReceiveMessage));
    m_deviceCombo->addItem(tr("Transmit Message"), int(SectionDevice::TransmitMessage));
    // Next to Transmit Message, not appended after Message Relay: it IS a
    // transmit message (isTransmit() answers true) with a checksum stamped on
    // top, and the combo's order is the user's taxonomy.
    m_deviceCombo->addItem(tr("Transmit CRC8"), int(SectionDevice::TransmitCrc8));
    m_deviceCombo->addItem(tr("UDS Request"), int(SectionDevice::UdsRequest));
    m_deviceCombo->addItem(tr("Message Relay"), int(SectionDevice::MessageRelay));
    // A UDS request is a CAN Triple 2.0's (target_features.h): greyed on any
    // other target, saying why, rather than built and refused at the Send. Not
    // for a message that already is one, which a change of target leaves in
    // place for Check Channels to name.
    if (!targetHas(m_config->capacity(), TargetFeature::UdsRequests)
        && m_section.device != SectionDevice::UdsRequest) {
        const int uds = m_deviceCombo->findData(int(SectionDevice::UdsRequest));
        if (auto *model = qobject_cast<QStandardItemModel *>(m_deviceCombo->model());
            model && uds >= 0) {
            model->item(uds)->setEnabled(false);
            model->item(uds)->setToolTip(
                targetLacksText(m_config->capacity(), TargetFeature::UdsRequests));
        }
    }
    m_deviceCombo->setCurrentIndex(m_deviceCombo->findData(int(m_section.device)));
    connect(m_deviceCombo, &QComboBox::currentIndexChanged, this,
            &SectionEditorDialog::onDeviceChanged);
    paramGrid->addWidget(m_deviceCombo, r, 1, 1, 3);
    ++r;

    paramGrid->addWidget(new QLabel(tr("Alignment :")), r, 0);
    m_alignmentCombo = new QComboBox;
    m_alignmentCombo->addItem(tr("Normal (big-endian)"), int(SectionAlignment::Normal));
    m_alignmentCombo->addItem(tr("Word Swap (little-endian)"), int(SectionAlignment::WordSwap));
    m_alignmentCombo->setCurrentIndex(m_alignmentCombo->findData(int(m_section.alignment)));
    // Byte order decides which way a multi-byte field walks through the frame,
    // so the layout map has to be redrawn whenever it changes.
    connect(m_alignmentCombo, &QComboBox::currentIndexChanged, this,
            &SectionEditorDialog::refreshBitTable);
    paramGrid->addWidget(m_alignmentCombo, r, 1, 1, 3);
    ++r;

    // ---- the protection tier ----
    //
    // Three checkboxes, ONE ordered level. They are not three independent flags:
    // each tier's description contains the previous one's, so the boxes are a
    // ladder and are driven as one — see onTierBoxToggled. The v20 shape (two
    // bools plus `readOnlyComms = readOnly || protect` maintained by hand in
    // this one file) is what an ordered level replaces.
    //
    // Every tooltip says the honest strength. All three are conventions of THIS
    // APPLICATION: as of 2.3.0 the device enforces nothing whatever about
    // message protection, and a plain .ct3 is unauthenticated JSON that a text
    // editor defeats. Only a sealed .ct3s makes the bytes unreadable. The help
    // has claimed otherwise twice and must not again.
    auto *tierRow = new QHBoxLayout;
    m_readOnlyCheck = new QCheckBox(tr("Read Only"));
    m_readOnlyCheck->setToolTip(
        tr("VISIBLE to everyone, not editable. Every field of this message and of the "
           "channels it carries is shown; none of them can be changed until the box is "
           "unticked, which needs this section's own password.\n\n"
           "This is ACCIDENT PREVENTION, not security. The viewer can read the whole "
           "message and is still allowed to REMOVE it, so removing it and retyping it "
           "reproduces it without the password. Use it to stop a calibration being "
           "changed by mistake in the field — not to keep a protocol secret. For that, "
           "tick Hidden."));
    tierRow->addWidget(m_readOnlyCheck);
    m_hiddenCheck = new QCheckBox(tr("Hidden"));
    m_hiddenCheck->setToolTip(
        tr("NOT VISIBLE and not editable. Withheld: the CAN ID, frame length, byte order, "
           "timing, routing and every channel's bit layout and scaling — in the sections "
           "list, this editor, Check Channels, Monitor Channels and the Config Summary "
           "report. Channel NAMES stay visible, so the channels this message produces can "
           "still be used everywhere else.\n\n"
           "Substantively stronger than Read Only for the one reason that matters: a "
           "viewer who cannot SEE the message cannot retype it, so removing it destroys "
           "rather than reveals.\n\n"
           "Unticking needs this section's own password. Not encryption — a saved .ct3 "
           "still contains every one of those fields in clear text, and any other serial "
           "tool reads them straight off the device. Only File > Save Secure Config… "
           "(.ct3s) makes the bytes themselves unreadable."));
    tierRow->addWidget(m_hiddenCheck);
    m_protectCheck = new QCheckBox(tr("Protect Communication"));
    m_protectCheck->setToolTip(
        tr("Hidden, plus one thing more: a configuration containing a message marked this "
           "way can only be SENT to a device that holds the matching Protected Comms "
           "password. The check runs at Send, against the connected unit — ticking the box "
           "itself needs only a Message Password, so the tier can be set up offline.\n\n"
           "Opening an existing Protected message still needs its Message Password AND the "
           "Protected Comms password confirmed by a connected device — both, not "
           "either.\n\n"
           "That send gate is the difference between this and Hidden. What is withheld on "
           "screen, and from whom, is identical."));
    tierRow->addWidget(m_protectCheck);
    tierRow->addStretch();
    paramGrid->addLayout(tierRow, r, 0, 1, 4);
    ++r;

    // One handler, three boxes, and the level is recomputed from scratch each
    // time. Connecting three lambdas that each tried to keep the other two
    // consistent is the shape that produced the invariant this replaces.
    connect(m_readOnlyCheck, &QCheckBox::toggled, this,
            [this](bool on) { onTierBoxToggled(CommsProtection::ReadOnly, on); });
    connect(m_hiddenCheck, &QCheckBox::toggled, this,
            [this](bool on) { onTierBoxToggled(CommsProtection::Hidden, on); });
    connect(m_protectCheck, &QCheckBox::toggled, this,
            [this](bool on) { onTierBoxToggled(CommsProtection::Protected, on); });

    // NO MESSAGE PASSWORD FIELD. The password is asked for at the moment it is
    // needed and at no other time: when a marking is taken, and again when one
    // is released. A permanent field invited a different mental model - that the
    // password is a property of the message you edit alongside its byte order -
    // when it is really the price of a specific act, and it left "(unchanged -
    // type to replace)" sitting on screen as the answer to a question nobody had
    // asked. What the dialog carries instead is m_pendingKey: the key chosen
    // through a prompt during this visit, applied by syncParametersFromUi.

    // What the CURRENT tier actually means, in one line under the boxes, so the
    // answer to "why is everything greyed out?" is on screen rather than in a
    // tooltip nobody hovers. updateProtectionUi writes it.
    m_protectionNote = new QLabel;
    m_protectionNote->setWordWrap(true);
    m_protectionNote->setStyleSheet(QStringLiteral("color: gray;"));
    paramGrid->addWidget(m_protectionNote, r, 0, 1, 4);
    ++r;

    paramGrid->addWidget(new QLabel(tr("Receive Timeout :")), r, 0);
    m_timeoutSpin = new ct::HexSpinBox;
    m_timeoutSpin->setRange(0, 60000);
    m_timeoutSpin->setSuffix(tr(" ms"));
    m_timeoutSpin->setValue(m_section.receiveTimeoutMs);
    paramGrid->addWidget(m_timeoutSpin, r, 1);
    m_defaultTimeoutCheck = new QCheckBox(tr("Default value on timeout"));
    m_defaultTimeoutCheck->setChecked(m_section.defaultValueOnTimeout);
    paramGrid->addWidget(m_defaultTimeoutCheck, r, 2, 1, 2);
    ++r;

    layout->addWidget(paramGroup);

    auto *canGroup = new QGroupBox(tr("CAN Settings"));
    auto *canGrid = new QGridLayout(canGroup);
    r = 0;

    canGrid->addWidget(new QLabel(tr("Address Format :")), r, 0);
    m_standardRadio = new QRadioButton(tr("Standard"));
    m_extendedRadio = new QRadioButton(tr("Extended"));
    // Both radio pairs share the same parent widget; without explicit button
    // groups Qt would make all four mutually exclusive.
    auto *addressGroup = new QButtonGroup(this);
    addressGroup->addButton(m_standardRadio);
    addressGroup->addButton(m_extendedRadio);
    m_standardRadio->setChecked(!m_section.extended);
    m_extendedRadio->setChecked(m_section.extended);
    auto *radioRow = new QHBoxLayout;
    radioRow->addWidget(m_standardRadio);
    radioRow->addWidget(m_extendedRadio);
    radioRow->addSpacing(16);
    m_fdCheck = new QCheckBox(tr("CAN FD frame"));
    // New FD framing is offered only when the bus itself runs CAN FD (FD Data
    // rate set in Connections > Communications). But a section that is ALREADY
    // FD stays editable — otherwise an FD message reconstructed on a
    // classic-assumed bus (or after the bus's FD rate is cleared) could not be
    // opened at all: its 12–64 byte length would fail the classic-length check
    // with the FD box locked off. In that case the box is enabled and checked
    // so the user can keep FD or deliberately convert the section to classic.
    // From the caller's working copy when supplied (see the constructor
    // comment): the Communications dialog commits its bus tabs on OK, so the
    // config's own value is one whole dialog-visit stale.
    const bool busHasFd = m_busDataRateKbps >= 0
                              ? m_busDataRateKbps > 0
                              : (m_busIndex >= 0 && m_busIndex < 3
                                 && m_config->bus[m_busIndex].dataRateKbps > 0);
    m_fdAllowed = busHasFd || m_section.fd;
    m_fdCheck->setChecked(m_section.fd);
    m_fdCheck->setEnabled(m_fdAllowed);
    const bool allowFd = m_fdAllowed;
    m_fdCheck->setToolTip(allowFd
        ? tr("Allows message lengths 12, 16, 20, 24, 32, 48 and 64 bytes")
        : tr("Set an FD Data rate for this bus (Connections > Communications) to "
             "enable CAN FD frames"));
    // FD decides how long a received frame can be, and so how many bytes the
    // layout map draws for a receive message.
    connect(m_fdCheck, &QCheckBox::toggled, this, &SectionEditorDialog::refreshBitTable);
    radioRow->addWidget(m_fdCheck);
    // THE BIT RATE SWITCH, beside it (Mitch, 2026-10-08), on Transmit Message and
    // Transmit CRC8: live while CAN FD frame is ticked, where the target sends
    // CAN FD without it. Elsewhere it shows what the frame will do.
    m_brsCheck = new QCheckBox(tr("BRS"));
    m_brsAllowed = m_config->capacity().brsPerMessage();
    m_brsChoice = m_section.brs;
    m_brsCheck->setToolTip(
        m_brsAllowed
            ? tr("Bit Rate Switch: the frame's data goes at the bus's FD data rate. Untick to "
                 "send the whole frame at the base rate.")
            : tr("Bit Rate Switch. This target firmware switches the bit rate on every CAN FD "
                 "frame. ")
                  + targetLacksText(m_config->capacity(), TargetFeature::BrsPerMessage));
    // The user's choice only: updateBrsCheck sets the box with its signals blocked.
    connect(m_brsCheck, &QCheckBox::toggled, this, [this](bool on) { m_brsChoice = on; });
    connect(m_fdCheck, &QCheckBox::toggled, this,
            [this]() { updateBrsCheck(protocolFieldsEnabled()); });
    radioRow->addWidget(m_brsCheck);
    radioRow->addStretch();
    canGrid->addLayout(radioRow, r, 1, 1, 3);
    connect(m_extendedRadio, &QRadioButton::toggled, this, [this]() {
        reformatAddress();
        onAddressEdited();
        reformatBitmask();
    });
    ++r;

    m_addressLabel = new QLabel(tr("Base Address :"));
    canGrid->addWidget(m_addressLabel, r, 0);
    m_addressEdit = new QLineEdit;
    m_addressEdit->setValidator(new QRegularExpressionValidator(
        QRegularExpression(QStringLiteral("(0[xX])?[0-9A-Fa-f]{1,8}")), this));
    connect(m_addressEdit, &QLineEdit::textChanged, this, &SectionEditorDialog::onAddressEdited);
    connect(m_addressEdit, &QLineEdit::editingFinished, this,
            &SectionEditorDialog::reformatAddress);
    canGrid->addWidget(m_addressEdit, r, 1);
    m_addressDecLabel = new QLabel;
    canGrid->addWidget(m_addressDecLabel, r, 2, 1, 2);
    ++r;

    m_lengthLabel = new QLabel(tr("Message Length :"));
    canGrid->addWidget(m_lengthLabel, r, 0);
    m_lengthEdit = new QLineEdit(QString::number(m_section.messageLengthBytes));
    m_lengthEdit->setValidator(new QRegularExpressionValidator(
        QRegularExpression(QStringLiteral("[0-9]{1,4}|0[xX][0-9A-Fa-f]{1,3}")), this));
    // Live, per keystroke: the layout map is how you judge whether a length is
    // the right one, so it has to follow the field as it is typed.
    connect(m_lengthEdit, &QLineEdit::textChanged, this, &SectionEditorDialog::refreshBitTable);
    canGrid->addWidget(m_lengthEdit, r, 1);
    m_lengthUnitLabel = new QLabel(tr("bytes"));
    canGrid->addWidget(m_lengthUnitLabel, r, 2);
    ++r;

    reformatAddress();

    canGrid->addWidget(new QLabel(tr("Transmission :")), r, 0);
    m_cyclicRadio = new QRadioButton(tr("Cyclic"));
    m_triggeredRadio = new QRadioButton(tr("Triggered"));
    // Sent only when the device script calls send() on it (Calculations >
    // Device Script): never on a period or a condition of its own.
    m_scriptRadio = new QRadioButton(tr("Device Script"));
    m_scriptRadio->setToolTip(
        targetHas(m_config->capacity(), TargetFeature::ScriptFrames)
            ? tr("Sent only when the device script sends it - send() in Lua - and never on a "
                 "period or a condition of its own.")
            : targetLacksText(m_config->capacity(), TargetFeature::ScriptFrames));
    // The gateway's transmission modes (a CAN Triple 2.0 from 2.1.0): greyed on
    // any other target with the reason as their tooltip, unless the message
    // already uses one, which a change of target leaves for Check Channels.
    const bool txModes = targetHas(m_config->capacity(), TargetFeature::TxModes);
    const QString lacksModes = targetLacksText(m_config->capacity(), TargetFeature::TxModes);
    using Mode = CommsSection::TxMode;
    m_onChangeRadio = new QRadioButton(tr("On Change"));
    m_onChangeRadio->setToolTip(
        txModes ? tr("Sent when what its frames carry changes — no sooner than its Gap after "
                     "the last — and, with Heartbeat ticked, every period whatever they carry. "
                     "The first frame goes at once.")
                : lacksModes);
    m_onEventRadio = new QRadioButton(tr("On Event"));
    m_onEventRadio->setToolTip(
        txModes ? tr("Sent when a User Condition becomes true: its Frames, its Gap apart. A "
                     "condition that stays true sends no more until it has been false again.")
                : lacksModes);
    m_onReceiptRadio = new QRadioButton(tr("On Receipt"));
    m_onReceiptRadio->setToolTip(
        txModes ? tr("Sent each time a received message's frame arrives, at once: the bytes "
                     "as received, with this message's channels packed over them, on this "
                     "bus and identifier. Forward and modify.")
                : lacksModes);
    // A diagnostic answer (2.1.0): sent when a scan tool or a tester asks.
    m_onRequestRadio = new QRadioButton(tr("On Request"));
    m_onRequestRadio->setToolTip(
        targetHas(m_config->capacity(), TargetFeature::DiagResponder)
            ? tr("Sent as an ECU's answer to a diagnostic request - an OBD-II PID, a UDS "
                 "identifier - when it arrives, and never otherwise. The request and the "
                 "answer's first bytes are set below; the message's channels follow them.")
            : targetLacksText(m_config->capacity(), TargetFeature::DiagResponder));
    auto *transmissionGroup = new QButtonGroup(this);
    transmissionGroup->addButton(m_cyclicRadio);
    transmissionGroup->addButton(m_triggeredRadio);
    transmissionGroup->addButton(m_onChangeRadio);
    transmissionGroup->addButton(m_onEventRadio);
    transmissionGroup->addButton(m_onReceiptRadio);
    transmissionGroup->addButton(m_onRequestRadio);
    transmissionGroup->addButton(m_scriptRadio);
    const bool standard = m_section.txMode == Mode::Standard;
    m_cyclicRadio->setChecked(standard && m_section.cyclic && !m_section.scriptSent);
    m_triggeredRadio->setChecked(standard && !m_section.cyclic && !m_section.scriptSent);
    m_onChangeRadio->setChecked(m_section.txMode == Mode::OnChange);
    m_onEventRadio->setChecked(m_section.txMode == Mode::OnEvent);
    m_onReceiptRadio->setChecked(m_section.txMode == Mode::OnReceipt);
    m_onRequestRadio->setChecked(m_section.txMode == Mode::OnRequest);
    m_scriptRadio->setChecked(standard && m_section.scriptSent);
    auto *txRow = new QHBoxLayout;
    for (QRadioButton *radio : {m_cyclicRadio, m_triggeredRadio, m_onChangeRadio, m_onEventRadio,
                                m_onReceiptRadio, m_onRequestRadio, m_scriptRadio})
        txRow->addWidget(radio);
    txRow->addStretch();
    canGrid->addLayout(txRow, r, 1, 1, 3);
    ++r;

    m_rateLabel = new QLabel(tr("Transmit Rate :"));
    canGrid->addWidget(m_rateLabel, r, 0);
    m_rateCombo = new QComboBox;
    // ANY RATE OR PERIOD (Manager 1.3.0): the presets, or one typed — "12.5 Hz",
    // "40 ms". The unit keeps a period that is not a whole number of its 5 ms
    // slots on average. 200 Hz is the ceiling: the device's transmit scheduler
    // runs 5 ms slots (engine_core.c ENGINE_TX_SERVICE_MS), so that is the
    // fastest period it can honour rather than merely accept.
    m_rateCombo->setEditable(true);
    m_rateCombo->setInsertPolicy(QComboBox::NoInsert);
    for (int hz : {1, 2, 5, 10, 20, 50, 100, 200})
        m_rateCombo->addItem(tr("%1 Hz").arg(hz), hz);
    m_rateCombo->lineEdit()->setValidator(new QRegularExpressionValidator(
        QRegularExpression(QStringLiteral("[0-9]{1,5}(\\.[0-9]{1,3})?\\s*([Hh][Zz]?|[Mm][Ss]?)?")),
        this));
    // A Get's exact period, or a rate outside the presets, shown as it is rather
    // than snapped to the nearest preset.
    m_rateCombo->setCurrentText(rateText(m_section.transmitRateHz, m_section.transmitPeriodMs));
    m_rateCombo->setToolTip(
        tr("How often the message is sent: a rate (\"50 Hz\", \"12.5 Hz\") or a period "
           "(\"40 ms\"), 5 ms to 65,535 ms. The unit runs its transmit slots every 5 ms and "
           "keeps any other period on average."));
    canGrid->addWidget(m_rateCombo, r, 1);
    // On Change: a frame every period whatever it carries (its heartbeat).
    m_heartbeatCheck = new QCheckBox(tr("Heartbeat"));
    m_heartbeatCheck->setChecked(m_section.txHeartbeat);
    m_heartbeatCheck->setToolTip(
        tr("Also send it every period whatever it carries, so a receiver that times out "
           "messages hears it while nothing changes. Unticked: only on a change."));
    connect(m_heartbeatCheck, &QCheckBox::toggled, this,
            [this]() { updateTriggerControls(); });
    canGrid->addWidget(m_heartbeatCheck, r, 2);
    ++r;

    // Triggered transmit. A combo listing the document's User Conditions rather
    // than the channel picker, because the requirement is literally "only User
    // Conditions": the picker offers the whole catalogue by design and has no
    // filter, and adding one would put a New Channel… button in front of a
    // choice where creating a channel means nothing.
    //
    // The value stored is the condition's OUTPUT CHANNEL — see CommsSection —
    // so the combo's userData is a channel name, not a row index.
    m_txConditionLabel = new QLabel(tr("Transmit Condition :"));
    canGrid->addWidget(m_txConditionLabel, r, 0);
    m_txConditionCombo = new QComboBox;
    for (int i = 0; i < m_config->conditionRows.size(); ++i) {
        const ct::ConditionRow &c = m_config->conditionRows[i];
        if (!c.active || c.outputChannel.isEmpty())
            continue;
        m_txConditionCombo->addItem(tr("%1 — %2").arg(i + 1).arg(
                                        m_config->catalog().labelFor(c.outputChannel)),
                                    c.outputChannel);
    }
    // A condition this document no longer has — deleted since, or a Get from a
    // device whose conditions this build could not name. Kept as a selectable
    // entry rather than silently dropped: losing it here would quietly rewrite
    // the section to a different trigger the next time anyone opened it, and
    // validation is where a dangling reference should be reported.
    if (!m_section.transmitCondition.isEmpty()
        && m_txConditionCombo->findData(m_section.transmitCondition) < 0)
        m_txConditionCombo->addItem(tr("%1 (missing)").arg(m_section.transmitCondition),
                                    m_section.transmitCondition);
    if (m_txConditionCombo->count() == 0)
        m_txConditionCombo->addItem(tr("(no User Conditions defined)"), QString());
    m_txConditionCombo->setCurrentIndex(
        qMax(0, m_txConditionCombo->findData(m_section.transmitCondition)));
    canGrid->addWidget(m_txConditionCombo, r, 1, 1, 3);
    ++r;

    // On Receipt: the received message it forwards — every receive message of
    // the document, any bus — by bus and name, as a condition's message terms
    // name one. userData "bus|name".
    m_txSourceLabel = new QLabel(tr("Received Message :"));
    canGrid->addWidget(m_txSourceLabel, r, 0);
    m_txSourceCombo = new QComboBox;
    {
        // The buses as the Communications dialog has them now, this section
        // included (liveView), not as last committed.
        Configuration live;
        m_config->buildLiveView(live, liveView());
        for (int b = 0; b < 3; ++b)
            for (const CommsSection &c : live.bus[b].sections)
                if (c.isReceive() && !c.name.trimmed().isEmpty())
                    m_txSourceCombo->addItem(tr("CAN %1 · %2").arg(b + 1).arg(c.name),
                                             QStringLiteral("%1|%2").arg(b + 1).arg(c.name));
    }
    {
        const QString key =
            QStringLiteral("%1|%2").arg(m_section.txSourceBus).arg(m_section.txSourceMessage);
        if (!m_section.txSourceMessage.isEmpty() && m_txSourceCombo->findData(key) < 0)
            m_txSourceCombo->addItem(tr("CAN %1 · %2 (missing)")
                                         .arg(m_section.txSourceBus)
                                         .arg(m_section.txSourceMessage),
                                     key);
        if (m_txSourceCombo->count() == 0)
            m_txSourceCombo->addItem(tr("(no receive messages defined)"), QString());
        m_txSourceCombo->setCurrentIndex(qMax(0, m_txSourceCombo->findData(key)));
    }
    canGrid->addWidget(m_txSourceCombo, r, 1, 1, 2);
    m_txKeepLengthCheck = new QCheckBox(tr("Keep its length"));
    m_txKeepLengthCheck->setChecked(m_section.txKeepLength);
    m_txKeepLengthCheck->setToolTip(
        tr("Send each frame as long as the one received, rather than this message's Message "
           "Length. A frame of more than 8 bytes goes as CAN FD."));
    canGrid->addWidget(m_txKeepLengthCheck, r, 3);
    ++r;

    // The gap: On Change's and On Receipt's least time between frames, On
    // Event's time between an event's frames.
    m_txGapLabel = new QLabel(tr("Gap :"));
    canGrid->addWidget(m_txGapLabel, r, 0);
    m_txGapSpin = new QSpinBox;
    m_txGapSpin->setRange(0, 65535);
    m_txGapSpin->setSuffix(tr(" ms"));
    m_txGapSpin->setValue(m_section.txGapMs);
    canGrid->addWidget(m_txGapSpin, r, 1);
    m_txRepeatsLabel = new QLabel(tr("Frames :"));
    canGrid->addWidget(m_txRepeatsLabel, r, 2);
    m_txRepeatsSpin = new QSpinBox;
    m_txRepeatsSpin->setRange(1, 255);
    m_txRepeatsSpin->setValue(m_section.txRepeats);
    m_txRepeatsSpin->setToolTip(tr("How many frames each event sends, a Gap apart."));
    canGrid->addWidget(m_txRepeatsSpin, r, 3);
    ++r;

    // A RECEIVED IDENTIFIER'S MASK (2.1.0): a receive message's. Every frame
    // whose identifier matches the Base Address where the mask has a 1, where
    // no receive message has it exactly.
    m_rxMaskCheck = new QCheckBox(tr("Identifier Mask :"));
    m_rxMaskCheck->setChecked(m_section.rxMasked);
    const bool rxMask = targetHas(m_config->capacity(), TargetFeature::RxIdMask);
    m_rxMaskCheck->setToolTip(
        rxMask ? tr("Receive every identifier that matches the Base Address where the mask has "
                    "a 1 — a J1939 parameter group from any source is 0x03FFFF00 — wherever no "
                    "receive message has the identifier exactly.")
               : targetLacksText(m_config->capacity(), TargetFeature::RxIdMask));
    canGrid->addWidget(m_rxMaskCheck, r, 0);
    m_rxMaskEdit = new QLineEdit(
        QStringLiteral("0x%1").arg(QString::number(m_section.rxIdMask, 16).toUpper()));
    m_rxMaskEdit->setValidator(new QRegularExpressionValidator(
        QRegularExpression(QStringLiteral("(0[xX])?[0-9A-Fa-f]{1,8}")), this));
    canGrid->addWidget(m_rxMaskEdit, r, 1);
    connect(m_rxMaskCheck, &QCheckBox::toggled, this,
            [this]() { updateRxMaskControls(protocolFieldsEnabled()); });
    ++r;
    m_rxIdChannelLabel = new QLabel(tr("Identifier Channel :"));
    canGrid->addWidget(m_rxIdChannelLabel, r, 0);
    m_rxIdChannelEdit = new QLineEdit;
    m_rxIdChannelEdit->setReadOnly(true);
    ct::setChannelField(m_rxIdChannelEdit, m_section.rxIdChannel, m_config->catalog());
    m_rxIdChannelEdit->setToolTip(
        tr("Optional: told the identifier each frame came with — the bits the mask leaves "
           "free, gathered low to high (a J1939 frame's source address in the low 8 bits) — "
           "before the frame's channels are worked out."));
    canGrid->addWidget(m_rxIdChannelEdit, r, 1, 1, 2);
    m_rxIdChannelButton = new QPushButton(tr("Select…"));
    connect(m_rxIdChannelButton, &QPushButton::clicked, this,
            &SectionEditorDialog::onSelectRxIdChannel);
    canGrid->addWidget(m_rxIdChannelButton, r, 3);
    ++r;

    for (QRadioButton *radio : {m_triggeredRadio, m_onChangeRadio, m_onEventRadio,
                                m_onReceiptRadio, m_onRequestRadio, m_scriptRadio})
        connect(radio, &QRadioButton::toggled, this, &SectionEditorDialog::updateTriggerControls);

    // Compound transmit cadence: Batch (all variants each period) vs Sequential
    // (one variant per period, round-robin). Shown only for compound transmit.
    m_txModeLabel = new QLabel(tr("Transmit Mode :"));
    canGrid->addWidget(m_txModeLabel, r, 0);
    m_txModeCombo = new QComboBox;
    m_txModeCombo->addItem(tr("Batch (all IDs each period)"), int(CompoundTxMode::Batch));
    m_txModeCombo->addItem(tr("Sequential (one ID per period, round-robin)"),
                           int(CompoundTxMode::Sequential));
    m_txModeCombo->setCurrentIndex(qMax(0, m_txModeCombo->findData(int(m_section.compoundTxMode))));
    canGrid->addWidget(m_txModeCombo, r, 1, 1, 3);
    ++r;

    layout->addWidget(canGroup);

    // ---- UDS Request (SectionDevice::UdsRequest; a CAN Triple 2.0 from
    // firmware 2.0.4). The request's identifier is the Base Address above,
    // relabelled Request ID, and its timing the Cyclic / Triggered and Transmit
    // Rate controls; Message Length, relabelled Response Length, is the bytes
    // of the response the Received Channels decode. This group is the rest.
    // Built for every section and shown for a UDS Request (updateUdsControls),
    // as the relay group is.
    m_udsGroup = new QGroupBox(tr("UDS Request"));
    auto *udsGrid = new QGridLayout(m_udsGroup);
    int ur = 0;
    udsGrid->addWidget(new QLabel(tr("Response ID :")), ur, 0);
    m_udsResponseEdit = new QLineEdit(
        QStringLiteral("0x%1").arg(QString::number(m_section.udsResponseAddress, 16).toUpper()));
    m_udsResponseEdit->setValidator(new QRegularExpressionValidator(
        QRegularExpression(QStringLiteral("(0[xX])?[0-9A-Fa-f]{1,8}")), this));
    m_udsResponseEdit->setToolTip(
        tr("The identifier the ECU answers on (0x7E8 for a request on 0x7E0). Its frames are "
           "reassembled into the response the Received Channels decode."));
    udsGrid->addWidget(m_udsResponseEdit, ur, 1);
    m_udsAwaitCheck = new QCheckBox(tr("Await a response"));
    m_udsAwaitCheck->setChecked(m_section.udsAwaitResponse);
    m_udsAwaitCheck->setToolTip(tr("Untick for a request that is not answered, such as Tester "
                                   "Present with its positive response suppressed (3E 80)."));
    udsGrid->addWidget(m_udsAwaitCheck, ur, 2, 1, 2);
    ++ur;
    udsGrid->addWidget(new QLabel(tr("Request :")), ur, 0);
    m_udsRequestEdit = new QLineEdit(udsHexText(m_section.udsRequest));
    m_udsRequestEdit->setPlaceholderText(QStringLiteral("22 F1 90"));
    m_udsRequestEdit->setToolTip(
        tr("The request's bytes in hex, the service first: 22 F1 90 reads identifier F190, "
           "2E F1 90 … writes it, 19 02 FF reads DTCs, 3E 80 is Tester Present. Up to 64 "
           "bytes; more than 7 go as a multi-frame request."));
    udsGrid->addWidget(m_udsRequestEdit, ur, 1, 1, 3);
    ++ur;
    udsGrid->addWidget(new QLabel(tr("Response Timeout :")), ur, 0);
    m_udsTimeoutSpin = new QSpinBox;
    m_udsTimeoutSpin->setRange(1, 65535);
    m_udsTimeoutSpin->setSuffix(tr(" ms"));
    m_udsTimeoutSpin->setValue(m_section.udsTimeoutMs);
    m_udsTimeoutSpin->setToolTip(tr("How long the unit waits for the response (P2)."));
    udsGrid->addWidget(m_udsTimeoutSpin, ur, 1);
    udsGrid->addWidget(new QLabel(tr("After Response Pending :")), ur, 2);
    m_udsPendingSpin = new QSpinBox;
    m_udsPendingSpin->setRange(1, 65535);
    m_udsPendingSpin->setSuffix(tr(" ms"));
    m_udsPendingSpin->setValue(m_section.udsPendingMs);
    m_udsPendingSpin->setToolTip(
        tr("How long the unit waits after the ECU answers 7F xx 78, response pending (P2*)."));
    udsGrid->addWidget(m_udsPendingSpin, ur, 3);
    ++ur;
    udsGrid->addWidget(new QLabel(tr("Padding :")), ur, 0);
    m_udsPadCombo = new QComboBox;
    for (int pad : {0x00, 0x55, 0xAA, 0xFF})
        m_udsPadCombo->addItem(padByteText(pad), pad);
    m_udsPadCombo->addItem(tr("None"), -1);
    if (m_udsPadCombo->findData(m_section.udsPadByte) < 0)
        m_udsPadCombo->addItem(padByteText(m_section.udsPadByte), m_section.udsPadByte);
    m_udsPadCombo->setCurrentIndex(m_udsPadCombo->findData(m_section.udsPadByte));
    m_udsPadCombo->setToolTip(tr("Every frame of the request and the unit's flow control is "
                                 "padded to 8 bytes with this byte, as most ECUs expect."));
    udsGrid->addWidget(m_udsPadCombo, ur, 1);
    udsGrid->addWidget(new QLabel(tr("Flow Control :")), ur, 2);
    auto *fcRow = new QHBoxLayout;
    m_udsBlockSpin = new QSpinBox;
    m_udsBlockSpin->setRange(0, 255);
    m_udsBlockSpin->setPrefix(tr("block size "));
    m_udsBlockSpin->setSpecialValueText(tr("block size all"));
    m_udsBlockSpin->setValue(m_section.udsBlockSize);
    m_udsBlockSpin->setToolTip(tr("For a multi-frame response: how many consecutive frames the "
                                  "ECU may send before the unit's next flow control (0: all)."));
    fcRow->addWidget(m_udsBlockSpin);
    m_udsStMinSpin = new QSpinBox;
    m_udsStMinSpin->setRange(0, 127);
    m_udsStMinSpin->setPrefix(tr("STmin "));
    m_udsStMinSpin->setSuffix(tr(" ms"));
    m_udsStMinSpin->setValue(m_section.udsStMin);
    m_udsStMinSpin->setToolTip(tr("The gap the unit asks the ECU to keep between its "
                                  "consecutive frames."));
    fcRow->addWidget(m_udsStMinSpin);
    udsGrid->addLayout(fcRow, ur, 3);
    ++ur;
    udsGrid->addWidget(new QLabel(tr("Result Channel :")), ur, 0);
    m_udsResultEdit = new QLineEdit;
    m_udsResultEdit->setReadOnly(true);
    ct::setChannelField(m_udsResultEdit, m_section.udsResultChannel, m_config->catalog());
    m_udsResultEdit->setToolTip(tr("Told how each request ended: 0 a positive response, 1 to 255 "
                                   "a negative response's code, 256 no response in time, 257 a "
                                   "transport fault. Optional."));
    udsGrid->addWidget(m_udsResultEdit, ur, 1, 1, 2);
    m_udsResultButton = new QPushButton(tr("Select…"));
    connect(m_udsResultButton, &QPushButton::clicked, this,
            &SectionEditorDialog::onSelectUdsResultChannel);
    udsGrid->addWidget(m_udsResultButton, ur, 3);
    ++ur;
    // Channels over the request's bytes (2.1.0): live data in the request.
    udsGrid->addWidget(new QLabel(tr("Request Channels :")), ur, 0, Qt::AlignTop);
    m_udsRequestRowsList = new QListWidget;
    m_udsRequestRowsList->setObjectName(QStringLiteral("udsRequestRows"));
    m_udsRequestRowsList->setMaximumHeight(72);
    m_udsRequestRowsList->setToolTip(
        targetHas(m_config->capacity(), TargetFeature::UdsRequestChannels)
            ? tr("Channels packed over the request's bytes each time it goes, laid out as a "
                 "transmit message's: the value a 2E F1 90 writes, the key a 27 02 sends. The "
                 "request's own bytes stay wherever no channel falls.")
            : targetLacksText(m_config->capacity(), TargetFeature::UdsRequestChannels));
    udsGrid->addWidget(m_udsRequestRowsList, ur, 1, 1, 2);
    auto *requestRowButtons = new QVBoxLayout;
    m_udsRequestAdd = new QPushButton(tr("Add…"));
    m_udsRequestAdd->setObjectName(QStringLiteral("udsRequestAdd"));
    m_udsRequestChange = new QPushButton(tr("Change…"));
    m_udsRequestChange->setObjectName(QStringLiteral("udsRequestChange"));
    m_udsRequestRemove = new QPushButton(tr("Remove"));
    m_udsRequestRemove->setObjectName(QStringLiteral("udsRequestRemove"));
    for (QPushButton *b : {m_udsRequestAdd, m_udsRequestChange, m_udsRequestRemove})
        requestRowButtons->addWidget(b);
    connect(m_udsRequestAdd, &QPushButton::clicked, this, &SectionEditorDialog::onAddUdsRequestRow);
    connect(m_udsRequestChange, &QPushButton::clicked, this,
            &SectionEditorDialog::onChangeUdsRequestRow);
    connect(m_udsRequestRemove, &QPushButton::clicked, this,
            &SectionEditorDialog::onRemoveUdsRequestRow);
    connect(m_udsRequestRowsList, &QListWidget::itemDoubleClicked, this,
            &SectionEditorDialog::onChangeUdsRequestRow);
    udsGrid->addLayout(requestRowButtons, ur, 3);
    rebuildUdsRequestRows();
    layout->addWidget(m_udsGroup);

    // ---- Diagnostic Answer (TxMode::OnRequest; a CAN Triple 2.0 from firmware
    // 2.1.0). The answer's identifier is the Base Address above, relabelled
    // Answer ID, and Message Length, relabelled Channel Bytes, the bytes of
    // channels after the fixed ones. Built for every section and shown for an
    // On Request one (updateDiagControls), as the UDS group is.
    m_diagGroup = new QGroupBox(tr("Diagnostic Answer"));
    auto *diagGrid = new QGridLayout(m_diagGroup);
    int dr = 0;
    const auto idText = [](quint32 id) {
        return QStringLiteral("0x%1").arg(QString::number(id, 16).toUpper());
    };
    diagGrid->addWidget(new QLabel(tr("Request ID :")), dr, 0);
    m_diagAddressEdit = new QLineEdit(idText(m_section.diagRequestAddress));
    m_diagAddressEdit->setValidator(new QRegularExpressionValidator(
        QRegularExpression(QStringLiteral("(0[xX])?[0-9A-Fa-f]{1,8}")), this));
    m_diagAddressEdit->setToolTip(
        tr("The ECU's own (physical) request address: 0x7E0 for the engine, 0x18DA10F1 in 29 "
           "bits. A tester's flow control for a long answer arrives on it too."));
    diagGrid->addWidget(m_diagAddressEdit, dr, 1);
    m_diagFunctionalCheck = new QCheckBox(tr("Functional ID :"));
    m_diagFunctionalCheck->setChecked(m_section.diagFunctional);
    m_diagFunctionalCheck->setToolTip(
        tr("Also answer on the address every ECU listens on: 0x7DF, or 0x18DB33F1 in 29 bits. "
           "Most OBD-II scan tools ask there first."));
    diagGrid->addWidget(m_diagFunctionalCheck, dr, 2);
    m_diagFunctionalEdit = new QLineEdit(idText(m_section.diagFunctionalAddress));
    m_diagFunctionalEdit->setValidator(new QRegularExpressionValidator(
        QRegularExpression(QStringLiteral("(0[xX])?[0-9A-Fa-f]{1,8}")), this));
    diagGrid->addWidget(m_diagFunctionalEdit, dr, 3);
    connect(m_diagFunctionalCheck, &QCheckBox::toggled, this,
            [this]() { updateDiagControls(protocolFieldsEnabled()); });
    ++dr;
    diagGrid->addWidget(new QLabel(tr("Request :")), dr, 0);
    m_diagRequestEdit = new QLineEdit(udsHexText(m_section.diagRequest));
    m_diagRequestEdit->setPlaceholderText(QStringLiteral("01 0C"));
    m_diagRequestEdit->setToolTip(
        tr("What a request must be, exactly, in hex, the service first: 01 0C asks for the "
           "engine speed (OBD-II mode 01, PID 0C), 09 02 for the VIN, 22 F1 90 reads "
           "identifier F190. 1 to 7 bytes."));
    diagGrid->addWidget(m_diagRequestEdit, dr, 1, 1, 3);
    ++dr;
    diagGrid->addWidget(new QLabel(tr("Answer Begins :")), dr, 0);
    m_diagFixedEdit = new QLineEdit(udsHexText(m_section.diagFixed));
    m_diagFixedEdit->setPlaceholderText(QStringLiteral("41 0C"));
    m_diagFixedEdit->setToolTip(
        tr("The answer's fixed bytes, before its channels: 41 0C for 01 0C (the service plus "
           "0x40, then the PID), 49 02 01 and the VIN's 17 characters for 09 02, 62 F1 90 for "
           "22 F1 90."));
    diagGrid->addWidget(m_diagFixedEdit, dr, 1, 1, 2);
    m_diagUsualButton = new QPushButton(tr("Usual"));
    m_diagUsualButton->setToolTip(
        tr("The usual positive answer's beginning: the request's service plus 0x40, then the "
           "rest of the request (41 0C for 01 0C)."));
    connect(m_diagUsualButton, &QPushButton::clicked, this, [this]() {
        bool ok = false;
        QByteArray bytes = udsParseHex(m_diagRequestEdit->text(), &ok);
        if (!ok || bytes.isEmpty())
            return;
        bytes[0] = char(quint8(quint8(bytes[0]) + 0x40u));
        m_diagFixedEdit->setText(udsHexText(bytes));
    });
    diagGrid->addWidget(m_diagUsualButton, dr, 3);
    ++dr;
    diagGrid->addWidget(new QLabel(tr("Padding :")), dr, 0);
    m_diagPadCombo = new QComboBox;
    for (int pad : {0x00, 0x55, 0xAA, 0xCC, 0xFF})
        m_diagPadCombo->addItem(padByteText(pad), pad);
    m_diagPadCombo->addItem(tr("None"), -1);
    if (m_diagPadCombo->findData(m_section.diagPadByte) < 0)
        m_diagPadCombo->addItem(padByteText(m_section.diagPadByte), m_section.diagPadByte);
    m_diagPadCombo->setCurrentIndex(m_diagPadCombo->findData(m_section.diagPadByte));
    m_diagPadCombo->setToolTip(tr("Every frame of the answer is padded to 8 bytes with this "
                                  "byte, as most testers expect."));
    diagGrid->addWidget(m_diagPadCombo, dr, 1);
    ++dr;
    diagGrid->addWidget(new QLabel(tr("Answers Channel :")), dr, 0);
    m_diagCountEdit = new QLineEdit;
    m_diagCountEdit->setReadOnly(true);
    ct::setChannelField(m_diagCountEdit, m_section.diagCountChannel, m_config->catalog());
    m_diagCountEdit->setToolTip(tr("Optional: counted up by one each time the unit answers."));
    diagGrid->addWidget(m_diagCountEdit, dr, 1, 1, 2);
    m_diagCountButton = new QPushButton(tr("Select…"));
    connect(m_diagCountButton, &QPushButton::clicked, this,
            &SectionEditorDialog::onSelectDiagCountChannel);
    diagGrid->addWidget(m_diagCountButton, dr, 3);
    ++dr;
    m_diagNote = new QLabel(
        tr("The answer is the bytes above, then this message's Channel Bytes, its channels "
           "laid out from bit 0 as in any message. Up to 7 bytes go in one frame; a longer "
           "answer goes as the tester asks for the rest."));
    m_diagNote->setWordWrap(true);
    diagGrid->addWidget(m_diagNote, dr, 0, 1, 4);
    layout->addWidget(m_diagGroup);

    // CAN Triple-specific: gateway routing of this message.
    m_routeGroup = new QGroupBox(tr("Gateway Routing (CAN Triple)"));
    auto *routeRow = new QHBoxLayout(m_routeGroup);
    m_routeEnableCheck = new QCheckBox(tr("Route this message to :"));
    m_routeEnableCheck->setChecked(m_section.routeEnable);
    routeRow->addWidget(m_routeEnableCheck);
    for (int i = 0; i < 3; ++i) {
        m_routeBusCheck[i] = new QCheckBox(tr("CAN %1").arg(i + 1));
        m_routeBusCheck[i]->setChecked(m_section.routeBusMask & (1 << i));
        if (i == m_busIndex)
            m_routeBusCheck[i]->setToolTip(tr("Source bus — never routed back"));
        routeRow->addWidget(m_routeBusCheck[i]);
    }
    routeRow->addStretch();
    // Bus checkboxes are selectable only while routing is enabled (the source
    // bus stays disabled regardless) — and only while the tier permits editing
    // at all. The tier is ANDed in here as well as in
    // applyDeviceKindEnablement, because this lambda runs on every toggle of the
    // Route box and would otherwise hand back three checkboxes the protection
    // pass has just taken away.
    const auto updateRouteBuses = [this]() {
        const bool enabled = m_routeEnableCheck->isChecked() && protocolFieldsEnabled();
        for (int i = 0; i < 3; ++i)
            m_routeBusCheck[i]->setEnabled(enabled && i != m_busIndex);
    };
    connect(m_routeEnableCheck, &QCheckBox::toggled, this, updateRouteBuses);
    updateRouteBuses();
    layout->addWidget(m_routeGroup);

    // Message Relay (v11): a masked-ID gateway rule. Shown only in relay mode.
    m_relayGroup = new QGroupBox(tr("Message Relay"));
    auto *relayGrid = new QGridLayout(m_relayGroup);
    int rr = 0;
    m_bitmaskLabel = new QLabel(tr("Message Bitmask :"));
    relayGrid->addWidget(m_bitmaskLabel, rr, 0);
    m_bitmaskEdit = new QLineEdit;
    m_bitmaskEdit->setValidator(new QRegularExpressionValidator(
        QRegularExpression(QStringLiteral("(0[xX])?[0-9A-Fa-f]{1,8}")), this));
    m_bitmaskEdit->setToolTip(
        tr("A frame matches when (its ID & this mask) == (Base Address & this mask)."));
    connect(m_bitmaskEdit, &QLineEdit::textChanged, this, &SectionEditorDialog::onBitmaskEdited);
    connect(m_bitmaskEdit, &QLineEdit::editingFinished, this,
            &SectionEditorDialog::reformatBitmask);
    relayGrid->addWidget(m_bitmaskEdit, rr, 1);
    m_bitmaskDecLabel = new QLabel;
    relayGrid->addWidget(m_bitmaskDecLabel, rr, 2, 1, 2);
    ++rr;
    m_relayInvertCheck = new QCheckBox(tr("Invert Result (forward the non-matching frames)"));
    m_relayInvertCheck->setChecked(m_section.relayInvert);
    relayGrid->addWidget(m_relayInvertCheck, rr, 0, 1, 4);
    ++rr;
    auto *fwdRow = new QHBoxLayout;
    fwdRow->addWidget(new QLabel(tr("Forward to :")));
    for (int i = 0; i < 3; ++i) {
        m_relayBusCheck[i] = new QCheckBox(tr("CAN %1").arg(i + 1));
        m_relayBusCheck[i]->setChecked(m_section.routeBusMask & (1 << i));
        // A relay listens on this section's bus and forwards to the OTHER two;
        // the source bus is never a forward target.
        m_relayBusCheck[i]->setVisible(i != m_busIndex);
        fwdRow->addWidget(m_relayBusCheck[i]);
    }
    fwdRow->addStretch();
    relayGrid->addLayout(fwdRow, rr, 0, 1, 4);
    m_bitmaskEdit->setText(
        QStringLiteral("0x")
        + QStringLiteral("%1").arg(m_section.relayBitmask, m_section.extended ? 8 : 3, 16,
                                   QLatin1Char('0')).toUpper());
    layout->addWidget(m_relayGroup);

    layout->addStretch();
    onAddressEdited();
    onBitmaskEdited();
}

// Which controls the MESSAGE TYPE allows. Kept apart from onDeviceChanged so
// updateProtectionUi can re-run it: the protection lock disables a set of
// widgets, and when the tier drops back to None every one of them has to be
// restored to whatever the message type says it should be — not blanket-enabled,
// which would hand a relay a Transmit Rate combo. This function is the single
// answer to "what would this control be if nothing were protected?", so the two
// passes cannot disagree about it.
//
// `editable` is the tier's verdict, ANDed into every line rather than applied as
// a second pass, so there is no window in which a locked field is briefly live.
// A UDS request's bytes as the Request field shows them ("22 F1 90"), and
// back: hex pairs, spaces, commas and 0x prefixes allowed, nothing else.
static QString udsHexText(const QByteArray &bytes)
{
    return QString::fromLatin1(bytes.toHex(' ')).toUpper();
}

static QByteArray udsParseHex(QString text, bool *ok)
{
    text.remove(QLatin1Char(' ')).remove(QLatin1Char(',')).remove(QLatin1Char('\t'));
    text.replace(QLatin1String("0x"), QString(), Qt::CaseInsensitive);
    const bool valid = !text.isEmpty() && text.size() % 2 == 0
                       && QRegularExpression(QStringLiteral("^[0-9A-Fa-f]+$")).match(text).hasMatch();
    if (ok)
        *ok = valid;
    return valid ? QByteArray::fromHex(text.toLatin1()) : QByteArray();
}

void SectionEditorDialog::updateUdsControls(bool editable)
{
    if (!m_udsGroup)
        return;
    const bool uds = SectionDevice(m_deviceCombo->currentData().toInt()) == SectionDevice::UdsRequest;
    m_udsGroup->setVisible(uds);
    const QList<QWidget *> fields = {m_udsResponseEdit, m_udsRequestEdit, m_udsAwaitCheck,
                                     m_udsTimeoutSpin,  m_udsPendingSpin, m_udsPadCombo,
                                     m_udsBlockSpin,    m_udsStMinSpin,   m_udsResultEdit,
                                     m_udsResultButton};
    for (QWidget *w : fields)
        w->setEnabled(editable);
    // The request's channels: on a target that packs them, or where some are
    // already (a change of target leaves them for Check Channels).
    const bool requestRows = targetHas(m_config->capacity(), TargetFeature::UdsRequestChannels)
                             || !m_section.udsRequestRows.isEmpty();
    for (QWidget *w : std::initializer_list<QWidget *>{m_udsRequestRowsList, m_udsRequestAdd,
                                                       m_udsRequestChange, m_udsRequestRemove})
        if (w)
            w->setEnabled(editable && requestRows);
    if (m_addressLabel)
        m_addressLabel->setText(uds ? tr("Request ID :") : tr("Base Address :"));
    m_lengthLabel->setText(uds ? tr("Response Length :") : tr("Message Length :"));
    m_lengthEdit->setToolTip(
        uds ? tr("The bytes of the response kept for the channels, 1 to 4,095. Byte 0 is the "
                 "response's service byte, so a Read Data By Identifier's data begins at byte 3.")
            : QString());
}

int SectionEditorDialog::udsRequestLength() const
{
    bool ok = false;
    const QByteArray typed = udsParseHex(m_udsRequestEdit->text(), &ok);
    return ok ? int(typed.size()) : int(m_section.udsRequest.size());
}

void SectionEditorDialog::rebuildUdsRequestRows()
{
    if (!m_udsRequestRowsList)
        return;
    const int keep = m_udsRequestRowsList->currentRow();
    m_udsRequestRowsList->clear();
    for (const CommsChannelRow &row : m_section.udsRequestRows)
        m_udsRequestRowsList->addItem(
            tr("%1 — bit %2, %3 bits").arg(m_config->catalog().labelFor(row.channelName))
                .arg(row.startBit)
                .arg(row.bitLength));
    m_udsRequestRowsList->setCurrentRow(qMin(keep, m_udsRequestRowsList->count() - 1));
}

void SectionEditorDialog::onAddUdsRequestRow()
{
    syncParametersFromUi();
    // Laid out over the request's bytes, as typed: a transmit row's pick.
    AddChannelDialog dialog(m_config, CommsChannelRow{}, m_section.alignment,
                            qMax(1, udsRequestLength()), true, liveView(), this,
                            m_section.protection);
    if (dialog.exec() != QDialog::Accepted)
        return;
    m_section.udsRequestRows.append(dialog.row());
    rebuildUdsRequestRows();
    m_udsRequestRowsList->setCurrentRow(m_udsRequestRowsList->count() - 1);
}

void SectionEditorDialog::onChangeUdsRequestRow()
{
    const int row = m_udsRequestRowsList ? m_udsRequestRowsList->currentRow() : -1;
    if (row < 0 || row >= m_section.udsRequestRows.size())
        return;
    syncParametersFromUi();
    AddChannelDialog dialog(m_config, m_section.udsRequestRows.at(row), m_section.alignment,
                            qMax(1, udsRequestLength()), true, liveView(), this,
                            m_section.protection);
    if (dialog.exec() != QDialog::Accepted || row >= m_section.udsRequestRows.size())
        return;
    m_section.udsRequestRows[row] = dialog.row();
    rebuildUdsRequestRows();
}

void SectionEditorDialog::onRemoveUdsRequestRow()
{
    const int row = m_udsRequestRowsList ? m_udsRequestRowsList->currentRow() : -1;
    if (row < 0 || row >= m_section.udsRequestRows.size())
        return;
    m_section.udsRequestRows.removeAt(row);
    rebuildUdsRequestRows();
}

void SectionEditorDialog::updateDiagControls(bool editable)
{
    if (!m_diagGroup)
        return;
    const auto device = SectionDevice(m_deviceCombo->currentData().toInt());
    const bool answer = (device == SectionDevice::TransmitMessage
                         || device == SectionDevice::TransmitCrc8)
                        && chosenTxMode() == CommsSection::TxMode::OnRequest;
    m_diagGroup->setVisible(answer);
    for (QWidget *w : std::initializer_list<QWidget *>{
             m_diagAddressEdit, m_diagFunctionalCheck, m_diagRequestEdit, m_diagFixedEdit,
             m_diagUsualButton, m_diagPadCombo, m_diagCountEdit, m_diagCountButton})
        w->setEnabled(editable);
    m_diagFunctionalEdit->setEnabled(editable && m_diagFunctionalCheck->isChecked());
    // A UDS request has its own words for these (updateUdsControls).
    if (device == SectionDevice::UdsRequest)
        return;
    if (m_addressLabel)
        m_addressLabel->setText(answer ? tr("Answer ID :") : tr("Base Address :"));
    m_lengthLabel->setText(answer ? tr("Channel Bytes :") : tr("Message Length :"));
    m_lengthEdit->setToolTip(answer ? tr("The bytes of channels after the answer's first bytes, "
                                         "0 to 64, laid out from bit 0 in Transmitted Channels.")
                                    : QString());
}

void SectionEditorDialog::onSelectDiagCountChannel()
{
    // The unit WRITES this channel (a count of its answers): an output pick.
    syncParametersFromUi();
    const QString current = ct::channelField(m_diagCountEdit);
    const QString picked = SelectChannelDialog::pickOutput(m_config, current, this, liveView());
    if (picked.isEmpty())
        return;
    ct::setChannelField(m_diagCountEdit, picked, m_config->catalog());
}

void SectionEditorDialog::onSelectUdsResultChannel()
{
    // The request WRITES this channel (how it ended), so an output pick, as the
    // CRC channel's is.
    syncParametersFromUi();
    const QString current = ct::channelField(m_udsResultEdit);
    const QString picked = SelectChannelDialog::pickOutput(m_config, current, this, liveView());
    if (picked.isEmpty())
        return;
    ct::setChannelField(m_udsResultEdit, picked, m_config->catalog());
}

void SectionEditorDialog::updateBrsCheck(bool editable)
{
    if (!m_brsCheck)
        return;
    const auto device = SectionDevice(m_deviceCombo->currentData().toInt());
    const bool transmit = device == SectionDevice::TransmitMessage
                          || device == SectionDevice::TransmitCrc8
                          || device == SectionDevice::UdsRequest; // its request's frames
    const bool fd = m_fdCheck->isChecked();
    m_brsCheck->setVisible(transmit);
    m_brsCheck->setEnabled(editable && transmit && fd && m_brsAllowed);
    // What the frame will do: a classic frame has no bit rate switch, and a
    // target that cannot send FD without it always switches.
    const QSignalBlocker blocked(m_brsCheck);
    m_brsCheck->setChecked(fd && (!m_brsAllowed || m_brsChoice));
}

void SectionEditorDialog::applyDeviceKindEnablement(bool editable)
{
    const auto device = SectionDevice(m_deviceCombo->currentData().toInt());
    // Transmit CRC8 is a transmit message in every respect this function rules
    // on — CommsSection::isTransmit() answers true for it — so it joins every
    // `transmit` line below. Left out, the CRC variant would arrive with its
    // Transmit Rate and Message Length dead, which is how "behaves exactly like
    // Transmit Message" quietly stops being true.
    // A UDS request is timed like a transmit message (its request) and decodes
    // like a receive one (its response), so it takes both kinds' controls.
    const bool uds = device == SectionDevice::UdsRequest;
    const bool transmit = device == SectionDevice::TransmitMessage
                          || device == SectionDevice::TransmitCrc8 || uds;
    const bool relay = device == SectionDevice::MessageRelay;
    // A relay is a whole-frame gateway rule — none of the message framing,
    // timeout, alignment, length or channel controls apply to it.
    m_deviceCombo->setEnabled(editable);
    m_cyclicRadio->setEnabled(editable && transmit);
    m_triggeredRadio->setEnabled(editable && transmit);
    // A UDS request's frames are the transport's, so no script sends one; and
    // a target without frame buffers keeps the choice greyed with the reason
    // (its tooltip) — though a message already set so may still be moved off it.
    m_scriptRadio->setEnabled(
        editable && transmit && !uds
        && (targetHas(m_config->capacity(), TargetFeature::ScriptFrames)
            || m_scriptRadio->isChecked()));
    // The gateway's modes: a transmit message's (a UDS request's frames are the
    // transport's), on a target that runs them, or one already set so.
    const bool txModes = targetHas(m_config->capacity(), TargetFeature::TxModes);
    for (QRadioButton *radio : {m_onChangeRadio, m_onEventRadio, m_onReceiptRadio})
        radio->setEnabled(editable && transmit && !uds && (txModes || radio->isChecked()));
    // On Request: a plain transmit message's (an answer carries no checksum),
    // on a target that answers, or one already set so.
    m_onRequestRadio->setEnabled(
        editable && device == SectionDevice::TransmitMessage
        && (targetHas(m_config->capacity(), TargetFeature::DiagResponder)
            || m_onRequestRadio->isChecked()));
    // The rate: Cyclic's and Triggered's, On Change's heartbeat's; On Event and
    // On Receipt send on what happens, and a script-sent message on send().
    {
        using Mode = CommsSection::TxMode;
        const Mode mode = chosenTxMode();
        m_rateCombo->setEnabled(editable && transmit && !m_scriptRadio->isChecked()
                                && mode != Mode::OnEvent && mode != Mode::OnReceipt
                                && mode != Mode::OnRequest
                                && (mode != Mode::OnChange || m_heartbeatCheck->isChecked()));
    }
    m_heartbeatCheck->setEnabled(editable && transmit);
    if (m_txSourceLabel)
        for (QWidget *w : std::initializer_list<QWidget *>{m_txSourceLabel, m_txSourceCombo,
                                                           m_txKeepLengthCheck, m_txGapLabel,
                                                           m_txGapSpin, m_txRepeatsLabel,
                                                           m_txRepeatsSpin})
            w->setEnabled(editable && transmit && !uds);
    updateRxMaskControls(editable);
    applyCounterEnablement(editable);
    // Enabled by message kind and tier here; SHOWN or hidden by
    // updateTriggerControls according to Cyclic/Triggered. Both passes have to
    // name these, or a tier dropping back to None re-enables a control the
    // message kind never allowed.
    m_txConditionLabel->setEnabled(editable && transmit);
    m_txConditionCombo->setEnabled(editable && transmit);
    m_timeoutSpin->setEnabled(editable && (!transmit || uds) && !relay);
    m_defaultTimeoutCheck->setEnabled(editable && (!transmit || uds) && !relay);
    m_alignmentCombo->setEnabled(editable && !relay);
    m_fdCheck->setEnabled(editable && !relay && m_fdAllowed);
    updateBrsCheck(editable); // BRS beside it: a transmit message's alone
    updateUdsControls(editable);
    updateDiagControls(editable); // after: it relabels the address and the length too
    // Message length is the DLC of a frame you compose; a receive message's
    // length comes from the sender, so only a transmit message sets it.
    m_lengthLabel->setEnabled(editable && transmit);
    m_lengthEdit->setEnabled(editable && transmit);
    m_lengthUnitLabel->setEnabled(editable && transmit);
    // Address format, address and the relay's match rule: always meaningful,
    // always governed by the tier alone.
    m_standardRadio->setEnabled(editable);
    m_extendedRadio->setEnabled(editable);
    m_addressEdit->setEnabled(editable);
    m_bitmaskEdit->setEnabled(editable);
    m_relayInvertCheck->setEnabled(editable);
    m_routeEnableCheck->setEnabled(editable && !uds); // a response is not routed
    for (int i = 0; i < 3; ++i) {
        // The source bus is never a forward target, whatever the tier says.
        m_routeBusCheck[i]->setEnabled(editable && m_routeEnableCheck->isChecked()
                                       && i != m_busIndex);
        m_relayBusCheck[i]->setEnabled(editable && i != m_busIndex);
    }
    // Single/Compound reshapes the whole frame, so it is protocol like the rest.
    // Null until buildChannelsTab has run.
    if (m_singleRadio) {
        m_singleRadio->setEnabled(editable);
        m_compoundRadio->setEnabled(editable && !uds); // one response, one layout
    }
    if (m_txModeCombo)
        m_txModeCombo->setEnabled(editable);
    if (m_tabs && m_tabs->count() > 1) {
        m_tabs->setTabText(1, transmit && !uds ? tr("Transmitted Channels")
                                               : tr("Received Channels"));
        // Neither a relay nor an OFF message carries channels the device acts
        // on: a relay is a whole-frame gateway rule, and an Off message is not
        // laid out at all — findLayoutClashes and mapToDevice both skip it. So
        // the tab that lists them has nothing to offer either way.
        //
        // Grayed rather than hidden, unlike the CRC8 tab beside it, and the
        // difference is not cosmetic: the CRC8 recipe belongs to one message
        // type and does not exist for the others, while these rows DO still
        // exist — switching a configured receive message to Off and back must
        // return them. syncParametersFromUi clears a section's rows for a relay
        // and ONLY for a relay, for exactly that reason.
        m_tabs->setTabEnabled(1, !relay && device != SectionDevice::Off);
    }
    // The CRC8 tab exists for exactly one message type, and for the others it
    // is GONE, not grayed — a disabled tab advertises a feature the message
    // type does not have. Hidden rather than removed (see the constructor:
    // setTabVisible keeps the index claimed). The tier does NOT gate the tab
    // itself: like Parameters, a locked section still SHOWS its recipe, with
    // every widget inside dead. applyCrcEnablement handles those.
    if (m_tabs && m_tabs->count() > 2)
        m_tabs->setTabVisible(2, device == SectionDevice::TransmitCrc8);
    // The Alive Counter tab: a transmit message's, CRC8 or not (2.1.0).
    if (m_tabs && m_tabs->count() > 3)
        m_tabs->setTabVisible(3, device == SectionDevice::TransmitMessage
                                     || device == SectionDevice::TransmitCrc8);
    applyCrcEnablement(editable);
}

CommsSection::TxMode SectionEditorDialog::chosenTxMode() const
{
    using Mode = CommsSection::TxMode;
    if (m_onChangeRadio && m_onChangeRadio->isChecked())
        return Mode::OnChange;
    if (m_onEventRadio && m_onEventRadio->isChecked())
        return Mode::OnEvent;
    if (m_onReceiptRadio && m_onReceiptRadio->isChecked())
        return Mode::OnReceipt;
    if (m_onRequestRadio && m_onRequestRadio->isChecked())
        return Mode::OnRequest;
    return Mode::Standard;
}

void SectionEditorDialog::updateRxMaskControls(bool editable)
{
    if (!m_rxMaskCheck)
        return;
    const bool receive =
        SectionDevice(m_deviceCombo->currentData().toInt()) == SectionDevice::ReceiveMessage;
    const bool target = targetHas(m_config->capacity(), TargetFeature::RxIdMask);
    for (QWidget *w : std::initializer_list<QWidget *>{m_rxMaskCheck, m_rxMaskEdit,
                                                       m_rxIdChannelLabel, m_rxIdChannelEdit,
                                                       m_rxIdChannelButton})
        w->setVisible(receive && (target || m_rxMaskCheck->isChecked()));
    m_rxMaskCheck->setEnabled(editable && receive && (target || m_rxMaskCheck->isChecked()));
    const bool on = editable && receive && m_rxMaskCheck->isChecked();
    m_rxMaskEdit->setEnabled(on);
    m_rxIdChannelLabel->setEnabled(on);
    m_rxIdChannelEdit->setEnabled(on);
    m_rxIdChannelButton->setEnabled(on);
}

void SectionEditorDialog::onSelectRxIdChannel()
{
    // The unit WRITES this channel (the identifier each frame came with): an
    // output pick, as the CRC channel's is.
    syncParametersFromUi();
    const QString picked = SelectChannelDialog::pickOutput(
        m_config, ct::channelField(m_rxIdChannelEdit), this, liveView());
    if (picked.isEmpty())
        return;
    ct::setChannelField(m_rxIdChannelEdit, picked, m_config->catalog());
}

void SectionEditorDialog::buildCounterTab(QWidget *page)
{
    auto *layout = new QVBoxLayout(page);
    const DeviceCapacity &target = m_config->capacity();
    m_counterCheck = new QCheckBox(tr("An alive counter in every frame"));
    m_counterCheck->setChecked(m_section.counterEnabled);
    m_counterCheck->setToolTip(
        targetHas(target, TargetFeature::AliveCounters)
            ? tr("A rolling counter the receiver checks to know each frame is new: it steps "
                 "once in every frame sent, and round again at the end of its range.")
            : targetLacksText(target, TargetFeature::AliveCounters));
    connect(m_counterCheck, &QCheckBox::toggled, this, [this]() {
        applyCounterEnablement(protocolFieldsEnabled());
        refreshBitTable();
    });
    layout->addWidget(m_counterCheck);

    auto *group = new QGroupBox(tr("Alive Counter"));
    auto *grid = new QGridLayout(group);
    grid->setColumnStretch(4, 1);
    int r = 0;
    const auto addSpin = [&](const QString &label, int lo, int hi, int value, int column) {
        auto *spin = new QSpinBox;
        spin->setRange(lo, hi);
        spin->setValue(qBound(lo, value, hi));
        grid->addWidget(new QLabel(label), r, column);
        grid->addWidget(spin, r, column + 1);
        // The frame map shades the counter's bits as they are typed.
        connect(spin, &QSpinBox::valueChanged, this, &SectionEditorDialog::refreshBitTable);
        return spin;
    };
    m_counterStartSpin = addSpin(tr("Start Bit :"), 0, 511, m_section.counterStartBit, 0);
    m_counterStartSpin->setToolTip(
        tr("The counter's least significant bit, numbered as a channel's start bit is, in "
           "the message's byte order (Parameters > Alignment)."));
    m_counterBitsSpin =
        addSpin(tr("Length :"), 1, MSGOPT_COUNTER_BITS_MAX, m_section.counterBits, 2);
    m_counterBitsSpin->setSuffix(tr(" bits"));
    ++r;
    m_counterMinSpin = addSpin(tr("Minimum :"), 0, 0xFFFF, m_section.counterMin, 0);
    m_counterMaxSpin = addSpin(tr("Maximum :"), 0, 0xFFFF, m_section.counterMax, 2);
    m_counterMaxSpin->setToolTip(
        tr("The last value before it starts again at the minimum. Below the minimum: the "
           "field's whole range, 0 to its largest value."));
    ++r;
    m_counterStepSpin = addSpin(tr("Step :"), 1, 255, m_section.counterStep, 0);
    // Their widths are their largest values: no arrows (field_widths.h).
    ++r;
    grid->addWidget(new QLabel(tr("Channel :")), r, 0);
    m_counterChannelEdit = new QLineEdit;
    m_counterChannelEdit->setReadOnly(true);
    ct::setChannelField(m_counterChannelEdit, m_section.counterChannel, m_config->catalog());
    m_counterChannelEdit->setToolTip(
        tr("Optional: told the value each frame was sent with, to watch or to use."));
    grid->addWidget(m_counterChannelEdit, r, 1, 1, 3);
    m_counterChannelButton = new QPushButton(tr("Select…"));
    connect(m_counterChannelButton, &QPushButton::clicked, this,
            &SectionEditorDialog::onSelectCounterChannel);
    grid->addWidget(m_counterChannelButton, r, 4, Qt::AlignLeft);
    ++r;
    layout->addWidget(group);

    m_counterNote = new QLabel(
        tr("Written after the channels and before the checksum, so a Transmit CRC8's "
           "checksum covers it. Each frame on the wire takes the next value: a compound "
           "message's identifiers one each, and a frame the unit replaces while it still "
           "waits for the bus keeps the value it had, so the receiver never sees one "
           "skipped. A CAN Triple 2.0 from firmware 2.1.0."));
    m_counterNote->setWordWrap(true);
    m_counterNote->setStyleSheet(QStringLiteral("color: gray;"));
    layout->addWidget(m_counterNote);
    layout->addStretch();
}

void SectionEditorDialog::applyCounterEnablement(bool editable)
{
    if (!m_counterCheck)
        return;
    const auto device = SectionDevice(m_deviceCombo->currentData().toInt());
    const bool transmit =
        device == SectionDevice::TransmitMessage || device == SectionDevice::TransmitCrc8;
    m_counterCheck->setEnabled(editable && transmit
                               && (targetHas(m_config->capacity(), TargetFeature::AliveCounters)
                                   || m_counterCheck->isChecked()));
    const bool on = editable && transmit && m_counterCheck->isChecked();
    for (QWidget *w : std::initializer_list<QWidget *>{m_counterStartSpin, m_counterBitsSpin,
                                                       m_counterMinSpin, m_counterMaxSpin,
                                                       m_counterStepSpin, m_counterChannelEdit,
                                                       m_counterChannelButton})
        w->setEnabled(on);
}

void SectionEditorDialog::onSelectCounterChannel()
{
    syncParametersFromUi();
    const QString picked = SelectChannelDialog::pickOutput(
        m_config, ct::channelField(m_counterChannelEdit), this, liveView());
    if (picked.isEmpty())
        return;
    ct::setChannelField(m_counterChannelEdit, picked, m_config->catalog());
}

void SectionEditorDialog::onDeviceChanged()
{
    updateTxModeControls();
    updateTriggerControls();
    updateRelayControls();
    // Receive and transmit lay the frame out differently (see refreshBitTable),
    // so switching between them redraws the map. Null on the first call: the
    // Parameters tab is built before the Channels tab that owns the map.
    refreshBitTable();
    // Applies the message-type rules AND the tier's, in that order and in one
    // pass. Both decide the same widgets' enabled state for different reasons,
    // and only this order gives the tier the final word.
    updateProtectionUi();
}

void SectionEditorDialog::updateRelayControls()
{
    const bool relay =
        SectionDevice(m_deviceCombo->currentData().toInt()) == SectionDevice::MessageRelay;
    if (m_relayGroup)
        m_relayGroup->setVisible(relay);
    // Gateway routing and message relay share the concept of forwarding buses;
    // only one applies at a time, so hide gateway routing in relay mode.
    if (m_routeGroup)
        m_routeGroup->setVisible(!relay);
}

void SectionEditorDialog::updateTriggerControls()
{
    const auto device = SectionDevice(m_deviceCombo->currentData().toInt());
    const bool transmit = device == SectionDevice::TransmitMessage
                          || device == SectionDevice::TransmitCrc8
                          || device == SectionDevice::UdsRequest;
    // Hidden rather than merely disabled on a Cyclic message: the two settings
    // have no meaning at all without a trigger, and a greyed-out control invites
    // the reader to wonder what would happen if they could reach it. On Event
    // reads the same condition, on its rising edge.
    using Mode = CommsSection::TxMode;
    const Mode mode = chosenTxMode();
    const bool show = transmit
                      && ((m_triggeredRadio && m_triggeredRadio->isChecked()) || mode == Mode::OnEvent);
    if (m_txConditionLabel)
        m_txConditionLabel->setVisible(show);
    if (m_txConditionCombo)
        m_txConditionCombo->setVisible(show);
    // The rows the gateway's modes read, each shown for its own.
    const bool uds = device == SectionDevice::UdsRequest;
    const bool receipt = transmit && !uds && mode == Mode::OnReceipt;
    const bool gap = transmit && !uds && mode != Mode::Standard && mode != Mode::OnRequest;
    if (m_txSourceLabel) {
        m_txSourceLabel->setVisible(receipt);
        m_txSourceCombo->setVisible(receipt);
        m_txKeepLengthCheck->setVisible(receipt);
        m_txGapLabel->setVisible(gap);
        m_txGapSpin->setVisible(gap);
        m_txGapLabel->setText(mode == Mode::OnEvent ? tr("Frame Gap :") : tr("Least Gap :"));
        m_txGapSpin->setToolTip(
            mode == Mode::OnEvent
                ? tr("The time between an event's frames.")
                : tr("The least time between two frames: a change or a received frame inside "
                     "it waits (On Change) or is not forwarded (On Receipt). 0: none."));
        m_txRepeatsLabel->setVisible(transmit && !uds && mode == Mode::OnEvent);
        m_txRepeatsSpin->setVisible(transmit && !uds && mode == Mode::OnEvent);
    }
    // On Change: the rate is its heartbeat's, when it has one. On Event and On
    // Receipt send on what happens, and read no rate.
    const bool onChange = transmit && !uds && mode == Mode::OnChange;
    if (m_heartbeatCheck)
        m_heartbeatCheck->setVisible(onChange);
    if (m_rateLabel)
        m_rateLabel->setText(onChange ? tr("Heartbeat :") : tr("Transmit Rate :"));
    // A message the script sends has no rate of its own: send() is its rate.
    if (m_rateCombo && m_scriptRadio)
        m_rateCombo->setEnabled(transmit && !m_scriptRadio->isChecked()
                                && m_cyclicRadio->isEnabled()
                                && mode != Mode::OnEvent && mode != Mode::OnReceipt
                                && mode != Mode::OnRequest
                                && (!onChange || m_heartbeatCheck->isChecked()));
    updateDiagControls(protocolFieldsEnabled());
}

void SectionEditorDialog::updateTxModeControls()
{
    const auto device = SectionDevice(m_deviceCombo->currentData().toInt());
    // Transmit CRC8 included: a compound CRC message still needs its cadence
    // chosen, exactly as a plain compound transmit does.
    const bool transmit =
        device == SectionDevice::TransmitMessage || device == SectionDevice::TransmitCrc8;
    const bool show = transmit && m_compoundRadio && m_compoundRadio->isChecked();
    if (m_txModeLabel)
        m_txModeLabel->setVisible(show);
    if (m_txModeCombo)
        m_txModeCombo->setVisible(show);
}

// Presents the address in the conventional width for the ID format:
// standard -> 0x%03X, extended -> 0x%08X.
void SectionEditorDialog::reformatAddress()
{
    QString text = m_addressEdit->text();
    if (text.startsWith(QLatin1String("0x"), Qt::CaseInsensitive))
        text = text.mid(2);
    bool ok = false;
    quint32 value = text.toUInt(&ok, 16);
    if (!ok)
        value = m_section.baseAddress; // initial fill / unparsable text
    const int width = m_extendedRadio->isChecked() ? 8 : 3;
    const QSignalBlocker blocker(m_addressEdit);
    m_addressEdit->setText(
        QStringLiteral("0x")
        + QStringLiteral("%1").arg(value, width, 16, QLatin1Char('0')).toUpper());
    onAddressEdited();
}

void SectionEditorDialog::onAddressEdited()
{
    QString text = m_addressEdit->text();
    if (text.startsWith(QLatin1String("0x"), Qt::CaseInsensitive))
        text = text.mid(2);
    bool ok = false;
    const quint32 value = text.toUInt(&ok, 16);
    const quint32 maxId = m_extendedRadio->isChecked() ? 0x1FFFFFFFu : 0x7FFu;
    if (!ok)
        m_addressDecLabel->setText(tr("(invalid)"));
    else if (value > maxId)
        m_addressDecLabel->setText(tr("= %1  (exceeds %2 range!)")
                                       .arg(value)
                                       .arg(m_extendedRadio->isChecked() ? tr("29-bit") : tr("11-bit")));
    else
        m_addressDecLabel->setText(tr("= %1 decimal").arg(value));
}

// Same width convention as the address: standard -> 0x%03X, extended ->
// 0x%08X. Used for the relay's match mask.
void SectionEditorDialog::reformatBitmask()
{
    QString text = m_bitmaskEdit->text();
    if (text.startsWith(QLatin1String("0x"), Qt::CaseInsensitive))
        text = text.mid(2);
    bool ok = false;
    quint32 value = text.toUInt(&ok, 16);
    if (!ok)
        value = m_section.relayBitmask;
    const int width = m_extendedRadio->isChecked() ? 8 : 3;
    const QSignalBlocker blocker(m_bitmaskEdit);
    m_bitmaskEdit->setText(
        QStringLiteral("0x")
        + QStringLiteral("%1").arg(value, width, 16, QLatin1Char('0')).toUpper());
    onBitmaskEdited();
}

void SectionEditorDialog::onBitmaskEdited()
{
    QString text = m_bitmaskEdit->text();
    if (text.startsWith(QLatin1String("0x"), Qt::CaseInsensitive))
        text = text.mid(2);
    bool ok = false;
    const quint32 value = text.toUInt(&ok, 16);
    if (!ok)
        m_bitmaskDecLabel->setText(tr("(invalid)"));
    else if (value == 0)
        m_bitmaskDecLabel->setText(tr("= 0  (matches every frame)"));
    else
        m_bitmaskDecLabel->setText(tr("= 0x%1").arg(QString::number(value, 16).toUpper()));
}

// ---------------------------------------------------------------- protection

bool SectionEditorDialog::identityFieldsEnabled() const
{
    // A section that arrived unmarked belongs to whoever is editing it, so the
    // name stays live even after they tick a box — which matters, because the
    // tick-time advice tells them to change a name that discloses the CAN ID and
    // a disabled field would make that impossible to act on.
    //
    // Past that it is the per-section question, not the document-wide one. This
    // used to accept hasCommsPassword() && commsRevealed() — the Protected
    // Comms holder — over EVERY tier, which is the master-key substitution the
    // spec does not authorise at any of them. maySectionLower() now requires this
    // section's own password at all three and accepts nothing else.
    //
    // A KEYLESS section is live, and that arm is load-bearing rather than a
    // convenience. maySectionLower() fails closed for one, so without this the
    // Message Password field would be DISABLED on exactly the sections that need
    // a first password typed into them — every section a Get produces — and the
    // one repair available for that state would be unreachable from the dialog
    // that demands it. Nothing is given away: there is no owner to take the
    // section from, and applyBusSections treats a first key as an addition.
    return m_openedTier == CommsProtection::None || m_ownPasswordProved
           || m_section.messageKey == kNoAccessKey || m_config->maySectionLower(m_section);
}

// Every proof m_openedTier demands, all of it. Communications Setup turns a true
// here into a grant on the document, and a grant stands for the WHOLE of a tier's
// challenge — so a Protected section that has given up only its own password must
// answer false, or the device half is handed out for nothing.
bool SectionEditorDialog::protectionUnlocked() const
{
    if (m_openedTier == CommsProtection::None)
        return false; // nothing was guarded, so nothing was proved
    const Configuration::SectionProofs need = Configuration::proofsRequiredFor(m_openedTier);
    if (need.sectionPassword && !m_ownPasswordProved)
        return false;
    if (need.deviceProof && !m_deviceProved)
        return false;
    return true;
}

// Rule 1's precondition. The stored key belongs to m_openedTier; anywhere else
// the user has to say what guards the tier they have just chosen.
bool SectionEditorDialog::sectionPasswordSatisfied() const
{
    if (m_tier == CommsProtection::None)
        return true; // nothing marked, nothing to guard
    if (m_pendingKey != kNoAccessKey)
        return true; // chosen here, for the marking now selected
    return m_tier == m_openedTier && m_section.messageKey != kNoAccessKey;
}

// The ladder. `level` is the box that was clicked and `ticked` which way it
// went; the LEVEL is recomputed from that alone, never by reading the other two
// boxes back — they are display, and updateProtectionUi() repaints them.
void SectionEditorDialog::onTierBoxToggled(CommsProtection level, bool ticked)
{
    // Ticking box k means "the marking IS k". Unticking it means "unmarked".
    // The boxes no longer nest: a section carries one marking or none, so an
    // untick can only go to None and there is no k-1 to step down to.
    const CommsProtection wanted = ticked ? level : CommsProtection::None;

    // ONE MARKING AT A TIME, AND THE WAY THROUGH IS NAMED. Ticking a second box
    // over a marking that is already set is refused here rather than quietly
    // reinterpreted, because the two markings are guarded by DIFFERENT
    // passwords: the section's key belongs to the marking it was chosen for,
    // and sliding sideways would carry a secret onto a marking nobody chose it
    // for. Clearing is the deliberate act that gives the section back, and it
    // costs the current password.
    if (ticked && m_tier != CommsProtection::None && m_tier != level) {
        // NO SPECIAL CASE FOR A KEYLESS MARKING HERE. The message below says to
        // release the current protection first, and releasing IS unticking the box
        // that is ticked - which is where a keyless section is offered the password
        // that makes releasing possible. One route, and it handles both.
        // THE WORDING NAMES THE STATE AND THE WAY OUT, in that order: what the
        // message currently is, and that the current protection has to be
        // released before another can be taken. It does not send anyone to a
        // button - releasing is unticking the box that is ticked.
        QMessageBox::warning(
            this, windowTitle(),
            tr("Object is currently %1, release Current Message Protection before "
               "enabling another protection model.\n\nUntick %1 - which asks for the "
               "password guarding it - then tick %2 and choose the password for that.")
                .arg(protectionTierWord(m_tier), protectionTierWord(level)));
        updateProtectionUi(); // put the box back
        return;
    }
    if (wanted == m_tier) {
        updateProtectionUi();
        return;
    }

    // ANY move off the tier this section arrived with is the change rule 2
    // guards, in EITHER direction. Raising used to be free, which meant a Read
    // Only section — the tier whose whole promise is "this needs my password to
    // change" — could be walked up to Hidden or Protected by anyone holding the
    // file. One path for both directions, so the two cannot drift apart again.
    //
    // Wandering while already off it is free: the proof is about leaving
    // m_openedTier and it has been given. Coming back TO m_openedTier is free for
    // the same reason, and it also restores the stored password's meaning — see
    // sectionPasswordSatisfied().
    if (wanted != m_openedTier && !authoriseTierChange(m_tier, wanted)) {
        updateProtectionUi(); // put the boxes back the way they were
        return;
    }

    // A FIRST MARKING ASKS FOR ITS PASSWORD THERE AND THEN. Every marked
    // message needs one, and this used to be a note saying so followed by a
    // refusal in accept() several fields later — which is a long way from the
    // tick that caused it. Asked here, the box and the password are one action,
    // and cancelling leaves the section exactly as it was rather than marked and
    // unguarded.
    //
    // Only when there is nothing to guard it already: a section that arrived
    // with a key, or one whose password has been typed into the field during
    // this edit, has an answer to "what protects this" and is not asked twice.
    //
    // "Nothing to guard it" is not the same as "no key stored". A key belongs to
    // the marking it was chosen for, so a section that arrived Hidden and has
    // just been unmarked still HOLDS that key while having nothing it counts
    // for. Asking only when the key is absent let that case through to accept(),
    // which refused it several fields later with a message about a marking the
    // user thought they had just chosen a password for. The question is whether
    // the marking being taken has a password that counts, and only the marking
    // the section ARRIVED on does.
    // PROTECT COMMUNICATION ALWAYS ASKS. The other two skip the prompt when a
    // password that counts is already in hand - the arrived-on marking's stored
    // key, or one chosen earlier this visit - but Protected is the tier whose
    // whole meaning is "deliberate", and ticking it states the password every
    // time. The stored key still never travels un-chosen: for the lesser tiers
    // the skip only ever reuses a key that was entered for THIS marking.
    const bool mustChoose =
        level == CommsProtection::Protected
        || (m_pendingKey == kNoAccessKey
            && (m_section.messageKey == kNoAccessKey || level != m_openedTier));
    if (ticked && mustChoose) {
        if (!promptForFirstSectionPassword(level)) {
            updateProtectionUi(); // cancelled: the box goes back up
            return;
        }
    }

    // A RELEASED MARKING TAKES ITS CHOSEN PASSWORD WITH IT. The pending key
    // was entered for the marking being given up, and letting it sit would hand
    // it silently to whatever box is ticked next - the carry-over the prompt
    // exists to prevent. (The untick that is refused into the repair offer
    // returns above and keeps the key the repair just chose.)
    if (wanted == CommsProtection::None)
        m_pendingKey = kNoAccessKey;

    m_tier = wanted;

    // Two things worth saying at the moment of RAISING, while they can still be
    // acted on.
    //
    // First, that this tier now needs a password of its own before the dialog
    // will close. Said once per editor and never blocking, because marking a
    // message up before choosing the password that will guard it is a normal
    // order to work in — accept() is what finally insists, and saying it here is
    // what stops that refusal arriving as a surprise ten fields later.
    //
    // Second, the default section name is "Receive 0x640", which discloses the
    // very ID Hidden and Protected exist to withhold. No amount of suppression
    // elsewhere helps if the name in the sections list spells it out.
    if (ticked) {
        if (!m_warnedNoPassword && !sectionPasswordSatisfied()) {
            m_warnedNoPassword = true;
            QMessageBox::information(
                this, windowTitle(),
                m_tier == CommsProtection::Protected
                    ? tr("Protect Communication needs TWO things, and this section has neither "
                         "yet.\n\nFill in Message Password below — every marked message carries "
                         "its own, and this dialog will not close until it does.\n\nUnticking the "
                         "box again also needs the Protected Comms password confirmed by a "
                         "connected CAN Triple. Set that one under Online > Set Access "
                         "Passwords….")
                    : tr("This section has no password of its own yet.\n\nFill in Message "
                         "Password below: every marked message carries one, and this dialog will "
                         "not close while a box is ticked and that field is empty."));
        }
        QString typed = m_addressEdit ? m_addressEdit->text() : QString();
        if (typed.startsWith(QLatin1String("0x"), Qt::CaseInsensitive))
            typed = typed.mid(2);
        const QString address =
            QStringLiteral("0x") + QString::number(typed.toUInt(nullptr, 16), 16).toUpper();
        // Only for the tiers that actually withhold the ID. Read Only shows the
        // whole message, so a name containing the ID gives nothing away.
        if (m_tier >= CommsProtection::Hidden
            && (m_nameEdit->text().isEmpty()
                || m_nameEdit->text().contains(address, Qt::CaseInsensitive))) {
            QMessageBox::information(
                this, windowTitle(),
                tr("This message's name is \"%1\", which contains its CAN ID — and the name is "
                   "still shown while the rest of the message is withheld.\n\n"
                   "Give it a name that does not disclose the ID, such as a description of what "
                   "it carries.")
                    .arg(m_nameEdit->text().isEmpty() ? tr("(automatic)") : m_nameEdit->text()));
            m_nameEdit->setFocus();
            m_nameEdit->selectAll();
        }
    }

    updateProtectionUi();
}

// The password a NEW marking is guarded by, asked at the moment the box is
// ticked. Returns false if the user backed out, and writes nothing in that case.
//
// The typed text is derived and validated HERE, immediately: deriveAccessKey()
// turns it into a key, commsPasswordSlotFor() checks it names one of the
// document's four slots, and the result is stashed in m_pendingKey - accept()
// consumes that, it does not re-derive. There is no Message Password field on
// the tab any more.
// THE PASSWORD MUST BE ONE OF THE DOCUMENT'S FOUR, and this is where that is
// enforced. A message does not carry a password of its own any more: it NAMES
// one of four, and the wire carries the slot number rather than a key. A typed
// password that matches none of them has no slot to travel as, which is why
// validation reports it as an Error and why the honest thing here is to refuse
// rather than store something unsendable.
bool SectionEditorDialog::promptForFirstSectionPassword(CommsProtection level)
{
    // NOTHING TO MATCH AGAINST is a different problem and gets a different
    // answer. Sending someone to a password prompt they cannot possibly satisfy
    // is worse than telling them where the passwords are set.
    if (m_config->commsPasswordsInUse() == 0) {
        QMessageBox::warning(
            this, windowTitle(),
            tr("No Message Passwords are set for this configuration, so there is nothing "
               "to guard a marking with.\n\nSet one on the Passwords tab of "
               "Communications Setup, then mark this message."));
        return false;
    }

    const QString who = m_section.name.isEmpty() ? tr("this message") : m_section.name;
    for (;;) {
        bool ok = false;
        const QString typed = QInputDialog::getText(
            this, windowTitle(),
            tr("Marking %1 as %2 guards it with one of this configuration's four Message "
               "Passwords.\n\nType the password that will guard it:")
                .arg(who, protectionTierWord(level)),
            QLineEdit::Password, QString(), &ok);
        if (!ok)
            return false; // backed out: the caller unticks the box again

        const AccessKey key = deriveAccessKey(typed);
        const int slot = m_config->commsPasswordSlotFor(key);
        if (slot != 0) {
            m_pendingKey = key;
            return true;
        }
        // Re-asked rather than refused outright, so a mistyped password does not
        // cost the marking as well. The message says which of the two things is
        // wrong, because "that is not one of the four" and "that is too short to
        // be any of them" send a user to different places.
        QMessageBox::warning(
            this, windowTitle(),
            typed.length() < kMinPasswordLength
                ? tr("A Message Password is at least %1 characters, so that is not one of "
                     "the four.")
                      .arg(kMinPasswordLength)
                : tr("That is not one of this configuration's four Message Passwords.\n\n"
                     "Use one of them, or add it on the Passwords tab of Communications "
                     "Setup first."));
    }
}


// ONE path for every tier change: prove what is being GIVEN UP, then whatever the
// destination additionally demands. Reports its own failures; true means the move
// may proceed, and the answers are remembered for the rest of this editor so a
// user changing their mind twice is not interrogated twice.
bool SectionEditorDialog::authoriseTierChange(CommsProtection from, CommsProtection to)
{
    // 0. A KEYLESS marking cannot be LOWERED, by anybody, and this dialog has to
    //    say so itself rather than letting the user untick the box and meet
    //    Configuration::applyBusSections' refusal at OK time, three dialogs
    //    later, with an evening's other edits riding on the same button.
    //
    //    RAISING is not blocked HERE, and this is no longer the whole story:
    //    the model still treats a raise as free at every tier, and nothing is
    //    given away by marking a message up, so this function permits it. What
    //    stops it on a MARKED section is the one-marking-at-a-time guard in
    //    onTierBoxToggled, which runs before this and never reaches it. The
    //    dialog is therefore strictly stricter than Configuration about raising,
    //    and deliberately so: a message wears one marking, and swapping it is
    //    two decisions rather than one. Lowering is where the two must agree,
    //    and there they still do.
    //
    //    The two-step repair below is the whole of the way out, and it is offered
    //    here unconditionally because REACHING THIS LINE MEANS THE EDITOR IS
    //    ALREADY OPEN — which is the one thing a keyless concealed section cannot
    //    arrange for itself. Communications Setup refuses to open one, so the only
    //    routes here are a keyless Read Only section (which conceals nothing and
    //    always opens) and a keyless section raised inside this window and lowered
    //    again in the same sitting. Configuration::applyBusSections says less than
    //    this, and deliberately: it cannot know an editor is open, so at the
    //    concealing tiers it names removal alone.
    //
    //    Setting a FIRST password is free — accept() takes it, applyBusSections
    //    takes it — and the untick then has something to be authorised by on the
    //    next visit.
    if (to < from && from != CommsProtection::None
        && m_section.messageKey == kNoAccessKey && m_pendingKey == kNoAccessKey) {
        // THE REPAIR IS OFFERED HERE, not described and left to the user to
        // arrange. With no Message Password field on the tab there is nowhere
        // else it could be offered, and this is the ONE state that needs it:
        // every section a Get returns arrives marked and keyless, and a marking
        // is released by proving the password guarding it, which does not exist.
        //
        // Giving it one is free - Configuration::applyBusSections calls a first
        // password "always free" - and it is what makes the release possible on
        // the next visit. TWO VISITS IS STRUCTURAL, not a UI choice:
        // maySectionLower asks the DOCUMENT's copy of the section, so the key
        // has to be committed before it can authorise anything.
        const auto answer = QMessageBox::question(
            this, windowTitle(),
            tr("\"%1\" is marked %2 and has no Message Password - it arrived that way, from "
               "a configuration read back off a device or from a file written before "
               "markings carried passwords.\n\nReleasing a marking is authorised by the "
               "password guarding it, and there is none, so there is nothing that could "
               "authorise this.\n\nGive it a Message Password now? It costs nothing, and "
               "the marking can be released with it the next time this message is opened.")
                .arg(m_section.name.isEmpty() ? tr("This message") : m_section.name,
                     protectionTierWord(from)),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes);
        if (answer == QMessageBox::Yes && promptForFirstSectionPassword(from)) {
            QMessageBox::information(
                this, windowTitle(),
                tr("\"%1\" now has a Message Password.\n\nPress OK to keep it, then open "
                   "this message again - releasing %2 will ask for it.")
                    .arg(m_section.name.isEmpty() ? tr("This message") : m_section.name,
                         protectionTierWord(from)));
        }
        // Either way the move does not happen in this visit.
        return false;
    }

    // 1. Give up `from`. Rule 2: "prove the CURRENT password first". This is the
    //    half that used to run only when the tier went DOWN, which left raising
    //    Read Only to Hidden free to anyone holding the file.
    if (!proveSectionPassword(from))
        return false;

    // 2. THE DEVICE IS NO LONGER ASKED AT THE BOUNDARY. Crossing Protect
    //    Communication used to demand the Protected Comms password confirmed by
    //    a connected unit, in both directions - which made the tier impossible
    //    to set up offline, on the bench where configurations are actually
    //    written. The enforcement MOVED rather than disappeared, to the two
    //    places that still hold:
    //
    //      * SEND: a configuration carrying Protect Communication goes only to
    //        a unit that proves the same Protected Comms password - the gate in
    //        onSendConfiguration, which is where a device is guaranteed to be
    //        present and where the tier's promise actually bites.
    //      * OPEN: an existing Protected message is still unlocked with its
    //        Message Password AND the device confirmation, so releasing one
    //        that a configuration arrived with still involves the hardware -
    //        the editor cannot be reached without it.
    //
    //    What is genuinely free now is TICKING the box on a message you can
    //    already see, guarded by the Message Password prompt alone. The old
    //    symmetry argument (free to enter, hardware to leave, is a trap) is
    //    answered the same way: entering and leaving inside one editor session
    //    cost the same, and the hardware stands at the doors it can stand at.

    // 3. Rule 2 again: the old key does not follow the section onto a new tier.
    //    The FIELD is cleared so a half-typed replacement cannot be mistaken for
    //    the answer to the prompt that just ran; the STORED key is left alone and
    //    stops counting all by itself, because sectionPasswordSatisfied() ties it
    //    to m_openedTier. accept() is what refuses to close over the gap.
    //
    //    Not destroyed even so — see syncParametersFromUi. An unmarked section
    //    carrying a stale key guards nothing, and a user who moves the tier back
    //    where it was gets their password's meaning back with it.
    if (to != m_openedTier && to != CommsProtection::None)
        m_pendingKey = kNoAccessKey;
    return true;
}

// This section's own password, checked here against messageKey, with no device
// involved at any tier.
//
// There is deliberately NO fallback to the document's Protected Comms
// password. It is not a master key over Read Only and Hidden and never was
// authorised as one; and since 2.3.1 it is not a substitute for Protected's
// section password either — that tier needs both halves, and this is the half a
// file can answer. Accepting it here also meant a document with no such password
// — the normal shape when per-section passwords are used — unlocked every section
// for free, because commsRevealed() is true whenever nothing is set.
bool SectionEditorDialog::proveSectionPassword(CommsProtection from)
{
    if (m_ownPasswordProved)
        return true;
    if (!Configuration::proofsRequiredFor(from).sectionPassword) {
        // from == None: there is no tier being given up, so nothing to prove.
        m_ownPasswordProved = true;
        return true;
    }
    if (m_section.messageKey == kNoAccessKey) {
        // Nothing guards it, so there is nothing to ASK for — and this no longer
        // means "so help yourself", which is the reversal 2.3.2 made. The only
        // moves that reach here on a keyless section are a raise from UNMARKED
        // (free, and nothing is given away by marking a message up) and
        // accept()'s first-password check (free, and it is the repair). A raise
        // from one MARKING to another no longer arrives at all: onTierBoxToggled
        // refuses it above, and on a keyless section it names the same two-visit
        // repair step 0 does rather than sending the user to Clear... for it.
        // A LOWERING is
        // refused before this runs, in authoriseTierChange step 0, because
        // Configuration::maySectionLower fails closed for a keyless marking and
        // the two must give the same answer.
        m_ownPasswordProved = true;
        return true;
    }

    QString prompt = tr("\"%1\" is marked %2. Enter this section's own Message Password to "
                        "change that.")
                         .arg(m_section.name, protectionTierWord(from));
    for (;;) {
        bool ok = false;
        const QString typed =
            QInputDialog::getText(this, windowTitle(),
                                  prompt + tr("\n\nMessage Password :"), QLineEdit::Password,
                                  QString(), &ok);
        if (!ok)
            return false;
        // Derived and compared, never held: the same treatment every other
        // password in this application gets. An empty answer cannot be right —
        // kNoAccessKey is the "no password" sentinel and was ruled out above.
        if (!typed.isEmpty() && deriveAccessKey(typed) == m_section.messageKey) {
            m_ownPasswordProved = true;
            return true;
        }
        // Says nothing about how wrong it was — no "close", no length hint.
        prompt = tr("That password is not correct.");
    }
}

// THE point of the Protected tier, and the one thing that makes it stronger than
// Hidden: the password has to be checked by a live device, not by a verifier
// sitting in the same file as the thing it protects. Holding the .ct3 is
// deliberately not enough, so there is no offline fallback here and there must
// never be one.
//
// In particular there is deliberately NO short-circuit on
// Configuration::maySectionLower() / commsRevealed(). That is the document's own
// Protected Comms grant, checked against a verifier stored in the same file
// as the message it guards — precisely the local check this tier exists to be
// stronger than.
bool SectionEditorDialog::proveDeviceForProtected()
{
    if (m_deviceProved)
        return true;
    if (!m_prover) {
        QMessageBox::warning(
            this, windowTitle(),
            tr("Moving \"%1\" on or off Protect Communication needs the Protected Comms "
               "password checked by a connected CAN Triple, and this window has no device to "
               "ask.\n\n"
               "Open Connections > Communications from the main window with a device connected. "
               "The section can still be removed without one.")
                .arg(m_section.name));
        return false;
    }
    // The prover reports its own failures — no device, wrong password, a unit
    // with no such password set — so there is nothing to add here.
    if (!m_prover())
        return false;
    m_deviceProved = true;
    return true;
}

// Everything the tier governs, repainted from m_tier in one pass. Called after
// every transition and at the end of onDeviceChanged(), which decides the same
// widgets' enabled state for a different reason — this runs last so the lock
// wins over the message-type rules rather than racing them.
void SectionEditorDialog::updateProtectionUi()
{
    // Guarded on the LAST widget buildParametersTab creates, not the first one
    // this function touches: applyDeviceKindEnablement below reaches the relay
    // controls at the bottom of that tab, and a guard on the checkboxes at the
    // top would let a mid-construction call through to a null pointer.
    if (!m_relayInvertCheck || !m_protectionNote)
        return;
    {
        // Blocked, or setting the boxes to match the level would re-enter
        // onTierBoxToggled and recompute the level from the repaint.
        const QSignalBlocker b1(m_readOnlyCheck);
        const QSignalBlocker b2(m_hiddenCheck);
        const QSignalBlocker b3(m_protectCheck);
        // ONE BOX, NOT A LADDER. These used to be nested — >= rather than == —
        // so a Protected section showed all three ticked and the reader had to
        // know that Protected "contains" Hidden to make sense of it. The tier is
        // a single value in the model and it reads as one here now: exactly one
        // box, or none.
        m_readOnlyCheck->setChecked(m_tier == CommsProtection::ReadOnly);
        m_hiddenCheck->setChecked(m_tier == CommsProtection::Hidden);
        m_protectCheck->setChecked(m_tier == CommsProtection::Protected);
    }

    // Everything that describes the protocol, in one pass that also restores it
    // when the tier drops back to None. A Read Only section now OPENS here —
    // that is the change this release is for — and it opens with all of this
    // dead, which is what "visible but not editable" has to look like from the
    // inside.
    const bool editable = protocolFieldsEnabled();
    applyDeviceKindEnablement(editable);
    // The channel rows are the message's bit layout, so they move with it, and
    // the identifier table on a compound message is the multiplexor — arguably
    // the most sensitive part of the protocol. updateButtons() owns all five
    // buttons and already ANDs the tier in, so it is called rather than
    // duplicated: two places deciding one button's enabled state is how one of
    // them ends up stale. Null before buildChannelsTab has run.
    if (m_addButton)
        updateButtons();

    const bool identity = identityFieldsEnabled();
    m_nameEdit->setEnabled(identity);

    QString note;
    switch (m_tier) {
    case CommsProtection::None:
        note = tr("Not protected. Everything on this page is editable and the whole message "
                  "is shown everywhere.");
        break;
    case CommsProtection::ReadOnly:
        note = tr("Read Only — visible to everyone, not editable. Accident prevention, not "
                  "security: the message can be read in full and removed, so removing and "
                  "retyping it reproduces it without the password.");
        break;
    case CommsProtection::Hidden:
        note = tr("Hidden — the CAN ID, frame layout, timing and bit positions are withheld "
                  "from anyone without this section's password. Channel names stay visible. "
                  "A convention of this application: a plain .ct3 still contains every field "
                  "in clear text, and so does the device.");
        break;
    case CommsProtection::Protected:
        note = tr("Protect Communication — withheld exactly as Hidden, and moving it on or off "
                  "needs BOTH this section's own Message Password and the Protected Comms "
                  "password proved against a connected device. The device enforces nothing else; "
                  "it carries the marking so a Get followed by a Send cannot launder this "
                  "message into an ordinary one.");
        break;
    }
    // Said last, because it is the thing that will stop OK working and the user
    // needs it in front of them while the field is still empty.
    if (!sectionPasswordSatisfied())
        note += tr("  Fill in Message Password: this dialog will not close while a box is "
                   "ticked and that field is empty.");
    if (!editable && (m_ownPasswordProved || m_deviceProved))
        note += tr("  You have unlocked this section for this session: untick the boxes to "
                   "edit it.");
    else if (!editable && m_openedTier != CommsProtection::None)
        note += tr("  Untick to edit — that is what the password is for.");
    m_protectionNote->setText(note);
}

void SectionEditorDialog::syncParametersFromUi()
{
    m_section.device = SectionDevice(m_deviceCombo->currentData().toInt());
    m_section.alignment = SectionAlignment(m_alignmentCombo->currentData().toInt());
    m_section.receiveTimeoutMs = m_timeoutSpin->value();
    m_section.defaultValueOnTimeout = m_defaultTimeoutCheck->isChecked();
    // ONE ordered level, taken from the ladder rather than reassembled from the
    // three boxes — the boxes are the level's display, not its storage.
    m_section.protection = m_tier;
    // Empty means "keep the current password", which is what lets a marked
    // message be opened, retimed and accepted without retyping one. A typed
    // password replaces it; the length rule is checked in accept() before we get
    // here, and so is rule 1 — by the time this runs, an empty field on a marked
    // tier can only mean the tier is still m_openedTier and the stored key is the
    // one that was chosen to guard it (sectionPasswordSatisfied()). The stale-key
    // case this cannot reach is the one accept() refuses.
    if (m_pendingKey != kNoAccessKey)
        m_section.messageKey = m_pendingKey;
    // The password is deliberately NOT destroyed when the boxes clear. It is the
    // secret that AUTHORISES the untick, and wiping it in the same breath as the
    // untick would delete the one thing standing between the next person and a
    // free re-tick-and-untick — and would silently lose a password the user may
    // well intend to re-arm the section with a moment later. An unmarked section
    // carrying a key guards nothing; that is harmless, and it is recoverable.
    // Note it stops COUNTING for a marked tier the moment the tier moves off the
    // one it was chosen for — that is sectionPasswordSatisfied()'s job, and it is
    // how "do not silently carry the old key onto the new attribute" is enforced
    // without throwing the key away.
    m_section.extended = m_extendedRadio->isChecked();
    QString text = m_addressEdit->text();
    if (text.startsWith(QLatin1String("0x"), Qt::CaseInsensitive))
        text = text.mid(2);
    m_section.baseAddress = text.toUInt(nullptr, 16);
    m_section.fd = m_fdCheck->isChecked();
    m_section.brs = m_brsChoice; // kept for a classic frame too, for when it is FD again
    if (m_udsGroup) {
        QString rt = m_udsResponseEdit->text();
        if (rt.startsWith(QLatin1String("0x"), Qt::CaseInsensitive))
            rt = rt.mid(2);
        bool rOk = false;
        const uint resp = rt.toUInt(&rOk, 16);
        if (rOk)
            m_section.udsResponseAddress = resp;
        bool reqOk = false;
        const QByteArray req = udsParseHex(m_udsRequestEdit->text(), &reqOk);
        if (reqOk)
            m_section.udsRequest = req;
        m_section.udsAwaitResponse = m_udsAwaitCheck->isChecked();
        m_section.udsTimeoutMs = m_udsTimeoutSpin->value();
        m_section.udsPendingMs = m_udsPendingSpin->value();
        m_section.udsPadByte = m_udsPadCombo->currentData().toInt();
        m_section.udsBlockSize = m_udsBlockSpin->value();
        m_section.udsStMin = m_udsStMinSpin->value();
        m_section.udsResultChannel = ct::channelField(m_udsResultEdit);
    }
    if (m_diagGroup) {
        // A diagnostic answer's (2.1.0); text that does not parse (cleared
        // mid-edit) leaves the section's as it was.
        const auto hexId = [](QString text, quint32 *out) {
            if (text.startsWith(QLatin1String("0x"), Qt::CaseInsensitive))
                text = text.mid(2);
            bool ok = false;
            const uint id = text.toUInt(&ok, 16);
            if (ok)
                *out = id;
        };
        hexId(m_diagAddressEdit->text(), &m_section.diagRequestAddress);
        hexId(m_diagFunctionalEdit->text(), &m_section.diagFunctionalAddress);
        m_section.diagFunctional = m_diagFunctionalCheck->isChecked();
        bool ok = false;
        const QByteArray request = udsParseHex(m_diagRequestEdit->text(), &ok);
        if (ok)
            m_section.diagRequest = request;
        const QByteArray fixed = udsParseHex(m_diagFixedEdit->text(), &ok);
        if (ok)
            m_section.diagFixed = fixed;
        else if (m_diagFixedEdit->text().trimmed().isEmpty())
            m_section.diagFixed.clear();
        m_section.diagPadByte = m_diagPadCombo->currentData().toInt();
        m_section.diagCountChannel = ct::channelField(m_diagCountEdit);
    }
    bool lengthOk = false;
    const int length = ct::parseIntText(m_lengthEdit->text(), &lengthOk);
    if (lengthOk) // keep the previous value while the field is cleared mid-edit
        m_section.messageLengthBytes = length;
    // Cyclic unless Triggered: a message sent by the script keeps cyclic, so
    // taking it off the script later leaves it the plain message it was. A
    // gateway mode (2.1.0) is Cyclic beside its mode, which is what an older
    // reading of the record would take it for.
    m_section.txMode = chosenTxMode();
    const bool standard = m_section.txMode == CommsSection::TxMode::Standard;
    m_section.cyclic = !standard || !m_triggeredRadio->isChecked();
    m_section.scriptSent = standard && m_scriptRadio->isChecked();
    // The rate or the period as typed or picked (parseRateText): a whole rate
    // derives its period, anything else is kept exactly. Text that does not
    // parse (cleared mid-edit) leaves the section's as it was.
    {
        int rate = m_section.transmitRateHz, period = m_section.transmitPeriodMs;
        if (parseRateText(m_rateCombo->currentText(), &rate, &period)) {
            m_section.transmitRateHz = rate;
            m_section.transmitPeriodMs = period;
        }
    }
    m_section.txHeartbeat = m_heartbeatCheck->isChecked();
    m_section.txGapMs = m_txGapSpin->value();
    m_section.txRepeats = m_txRepeatsSpin->value();
    m_section.txKeepLength = m_txKeepLengthCheck->isChecked();
    {
        const QString key = m_txSourceCombo->currentData().toString();
        const int bar = int(key.indexOf(QLatin1Char('|')));
        if (bar > 0) {
            m_section.txSourceBus = key.left(bar).toInt();
            m_section.txSourceMessage = key.mid(bar + 1);
        } else if (m_section.txMode == CommsSection::TxMode::OnReceipt) {
            m_section.txSourceBus = 0;
            m_section.txSourceMessage.clear();
        }
    }
    // The received identifier's mask (2.1.0); a mask that does not parse
    // (cleared mid-edit) leaves the section's as it was.
    m_section.rxMasked = m_rxMaskCheck->isChecked();
    {
        QString mt = m_rxMaskEdit->text();
        if (mt.startsWith(QLatin1String("0x"), Qt::CaseInsensitive))
            mt = mt.mid(2);
        bool ok = false;
        const uint mask = mt.toUInt(&ok, 16);
        if (ok)
            m_section.rxIdMask = mask & 0x1FFFFFFFu;
    }
    m_section.rxIdChannel = ct::channelField(m_rxIdChannelEdit);
    // The alive counter (2.1.0), read whatever the device: its settings kept
    // for a section moved off Transmit and back, as the CRC recipe's are.
    if (m_counterCheck) {
        m_section.counterEnabled = m_counterCheck->isChecked();
        m_section.counterStartBit = m_counterStartSpin->value();
        m_section.counterBits = m_counterBitsSpin->value();
        m_section.counterMin = m_counterMinSpin->value();
        m_section.counterMax = m_counterMaxSpin->value();
        m_section.counterStep = m_counterStepSpin->value();
        m_section.counterChannel = ct::channelField(m_counterChannelEdit);
    }
    // Read back whatever the combo holds, even on a Cyclic message where the row
    // is hidden. Clearing it here would throw away the user's choice the moment
    // they flipped to Cyclic and back, and mapToDevice ignores the field unless
    // the section is Triggered anyway.
    m_section.transmitCondition = m_txConditionCombo->currentData().toString();
    m_section.routeEnable = m_routeEnableCheck->isChecked();
    m_section.compound = m_compoundRadio->isChecked();
    m_section.compoundTxMode = CompoundTxMode(m_txModeCombo->currentData().toInt());

    // The forward-bus set lives in routeBusMask for both gateway routing and
    // relays; read it from whichever group is active. The source bus is never a
    // target either way.
    int mask = 0;
    if (m_section.isRelay()) {
        for (int i = 0; i < 3; ++i)
            if (m_relayBusCheck[i]->isChecked() && i != m_busIndex)
                mask |= 1 << i;
    } else {
        for (int i = 0; i < 3; ++i)
            if (m_routeBusCheck[i]->isChecked() && i != m_busIndex)
                mask |= 1 << i;
    }
    m_section.routeBusMask = mask;

    m_section.relayInvert = m_relayInvertCheck->isChecked();
    QString maskText = m_bitmaskEdit->text();
    if (maskText.startsWith(QLatin1String("0x"), Qt::CaseInsensitive))
        maskText = maskText.mid(2);
    m_section.relayBitmask = maskText.toUInt(nullptr, 16);

    // A relay is a whole-frame gateway rule and carries no channels. If this
    // section was re-typed from a Receive/Transmit (possibly compound) message,
    // drop its now-meaningless channel data so it can't leak into the channel
    // usage report or the sections list as phantom channels.
    if (m_section.isRelay()) {
        m_section.compound = false;
        m_section.rows.clear();
        m_section.identifiers.clear();
    }

    // The CRC recipe is read back only for the device it belongs to. For every
    // other type the stored fields are LEFT ALONE rather than cleared — the
    // message password's treatment, and for the same reason: a section switched
    // off Transmit CRC8 and back gets its recipe back, and nothing stale can
    // leak out because toJson and the mapper only carry these fields when the
    // device is TransmitCrc8. Widget-guarded like the rest of this function is
    // combo-guarded: sync runs from the row editors' paths too, and must not
    // assume which tabs exist yet.
    if (m_section.isCrc8() && m_crcChannelEdit) {
        m_section.crcChannel = ct::channelField(m_crcChannelEdit);
        m_section.crcByteLocation = m_crcByteCombo->currentData().toInt();
        // Like the length above: keep the previous value while a field is
        // cleared mid-edit. accept() is where an unparsable byte is refused.
        // Up to 16 bits each (a CRC-16's, 2.1.0).
        bool ok = false;
        int value = parseHexWord(m_crcPolyEdit->text(), &ok);
        if (ok)
            m_section.crcPolynomial = value;
        value = parseHexWord(m_crcInitEdit->text(), &ok);
        if (ok)
            m_section.crcInitValue = value;
        value = parseHexWord(m_crcXorEdit->text(), &ok);
        if (ok)
            m_section.crcFinalXor = value;
        m_section.crcRefIn = m_crcRefInCheck->isChecked();
        m_section.crcRefOut = m_crcRefOutCheck->isChecked();
        // The checksum rule (2.1.0).
        m_section.crcAlgorithm = m_crcAlgoCombo->currentData().toInt();
        m_section.crcWidth = m_crcWidthSpin->value();
        m_section.crcBitOffset = m_crcBitSpin->value();
        m_section.crcNegate = m_crcNegateCheck->isChecked();
        m_section.crcNibbles = m_crcNibblesCheck->isChecked();
        QList<int> ids;
        if (parseDataIds(m_crcDataIdsEdit->text(), &ids))
            m_section.crcDataIds = ids;

        QList<CommsSection::CrcElement> elements;
        ensureCrcRows(m_crcCountSpin->value());
        const int count = qMin(m_crcCountSpin->value(), int(m_crcRows.size()));
        elements.reserve(count);
        for (int i = 0; i < count; ++i) {
            const CrcRow &row = m_crcRows.at(i);
            CommsSection::CrcElement e;
            e.type = row.type->currentData().toInt();
            if (e.type == CommsSection::CrcElement::Id) {
                e.value = row.id->currentData().toInt();
            } else if (e.type == CommsSection::CrcElement::Raw) {
                bool rawOk = false;
                const int raw = parseHexByte(row.raw->text(), &rawOk);
                const bool wasRaw = i < m_section.crcElements.size()
                                    && m_section.crcElements.at(i).type
                                           == CommsSection::CrcElement::Raw;
                e.value = rawOk ? raw : (wasRaw ? m_section.crcElements.at(i).value : 0);
            } else if (e.type == CommsSection::CrcElement::IdAll) {
                e.value = row.idBytes->currentData().toInt();
                e.lsbFirst = row.idOrder->currentData().toBool();
            } else if (e.type == CommsSection::CrcElement::DataRun) {
                e.value = row.runFirst->currentData().toInt();
                e.last = row.runLast->currentData().toInt();
            } else if (e.type == CommsSection::CrcElement::Length) {
                e.value = 0; // the frame's own length: nothing to choose
            } else if (e.type == CommsSection::CrcElement::DataId) {
                e.value = row.dataIdByte->currentData().toInt();
                e.highNibble = row.dataIdNibble->currentData().toBool();
            } else {
                e.value = row.data->currentData().toInt();
            }
            elements.append(e);
        }
        m_section.crcElements = elements;
    }

    m_section.name = m_nameEdit->text().trimmed();

    // A RELEASED PLACEHOLDER GETS A REAL NAME BACK. A Get into a fresh document
    // names a concealing section "Hidden message 1" / "Protected message 1",
    // because the ordinary generated name spells out the CAN ID the marking
    // withholds. Once the marking no longer conceals the ID - released, or
    // lowered to Read Only, which shows the whole message - the placeholder is
    // doing nothing except being wrong, so it is treated as no name at all and
    // regenerated below. Matched EXACTLY (the stem and a number), so a name a
    // user actually typed is never touched; someone who genuinely calls a
    // message "Hidden message 1" and then unhides it loses only a name that was
    // indistinguishable from the placeholder.
    if (m_tier < CommsProtection::Hidden) {
        static const QRegularExpression placeholder(
            QStringLiteral("^(hidden|protected) message [0-9]+$"),
            QRegularExpression::CaseInsensitiveOption);
        if (placeholder.match(m_section.name).hasMatch())
            m_section.name.clear();
    }

    if (m_section.name.isEmpty()) {
        const QString direction = m_section.isTransmit() ? tr("Transmit")
                                  : m_section.isUds()    ? tr("UDS")
                                  : m_section.isRelay()  ? tr("Relay")
                                                         : tr("Receive");
        m_section.name = QStringLiteral("%1 0x%2").arg(direction,
            QString::number(m_section.baseAddress, 16).toUpper());
    }
}

void SectionEditorDialog::buildChannelsTab(QWidget *page)
{
    auto *pageLayout = new QVBoxLayout(page);
    auto *layout = new QHBoxLayout;
    // 1:2 — spare height goes mostly to the frame map. The identifier pane is
    // empty in Single mode, so an even split would grow a blank box instead.
    pageLayout->addLayout(layout, 1);

    // Left column: message type + (compound) identifiers
    auto *leftColumn = new QVBoxLayout;
    auto *typeGroup = new QGroupBox(tr("Message Type"));
    auto *typeRow = new QHBoxLayout(typeGroup);
    m_singleRadio = new QRadioButton(tr("Single"));
    m_compoundRadio = new QRadioButton(tr("Compound"));
    m_singleRadio->setChecked(!m_section.compound);
    m_compoundRadio->setChecked(m_section.compound);
    typeRow->addWidget(m_singleRadio);
    typeRow->addWidget(m_compoundRadio);
    typeRow->addStretch();
    leftColumn->addWidget(typeGroup);
    connect(m_singleRadio, &QRadioButton::toggled, this, &SectionEditorDialog::onMessageTypeToggled);

    m_typeStack = new QStackedWidget;
    auto *singlePage = new QWidget; // empty — single mode has no extra controls
    m_typeStack->addWidget(singlePage);

    auto *compoundPage = new QWidget;
    auto *compoundLayout = new QVBoxLayout(compoundPage);
    compoundLayout->setContentsMargins(0, 0, 0, 0);
    compoundLayout->addWidget(new QLabel(tr("Identifiers :")));
    m_identifierTree = new QTreeWidget;
    m_identifierTree->setHeaderLabels({tr("Number"), tr("Offset"), tr("ID"), tr("ID Mask")});
    m_identifierTree->setRootIsDecorated(false);
    connect(m_identifierTree, &QTreeWidget::currentItemChanged, this, [this]() {
        rebuildChannelList();
        updateButtons();
    });
    connect(m_identifierTree, &QTreeWidget::itemDoubleClicked, this,
            &SectionEditorDialog::onEditIdentifier);
    compoundLayout->addWidget(m_identifierTree);
    auto *identButtons = new QHBoxLayout;
    m_identChangeButton = new QPushButton(tr("Change…"));
    connect(m_identChangeButton, &QPushButton::clicked, this,
            &SectionEditorDialog::onEditIdentifier);
    m_identClearButton = new QPushButton(tr("Clear"));
    connect(m_identClearButton, &QPushButton::clicked, this,
            &SectionEditorDialog::onClearIdentifier);
    // More slots than the 16 a compound message starts with (Mitch,
    // 2026-10-10): a received message any number, each channel carrying its
    // own identifier; a transmitted one up to MAX_TX_MUX_IDS, the variants its
    // firmware composes.
    m_identAddButton = new QPushButton(tr("Add"));
    connect(m_identAddButton, &QPushButton::clicked, this, &SectionEditorDialog::onAddIdentifier);
    m_identRemoveButton = new QPushButton(tr("Remove"));
    connect(m_identRemoveButton, &QPushButton::clicked, this,
            &SectionEditorDialog::onRemoveIdentifier);
    identButtons->addWidget(m_identAddButton);
    identButtons->addWidget(m_identChangeButton);
    identButtons->addWidget(m_identClearButton);
    identButtons->addWidget(m_identRemoveButton);
    identButtons->addStretch();
    compoundLayout->addLayout(identButtons);
    m_typeStack->addWidget(compoundPage);

    leftColumn->addWidget(m_typeStack, 1);
    layout->addLayout(leftColumn, 1);

    // Right column: channels of the section / selected identifier
    auto *rightColumn = new QVBoxLayout;
    m_channelListLabel = new QLabel(tr("Channels"));
    rightColumn->addWidget(m_channelListLabel);
    m_channelList = new QListWidget;
    // Each row carries its signal's colour from the frame map, so the list and
    // the map read as one thing. ColorItemDelegate keeps that colour under
    // hover and selection, which the stock delegate would paint over.
    m_channelList->setItemDelegate(new ColorItemDelegate(m_channelList));
    connect(m_channelList, &QListWidget::currentRowChanged, this, [this]() {
        updateButtons();
        updateBitSelection();
    });
    connect(m_channelList, &QListWidget::itemDoubleClicked, this,
            &SectionEditorDialog::onChangeRow);
    rightColumn->addWidget(m_channelList, 1);
    auto *rowButtons = new QHBoxLayout;
    m_addButton = new QPushButton(tr("Add…"));
    connect(m_addButton, &QPushButton::clicked, this, &SectionEditorDialog::onAddRow);
    m_changeButton = new QPushButton(tr("Change…"));
    connect(m_changeButton, &QPushButton::clicked, this, &SectionEditorDialog::onChangeRow);
    m_removeButton = new QPushButton(tr("Remove"));
    connect(m_removeButton, &QPushButton::clicked, this, &SectionEditorDialog::onRemoveRow);
    rowButtons->addWidget(m_addButton);
    rowButtons->addWidget(m_changeButton);
    rowButtons->addWidget(m_removeButton);
    rowButtons->addStretch();
    rightColumn->addLayout(rowButtons);
    layout->addLayout(rightColumn, 1);

    // Frame layout map, under both panes so it gets the full dialog width.
    m_bitGroup = new QGroupBox(tr("Frame Layout"));
    auto *bitLayout = new QVBoxLayout(m_bitGroup);
    m_bitTable = new BitLayoutTable;
    // A scroll area's own sizeHint is generous; left alone it would push the
    // dialog's minimum height past a 768-tall screen. It scrolls, so a small
    // floor is enough — the frame map is the first thing given spare height.
    m_bitTable->setMinimumHeight(110);
    m_bitTable->setSizeAdjustPolicy(QAbstractScrollArea::AdjustIgnored);
    // The map drives the list as well as following it: clicking a coloured cell
    // is often how you find out which channel owns a bit you didn't expect.
    connect(m_bitTable, &BitLayoutTable::rowClicked, this, [this](int index) {
        if (index >= 0 && index < m_channelList->count())
            m_channelList->setCurrentRow(index);
    });
    bitLayout->addWidget(m_bitTable, 1);
    m_bitCaption = new QLabel;
    m_bitCaption->setWordWrap(true);
    bitLayout->addWidget(m_bitCaption);
    pageLayout->addWidget(m_bitGroup, 1);
}

// The CRC8 tab: the recipe for the checksum a Transmit CRC8 section stamps into
// one byte of the frame it composes. Populated straight from m_section like the
// other two tabs, and read back in syncParametersFromUi.
void SectionEditorDialog::buildCrcTab(QWidget *page)
{
    auto *layout = new QVBoxLayout(page);

    // The frame bytes a recipe may name: 0..63 on a CAN Triple 2.0 (its
    // capacity report states CRC8 features), 0..7 on the CAN Triple. Never
    // fewer than the bytes the section already names, so a section opened
    // against a target that cannot run it shows its recipe as it is, for
    // validation to flag, instead of the combos quietly rewriting it on OK.
    const DeviceCapacity &target = m_config->capacity();
    int maxByte = qMax(target.crc8MaxByte(), m_section.crcByteLocation);
    for (const CommsSection::CrcElement &e : m_section.crcElements) {
        if (e.type == CommsSection::CrcElement::Data || e.type == CommsSection::CrcElement::DataRun)
            maxByte = qMax(maxByte, e.value);
        if (e.type == CommsSection::CrcElement::DataRun)
            maxByte = qMax(maxByte, e.last);
    }
    maxByte = qBound(7, maxByte, 63);
    m_crcMaxByte = maxByte;
    // The elements a rule takes on the target: 15, or 70 on a CAN Triple 2.0
    // whose rules run on into more records (long rules). Never fewer than the
    // section already has, for the bytes' reason above.
    m_crcMaxElements = qMax(target.crc8MaxElements(), int(m_section.crcElements.size()));
    // One list of the bytes for every row's byte combos to share: seventy rows
    // of three would otherwise build thirteen thousand items at every open.
    m_crcByteModel = new QStandardItemModel(this);
    for (int b = 0; b <= maxByte; ++b) {
        auto *item = new QStandardItem(tr("Byte %1").arg(b));
        item->setData(b, Qt::UserRole);
        m_crcByteModel->appendRow(item);
    }

    auto *paramGroup = new QGroupBox(tr("Checksum"));
    auto *grid = new QGridLayout(paramGroup);
    grid->setColumnStretch(1, 1);
    int r = 0;
    // THE CHECKSUM RULE (a CAN Triple 2.0 from 2.1.0): beside a CRC-8 at a
    // byte, a CRC-16, a SUM or an XOR of 4..16 bits at any bit, negated, of
    // nibbles, with the frame's length and a Data ID among its elements.
    const bool rule = targetHas(target, TargetFeature::ChecksumAlgorithms);
    const QString lacksRule = targetLacksText(target, TargetFeature::ChecksumAlgorithms);

    // Channel + Select… — the AddChannelDialog pattern, and its rule with it:
    // the box DISPLAYS "Name Unit" and REMEMBERS the bare name, so it is set
    // through setChannelField() and read through channelField(), never text().
    grid->addWidget(new QLabel(tr("Channel :")), r, 0);
    m_crcChannelEdit = new QLineEdit;
    m_crcChannelEdit->setReadOnly(true);
    ct::setChannelField(m_crcChannelEdit, m_section.crcChannel, m_config->catalog());
    grid->addWidget(m_crcChannelEdit, r, 1, 1, 2);
    m_crcSelectButton = new QPushButton(tr("Select…"));
    m_crcSelectButton->setToolTip(
        tr("The channel the computed checksum is published to, so the value on the wire "
           "is watchable like any other channel."));
    connect(m_crcSelectButton, &QPushButton::clicked, this,
            &SectionEditorDialog::onSelectCrcChannel);
    grid->addWidget(m_crcSelectButton, r, 3);
    ++r;

    grid->addWidget(new QLabel(tr("Algorithm :")), r, 0);
    {
        auto *algoRow = new QHBoxLayout;
        m_crcAlgoCombo = new QComboBox;
        m_crcAlgoCombo->addItem(tr("CRC"), int(CHKALGO_CRC));
        m_crcAlgoCombo->addItem(tr("Sum"), int(CHKALGO_SUM));
        m_crcAlgoCombo->addItem(tr("XOR"), int(CHKALGO_XOR));
        // Index is the algorithm; SUM and XOR greyed where the target lacks them,
        // unless the section already uses one.
        if (auto *model = qobject_cast<QStandardItemModel *>(m_crcAlgoCombo->model()))
            for (int a = CHKALGO_SUM; a <= CHKALGO_XOR; ++a)
                if (!rule && m_section.crcAlgorithm != a) {
                    model->item(a)->setEnabled(false);
                    model->item(a)->setToolTip(lacksRule);
                }
        m_crcAlgoCombo->setCurrentIndex(qBound(0, m_section.crcAlgorithm, int(CHKALGO_XOR)));
        m_crcAlgoCombo->setToolTip(
            tr("CRC: the polynomial division below, 8 or 16 bits. Sum: the elements' bytes "
               "added up from the start value. XOR: XORed together from it."));
        algoRow->addWidget(m_crcAlgoCombo);
        algoRow->addSpacing(12);
        algoRow->addWidget(new QLabel(tr("Width :")));
        m_crcWidthSpin = new QSpinBox;
        m_crcWidthSpin->setSuffix(tr(" bits"));
        algoRow->addWidget(m_crcWidthSpin);
        algoRow->addSpacing(12);
        m_crcNegateCheck = new QCheckBox(tr("Negate"));
        m_crcNegateCheck->setChecked(m_section.crcNegate);
        m_crcNegateCheck->setToolTip(rule ? tr("A Sum or an XOR negated (two's complement) "
                                               "before the final XOR: Honda's 8 minus the sum "
                                               "is a negated Sum from 8.")
                                          : lacksRule);
        algoRow->addWidget(m_crcNegateCheck);
        m_crcNibblesCheck = new QCheckBox(tr("Nibbles"));
        m_crcNibblesCheck->setChecked(m_section.crcNibbles);
        m_crcNibblesCheck->setToolTip(rule ? tr("A Sum or an XOR of each byte's two nibbles "
                                                "rather than of whole bytes.")
                                           : lacksRule);
        algoRow->addWidget(m_crcNibblesCheck);
        algoRow->addStretch();
        grid->addLayout(algoRow, r, 1, 1, 3);
        // A CRC is 8 or 16 bits; a Sum or an XOR 4 to 16 (where the target runs
        // them: 8 elsewhere). The width decides how many digits the constants
        // show, and the map's shading follows it.
        const auto fitWidth = [this, rule]() {
            const bool crc = m_crcAlgoCombo->currentData().toInt() == CHKALGO_CRC;
            const QSignalBlocker blocked(m_crcWidthSpin);
            const int was = m_crcWidthSpin->value();
            if (crc) {
                m_crcWidthSpin->setRange(8, (rule || m_section.crcWidth > 8) ? 16 : 8);
                m_crcWidthSpin->setSingleStep(8);
                m_crcWidthSpin->setValue(was > 8 ? 16 : 8);
            } else {
                m_crcWidthSpin->setRange(4, 16);
                m_crcWidthSpin->setSingleStep(1);
                m_crcWidthSpin->setValue(qBound(4, was, 16));
            }
        };
        m_crcWidthSpin->setRange(4, 16);
        m_crcWidthSpin->setValue(m_section.crcWidth);
        fitWidth();
        connect(m_crcAlgoCombo, &QComboBox::currentIndexChanged, this, [this, fitWidth]() {
            fitWidth();
            applyCrcEnablement(protocolFieldsEnabled());
            refreshBitTable();
        });
        connect(m_crcWidthSpin, &QSpinBox::valueChanged, this, [this]() {
            const bool wide = m_crcWidthSpin->value() > 8;
            reformatHexWordEdit(m_crcPolyEdit, m_section.crcPolynomial, wide);
            reformatHexWordEdit(m_crcInitEdit, m_section.crcInitValue, wide);
            reformatHexWordEdit(m_crcXorEdit, m_section.crcFinalXor, wide);
            refreshBitTable();
        });
        m_crcWidthSpin->setToolTip(rule ? tr("How many bits the checksum is: a CRC 8 or 16, "
                                             "a Sum or an XOR 4 to 16.")
                                        : lacksRule);
    }
    ++r;

    grid->addWidget(new QLabel(tr("Byte Location :")), r, 0);
    m_crcByteCombo = new QComboBox;
    // "Byte N" — the same words the frame map's row headers use, because this
    // combo and the map's shaded row are one fact in two places.
    for (int b = 0; b <= maxByte; ++b)
        m_crcByteCombo->addItem(tr("Byte %1").arg(b), b);
    m_crcByteCombo->setCurrentIndex(qBound(0, m_section.crcByteLocation, maxByte));
    m_crcByteCombo->setToolTip(
        tr("Which byte of the frame the checksum is stamped into, after every other byte "
           "is final. Shown shaded in the Channels tab's frame layout map; it must lie "
           "inside the Message Length."));
    // The map's shading has to follow this combo live: the map is how the user
    // judges whether the location collides with a channel, and a map that only
    // catches up on OK would defeat the point of shading it at all.
    connect(m_crcByteCombo, &QComboBox::currentIndexChanged, this,
            &SectionEditorDialog::refreshBitTable);
    {
        auto *placeRow = new QHBoxLayout;
        placeRow->addWidget(m_crcByteCombo);
        placeRow->addWidget(new QLabel(tr("Bit :")));
        // Where in the byte its least significant bit is (2.1.0): a nibble in
        // a byte's high half is bit 4. In the message's byte order (Parameters
        // > Alignment) when it is wider than what is left of the byte.
        m_crcBitSpin = new QSpinBox;
        m_crcBitSpin->setRange(0, 7);
        m_crcBitSpin->setValue(qBound(0, m_section.crcBitOffset, 7));
        m_crcBitSpin->setToolTip(
            rule ? tr("The bit of that byte the checksum's least significant bit is in: 0 for "
                      "a checksum filling the byte, 4 for one in its high nibble. Wider than "
                      "the rest of the byte, it runs on in the message's byte order, as a "
                      "channel does.")
                 : lacksRule);
        connect(m_crcBitSpin, &QSpinBox::valueChanged, this,
                &SectionEditorDialog::refreshBitTable);
        placeRow->addWidget(m_crcBitSpin);
        placeRow->addStretch();
        grid->addLayout(placeRow, r, 1, 1, 3);
    }
    ++r;

    // Polynomial / Init / Final XOR: the standard CRC-8 parameterisation, as
    // hex line edits rather than spin boxes — CRC constants are quoted in hex
    // everywhere they are published, and 29 is not how anyone knows 0x1D.
    // The fallback is a pointer-to-member so editingFinished reformats against
    // the value the SECTION currently holds (which syncParametersFromUi keeps
    // fresh), the same recovery reformatAddress gives the base address.
    // Up to four digits from 2.1.0: a CRC-16's constants (0x1021), shown with
    // four where the rule is wider than 8 bits.
    const auto addHexRow = [&](const QString &label, const QString &tip,
                               int CommsSection::*field) {
        grid->addWidget(new QLabel(label), r, 0);
        auto *edit = new QLineEdit;
        edit->setValidator(new QRegularExpressionValidator(
            QRegularExpression(QStringLiteral("(0[xX])?[0-9A-Fa-f]{1,4}")), this));
        edit->setToolTip(tip);
        reformatHexWordEdit(edit, m_section.*field, m_section.crcWidth > 8); // initial fill
        connect(edit, &QLineEdit::editingFinished, this, [this, edit, field]() {
            reformatHexWordEdit(edit, m_section.*field, m_crcWidthSpin->value() > 8);
        });
        grid->addWidget(edit, r, 1);
        ++r;
        return edit;
    };
    m_crcPolyEdit = addHexRow(
        tr("Polynomial :"),
        tr("A CRC's generator polynomial with the top term implicit — the firmware's "
           "convention. 0x1D is SAE J1850, 0x07 plain CCITT, 0x2F AUTOSAR; for a 16-bit CRC "
           "0x1021 is CCITT and 0x8005 the IBM/ARC one. A Sum or an XOR has none."),
        &CommsSection::crcPolynomial);
    m_crcInitEdit = addHexRow(tr("Init Value :"),
                              tr("The register's starting value: a CRC's seed, a Sum's or an "
                                 "XOR's start. SAE J1850 uses 0xFF, plain CCITT 0x00."),
                              &CommsSection::crcInitValue);
    m_crcXorEdit = addHexRow(tr("Final XOR :"),
                             tr("XORed onto the result after the last element (and, for a "
                                "negated Sum or XOR, after the negation). SAE J1850 uses 0xFF, "
                                "plain CCITT 0x00."),
                             &CommsSection::crcFinalXor);

    grid->addWidget(new QLabel(tr("Ref In :")), r, 0);
    m_crcRefInCheck = new QCheckBox;
    m_crcRefInCheck->setToolTip(
        tr("Reflect (bit-reverse) each input byte before it enters the register."));
    m_crcRefInCheck->setChecked(m_section.crcRefIn);
    grid->addWidget(m_crcRefInCheck, r, 1);
    ++r;
    grid->addWidget(new QLabel(tr("Ref Out :")), r, 0);
    m_crcRefOutCheck = new QCheckBox;
    m_crcRefOutCheck->setToolTip(tr("Reflect the register before the final XOR."));
    m_crcRefOutCheck->setChecked(m_section.crcRefOut);
    grid->addWidget(m_crcRefOutCheck, r, 1);
    ++r;

    // THE DATA ID LIST (2.1.0; AUTOSAR E2E profile 2, VW's MQB): sixteen bytes,
    // one for each value of the frame's 4-bit counter, the one a Data ID
    // element picks. Shown while an element is a Data ID (applyCrcEnablement).
    m_crcDataIdsLabel = new QLabel(tr("Data IDs :"));
    grid->addWidget(m_crcDataIdsLabel, r, 0);
    m_crcDataIdsEdit = new QLineEdit(dataIdsText(m_section.crcDataIds));
    m_crcDataIdsEdit->setValidator(new QRegularExpressionValidator(
        QRegularExpression(QStringLiteral("[0-9A-Fa-f ]{0,47}")), this));
    m_crcDataIdsEdit->setPlaceholderText(
        QStringLiteral("00 11 22 33 44 55 66 77 88 99 AA BB CC DD EE FF"));
    m_crcDataIdsEdit->setToolTip(
        tr("Sixteen bytes in hex, the Data ID for counter value 0 first: the one a Data ID "
           "element feeds is picked by the counter in the frame, as AUTOSAR's E2E profile 2 "
           "and VW's MQB checksums do. IDs not given are 0."));
    grid->addWidget(m_crcDataIdsEdit, r, 1, 1, 3);
    ++r;

    layout->addWidget(paramGroup);

    auto *elemGroup = new QGroupBox(tr("Checksum Input"));
    auto *elemLayout = new QVBoxLayout(elemGroup);

    auto *countRow = new QHBoxLayout;
    countRow->addWidget(new QLabel(tr("Element Count :")));
    m_crcCountSpin = new ct::HexSpinBox;
    m_crcCountSpin->setRange(0, m_crcMaxElements);
    // Typed, not spun — the arrows are off by request, this is a number you
    // know, not one you nudge. The range starts at ZERO: an element-less
    // recipe is legal (nothing feeds the register, so the stamp degenerates to
    // the constant init/final-XOR transform — the validator flags it in case
    // it is a half-finished recipe, the mapper transports it). A fresh section
    // therefore opens with no element rows, and rows appear as a count is
    // typed.
    // No arrows, and at least four digits wide so "70" types comfortably:
    // both are the application's rule (field_widths.h).
    m_crcCountSpin->setButtonSymbols(QAbstractSpinBox::NoButtons);
    m_crcCountSpin->setValue(qBound(0, int(m_section.crcElements.size()), m_crcMaxElements));
    {
        QString tip = tr("How many of the element rows below feed the checksum, in order: up to %1 "
                         "here. An ID, Data or Raw Value element contributes one byte; on a CAN "
                         "Triple 2.0, ID (Whole) contributes the identifier's bytes and Data Run a "
                         "range of the frame's bytes, and a rule takes up to 70 elements.")
                          .arg(m_crcMaxElements);
        if (!targetHas(target, TargetFeature::Crc8LongRules))
            tip += tr("\n\nMore than %1: ").arg(m_crcMaxElements)
                   + targetLacksText(target, TargetFeature::Crc8LongRules);
        m_crcCountSpin->setToolTip(tip);
    }
    connect(m_crcCountSpin, &QSpinBox::valueChanged, this, [this](int count) {
        ensureCrcRows(count);
        applyCrcEnablement(protocolFieldsEnabled());
    });
    countRow->addWidget(m_crcCountSpin);
    countRow->addStretch();
    elemLayout->addLayout(countRow);

    // The element rows in one grid, a per-row stack for the value side, built
    // as Element Count first reaches them (ensureCrcRows). Deliberately no
    // add/remove churn: rows past Element Count are HIDDEN (applyCrcEnablement),
    // but their widgets keep their contents — a count lowered by accident and
    // raised again hands the user their elements back instead of fresh
    // defaults.
    auto *rowsHost = new QWidget;
    m_crcRowsGrid = new QGridLayout(rowsHost);
    m_crcRowsGrid->setContentsMargins(0, 0, 0, 0);
    // No stretch on the widget columns: every field hugs its own text — the
    // type combo already did, the value side must match — and the leftover
    // width pools in the empty trailing column instead of ballooning the
    // right-hand field across the tab.
    m_crcRowsGrid->setColumnStretch(3, 1);
    ensureCrcRows(m_crcCountSpin->value());

    // Rows of combos outrun a 768-tall screen once the recipe group
    // sits above them, and a grid does not scroll — the same arithmetic that
    // capped the frame map's size hint. Scrolling here keeps this tab from
    // setting the whole dialog's minimum height.
    auto *scroll = new QScrollArea;
    scroll->setWidget(rowsHost);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    elemLayout->addWidget(scroll, 1);
    layout->addWidget(elemGroup, 1);
}

void SectionEditorDialog::ensureCrcRows(int count)
{
    if (!m_crcRowsGrid)
        return;
    count = qBound(0, count, m_crcMaxElements);
    const DeviceCapacity &target = m_config->capacity();
    while (m_crcRows.size() < count) {
        const int i = int(m_crcRows.size());
        CrcRow row;
        // Data / Byte 0 for a slot the section does not fill — the default the
        // contract names, and safer than a zeroed struct's accidents would be if
        // the encoding ever changed: a frame byte, not a surprise ID byte.
        CommsSection::CrcElement initial;
        if (i < m_section.crcElements.size())
            initial = m_section.crcElements.at(i);

        row.label = new QLabel(tr("Element %1 :").arg(i + 1));
        m_crcRowsGrid->addWidget(row.label, i, 0);

        row.type = new QComboBox;
        // Item order matches CrcElement::Type's encoding, and the stack's pages
        // are added in the same order — which is what lets an index drive all
        // three with no mapping table to fall out of step.
        row.type->addItem(tr("ID"), int(CommsSection::CrcElement::Id));
        row.type->addItem(tr("Data"), int(CommsSection::CrcElement::Data));
        row.type->addItem(tr("Raw Value"), int(CommsSection::CrcElement::Raw));
        row.type->addItem(tr("ID (Whole)"), int(CommsSection::CrcElement::IdAll));
        row.type->addItem(tr("Data Run"), int(CommsSection::CrcElement::DataRun));
        // 2.1.0: the frame's length in bytes (Toyota's), and the Data ID the
        // frame's counter picks from the list above (AUTOSAR E2E profile 2).
        row.type->addItem(tr("Frame Length"), int(CommsSection::CrcElement::Length));
        row.type->addItem(tr("Data ID"), int(CommsSection::CrcElement::DataId));
        // Past the first three, the CAN Triple 2.0's (its capacity report says
        // so): a firmware without them skips the element and stamps a different
        // CRC. Greyed where the target lacks them rather than left out, so an
        // item's index stays its type, and a section that already uses one
        // shows it.
        if (auto *model = qobject_cast<QStandardItemModel *>(row.type->model())) {
            if (!targetHas(target, TargetFeature::Crc8WholeId)) {
                model->item(int(CommsSection::CrcElement::IdAll))->setEnabled(false);
                model->item(int(CommsSection::CrcElement::IdAll))
                    ->setToolTip(targetLacksText(target, TargetFeature::Crc8WholeId));
            }
            if (!targetHas(target, TargetFeature::Crc8DataRuns)) {
                model->item(int(CommsSection::CrcElement::DataRun))->setEnabled(false);
                model->item(int(CommsSection::CrcElement::DataRun))
                    ->setToolTip(targetLacksText(target, TargetFeature::Crc8DataRuns));
            }
            if (!targetHas(target, TargetFeature::ChecksumAlgorithms))
                for (const int t : {int(CommsSection::CrcElement::Length),
                                    int(CommsSection::CrcElement::DataId)}) {
                    model->item(t)->setEnabled(false);
                    model->item(t)->setToolTip(
                        targetLacksText(target, TargetFeature::ChecksumAlgorithms));
                }
        }
        row.type->setSizeAdjustPolicy(QComboBox::AdjustToContents);
        m_crcRowsGrid->addWidget(row.type, i, 1);

        row.stack = new QStackedWidget;
        // The stack's default policy lets it grow vertically, and inside a
        // widgetResizable scroll area a nearly-empty grid has height to hand
        // out — the combos refuse it (their vertical hint is Fixed), the stack
        // would take it and tower over its own row. Its faces are all one
        // combo tall; hold it there.
        row.stack->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
        row.id = new QComboBox;
        // Which byte of the CAN identifier feeds the CRC — spelt as the shift
        // the firmware performs, because that is how OEM checksum specs quote it.
        row.id->addItem(tr("ID"), 0);
        row.id->addItem(tr("ID >> 8"), 1);
        row.id->addItem(tr("ID >> 16"), 2);
        row.id->addItem(tr("ID >> 24"), 3);
        row.id->setSizeAdjustPolicy(QComboBox::AdjustToContents);
        row.stack->addWidget(row.id);
        row.data = new QComboBox;
        row.data->setModel(m_crcByteModel);
        row.data->setSizeAdjustPolicy(QComboBox::AdjustToContents);
        row.stack->addWidget(row.data);
        row.raw = new QLineEdit;
        row.raw->setValidator(new QRegularExpressionValidator(
            QRegularExpression(QStringLiteral("(0[xX])?[0-9A-Fa-f]{1,2}")), this));
        row.raw->setToolTip(tr("A literal byte fed to the CRC as-is (e.g. 0x5A)."));
        // A QLineEdit's default hint is paragraph-wide; the domain is four
        // characters. Font-sized like the count spin, so the value column's
        // width is the widest of its three faces, not the widest of the tab.
        row.raw->setFixedWidth(row.raw->fontMetrics().horizontalAdvance(QStringLiteral("0x00"))
                               + 24);
        row.stack->addWidget(row.raw);

        // ID (Whole): how many bytes of the identifier, and which end first.
        auto *idAllPage = new QWidget;
        auto *idAllRow = new QHBoxLayout(idAllPage);
        idAllRow->setContentsMargins(0, 0, 0, 0);
        row.idBytes = new QComboBox;
        row.idBytes->addItem(tr("By Frame (2 or 4 Bytes)"), 0);
        for (int n = 1; n <= 4; ++n)
            row.idBytes->addItem(n == 1 ? tr("1 Byte") : tr("%1 Bytes").arg(n), n);
        row.idBytes->setToolTip(
            tr("How many bytes of the identifier feed the CRC. By Frame is 2 for an "
               "11-bit identifier and 4 for a 29-bit one."));
        row.idOrder = new QComboBox;
        row.idOrder->addItem(tr("MSB First"), false);
        row.idOrder->addItem(tr("LSB First"), true);
        row.idOrder->setToolTip(
            tr("Which end of the identifier goes first: MSB First feeds 0x18DAF110 as "
               "0x18, 0xDA, 0xF1, 0x10."));
        for (QComboBox *c : {row.idBytes, row.idOrder}) {
            c->setSizeAdjustPolicy(QComboBox::AdjustToContents);
            idAllRow->addWidget(c);
        }
        idAllRow->addStretch();
        row.stack->addWidget(idAllPage);

        // Data Run: the first byte to the last, in either direction.
        auto *runPage = new QWidget;
        auto *runRow = new QHBoxLayout(runPage);
        runRow->setContentsMargins(0, 0, 0, 0);
        row.runFirst = new QComboBox;
        row.runLast = new QComboBox;
        const QString runTip =
            tr("Every frame byte from the first to the last, in that order — counting "
               "down when the first is the higher — with the CRC's own byte left out "
               "wherever it falls.");
        for (QComboBox *c : {row.runFirst, row.runLast}) {
            c->setModel(m_crcByteModel);
            c->setToolTip(runTip);
            c->setSizeAdjustPolicy(QComboBox::AdjustToContents);
        }
        runRow->addWidget(row.runFirst);
        runRow->addWidget(new QLabel(tr("to")));
        runRow->addWidget(row.runLast);
        runRow->addStretch();
        row.stack->addWidget(runPage);
        // Frame Length: nothing to choose — the frame's own length in bytes.
        row.stack->addWidget(new QWidget);
        // Data ID: the byte the frame's 4-bit counter is in, and which nibble.
        auto *dataIdPage = new QWidget;
        auto *dataIdRow = new QHBoxLayout(dataIdPage);
        dataIdRow->setContentsMargins(0, 0, 0, 0);
        row.dataIdByte = new QComboBox;
        row.dataIdByte->setModel(m_crcByteModel);
        row.dataIdNibble = new QComboBox;
        row.dataIdNibble->addItem(tr("Low Nibble"), false);
        row.dataIdNibble->addItem(tr("High Nibble"), true);
        const QString dataIdTip = tr("Where the frame's 4-bit counter is: its value picks the "
                                     "Data ID fed, from the list above.");
        for (QComboBox *c : {row.dataIdByte, row.dataIdNibble}) {
            c->setToolTip(dataIdTip);
            c->setSizeAdjustPolicy(QComboBox::AdjustToContents);
            dataIdRow->addWidget(c);
        }
        dataIdRow->addStretch();
        row.stack->addWidget(dataIdPage);
        m_crcRowsGrid->addWidget(row.stack, i, 2);

        // Every side is primed, not only the one the type names: the element's
        // value lands on its own side, the other two show defaults, so trying a
        // different type mid-edit starts somewhere sensible instead of at
        // whatever the last visit left behind.
        const int maxByte = m_crcMaxByte;
        row.id->setCurrentIndex(
            initial.type == CommsSection::CrcElement::Id ? qBound(0, initial.value, 3) : 0);
        row.data->setCurrentIndex(
            initial.type == CommsSection::CrcElement::Data ? qBound(0, initial.value, maxByte)
                                                           : 0);
        row.idBytes->setCurrentIndex(
            initial.type == CommsSection::CrcElement::IdAll ? qBound(0, initial.value, 4) : 0);
        row.idOrder->setCurrentIndex(
            initial.type == CommsSection::CrcElement::IdAll && initial.lsbFirst ? 1 : 0);
        // A new run starts as the whole message: Byte 0 to its last byte.
        row.runFirst->setCurrentIndex(
            initial.type == CommsSection::CrcElement::DataRun ? qBound(0, initial.value, maxByte)
                                                              : 0);
        row.runLast->setCurrentIndex(
            initial.type == CommsSection::CrcElement::DataRun
                ? qBound(0, initial.last, maxByte)
                : qBound(0, m_section.messageLengthBytes - 1, maxByte));
        reformatHexByteEdit(row.raw,
                            initial.type == CommsSection::CrcElement::Raw ? initial.value : 0);
        row.dataIdByte->setCurrentIndex(
            initial.type == CommsSection::CrcElement::DataId ? qBound(0, initial.value, maxByte)
                                                             : 0);
        row.dataIdNibble->setCurrentIndex(
            initial.type == CommsSection::CrcElement::DataId && initial.highNibble ? 1 : 0);

        const int typeIndex = qBound(0, initial.type, int(CommsSection::CrcElement::DataId));
        row.type->setCurrentIndex(typeIndex);
        row.stack->setCurrentIndex(typeIndex);
        m_crcRows.append(row);
        // Connected once the row is in m_crcRows, which the handlers index.
        connect(row.raw, &QLineEdit::editingFinished, this, [this, i]() {
            // Fall back to what the section holds for this slot — kept fresh by
            // syncParametersFromUi — matching the other hex fields' recovery.
            const auto &elems = m_section.crcElements;
            const bool wasRaw = i < elems.size()
                                && elems.at(i).type == CommsSection::CrcElement::Raw;
            reformatHexByteEdit(m_crcRows[i].raw, wasRaw ? elems.at(i).value : 0);
        });
        connect(row.type, &QComboBox::currentIndexChanged, this, [this, i](int index) {
            m_crcRows[i].stack->setCurrentIndex(index);
            applyCrcEnablement(protocolFieldsEnabled()); // the Data ID list's row
        });
    }
    // The vertical twin of the trailing stretch column: with most rows hidden
    // behind a low Element Count, the viewport's spare height pools in this
    // empty row below the last one built, so the visible rows pack to the top
    // at combo height instead of drifting apart to share the space.
    m_crcRowsGrid->setRowStretch(m_crcStretchRow, 0);
    m_crcStretchRow = int(m_crcRows.size());
    m_crcRowsGrid->setRowStretch(m_crcStretchRow, 1);
}

void SectionEditorDialog::onSelectCrcChannel()
{
    // The CRC WRITES this channel — the stamped checksum is published through
    // it — so this is an OUTPUT pick and gets pickOutput's duplicate-writer
    // rule, exactly as a receive row's channel does. Synced first so liveView()
    // shows the picker this section as it is on screen, not as it was on the
    // last add-row.
    syncParametersFromUi();
    const QString current = ct::channelField(m_crcChannelEdit);
    const QString picked = SelectChannelDialog::pickOutput(m_config, current, this, liveView());
    if (picked.isEmpty())
        return;
    // Relabelled AFTER the pick (add_channel_dialog does the same): the picker's
    // New…/Edit… can change a channel's unit, and the field must show the unit
    // it now has. A rename needs nothing extra here — renameOpenChannelFields
    // re-points every field set through setChannelField, this one included.
    ct::setChannelField(m_crcChannelEdit, picked, m_config->catalog());
}

// The tier's verdict over the whole CRC tab, plus the element rows' own gate.
// Widget-level like the Parameters sweep, so a Read Only section still SHOWS
// its recipe with everything dead — the same "visible but not editable" the
// rest of the dialog gives.
void SectionEditorDialog::applyCrcEnablement(bool editable)
{
    // The Parameters tab fires onDeviceChanged during construction, before this
    // tab exists — the same window the m_singleRadio guard covers.
    if (!m_crcChannelEdit)
        return;
    const bool live = editable
                      && SectionDevice(m_deviceCombo->currentData().toInt())
                             == SectionDevice::TransmitCrc8;
    m_crcChannelEdit->setEnabled(live);
    m_crcSelectButton->setEnabled(live);
    m_crcByteCombo->setEnabled(live);
    // The checksum rule's controls (2.1.0): live where the target runs it, or
    // where the section already uses one, so it can be moved back off it.
    const bool rule = targetHas(m_config->capacity(), TargetFeature::ChecksumAlgorithms);
    const bool crc = m_crcAlgoCombo->currentData().toInt() == CHKALGO_CRC;
    m_crcAlgoCombo->setEnabled(live);
    m_crcWidthSpin->setEnabled(live && (rule || m_crcWidthSpin->value() != 8));
    m_crcBitSpin->setEnabled(live && (rule || m_crcBitSpin->value() != 0));
    m_crcNegateCheck->setEnabled(live && !crc && (rule || m_crcNegateCheck->isChecked()));
    m_crcNibblesCheck->setEnabled(live && !crc && (rule || m_crcNibblesCheck->isChecked()));
    m_crcPolyEdit->setEnabled(live && crc);
    m_crcInitEdit->setEnabled(live);
    m_crcXorEdit->setEnabled(live);
    m_crcRefInCheck->setEnabled(live && crc);
    m_crcRefOutCheck->setEnabled(live && crc);
    m_crcCountSpin->setEnabled(live);
    const int count = m_crcCountSpin->value();
    ensureCrcRows(count);
    // The Data ID list's row, while an element in use is a Data ID.
    bool usesDataId = false;
    for (int i = 0; i < qMin(count, int(m_crcRows.size())); ++i)
        usesDataId = usesDataId
                     || m_crcRows.at(i).type->currentData().toInt()
                            == int(CommsSection::CrcElement::DataId);
    m_crcDataIdsLabel->setVisible(usesDataId);
    m_crcDataIdsEdit->setVisible(usesDataId);
    m_crcDataIdsEdit->setEnabled(live);
    for (int i = 0; i < m_crcRows.size(); ++i) {
        // Rows past Element Count are not shown at all — the tab presents
        // exactly the recipe's length, because only the first `count` rows are
        // read back. The hidden widgets keep their contents (see buildCrcTab).
        // Enablement stays the tier's: a locked section shows its rows dead.
        const bool rowUsed = i < count;
        const CrcRow &row = m_crcRows.at(i);
        row.label->setVisible(rowUsed);
        row.type->setVisible(rowUsed);
        row.stack->setVisible(rowUsed);
        row.label->setEnabled(live);
        row.type->setEnabled(live);
        row.stack->setEnabled(live);
    }
}

// Re-lays the whole map. The frame shape is read straight off the Parameters
// widgets rather than m_section, because the map has to follow a length being
// typed — the section itself is only synced when a row is added or on OK.
void SectionEditorDialog::refreshBitTable()
{
    if (!m_bitTable)
        return;
    const QList<CommsChannelRow> *rows = activeRowList();
    const auto device = SectionDevice(m_deviceCombo->currentData().toInt());
    // A Transmit CRC8 section composes a frame like any transmit message, so the
    // map is its Message Length, not the bus's frame kind.
    const bool transmit =
        device == SectionDevice::TransmitMessage || device == SectionDevice::TransmitCrc8;
    // A UDS request's map is its response, as long as the Response Length says.
    const bool uds = device == SectionDevice::UdsRequest;
    bool lengthOk = false;
    const int typed = ct::parseIntText(m_lengthEdit->text(), &lengthOk);
    const int length = qBound(0, lengthOk ? typed : m_section.messageLengthBytes,
                              uds ? UDS_RESPONSE_MAX : 64);

    // A transmit message IS the frame it composes, so its Message Length is the
    // whole story. A receive message takes whatever the sender puts on the
    // wire, so lay out the frame the bus can carry — 8 bytes classic, 64 CAN FD
    // — and grey the bytes past this message's own length, which is the point
    // beyond which nothing is extracted. qMax keeps a length that exceeds the
    // frame kind (its own validation Error) visible rather than cropping the
    // signals sitting in it.
    const int frameBytes = (transmit || uds) ? length : (m_fdCheck->isChecked() ? 64 : 8);
    const int byteCount = qBound(1, qMax(frameBytes, length), 64);

    const auto alignment = SectionAlignment(m_alignmentCombo->currentData().toInt());
    const QList<CommsChannelRow> frameRows = rows ? *rows : QList<CommsChannelRow>();

    // Units for the names the map is about to draw in its tooltips and caption.
    // Set BEFORE setFrame(), which recolours — and so reads them — on its way
    // out. The rows themselves keep the bare name; this map is display only.
    QVariantMap labels;
    for (const CommsChannelRow &row : frameRows)
        labels.insert(row.channelName, m_config->catalog().labelFor(row.channelName));
    m_bitTable->setProperty(kChannelLabelsProperty, labels);

    // The CRC byte is reserved BEFORE any channel is placed, which is the whole
    // reason the map is told about it: the user routing channels around it needs
    // to see it while placing, not meet it as a validation finding after OK.
    // Read from the combo so the shading follows a location being changed live;
    // from m_section only in the construction window before buildCrcTab has run
    // (the section is only synced on add-row / OK, like the length above).
    const int crcByte = device != SectionDevice::TransmitCrc8
                            ? -1
                            : (m_crcByteCombo ? m_crcByteCombo->currentData().toInt()
                                              : m_section.crcByteLocation);

    // A compound identifier's SELECTOR is reserved for exactly the same reason
    // and was not being shown at all. Built through ct::reservedBits() so the
    // bits the map shades and the bits accept() refuses a channel on are the
    // same set by construction, computed once in frame_layout.cpp.
    //
    // Against a PROBE rather than m_section: the device kind and the CRC byte
    // are read from live widgets (the section is only synced on add-row / OK),
    // while the identifier's offset and mask are already live in m_section
    // because CompoundIdentifierDialog::apply() writes straight into it.
    //
    // Only the CURRENT identifier's selector, matching the map's one-variant-at-
    // a-time view above: another identifier's selector is stamped into another
    // frame, and shading it here would claim bits this variant leaves free.
    CommsSection probe = m_section;
    probe.device = device;
    probe.alignment = alignment;
    if (crcByte >= 0)
        probe.crcByteLocation = crcByte;
    // The checksum rule's width and bit, and the alive counter (2.1.0), from
    // their widgets too, so the shading follows them as they are typed.
    if (m_crcAlgoCombo) {
        probe.crcAlgorithm = m_crcAlgoCombo->currentData().toInt();
        probe.crcWidth = m_crcWidthSpin->value();
        probe.crcBitOffset = m_crcBitSpin->value();
    }
    if (m_counterCheck) {
        probe.counterEnabled = m_counterCheck->isChecked();
        probe.counterStartBit = m_counterStartSpin->value();
        probe.counterBits = m_counterBitsSpin->value();
    }
    const int reservedIdent = m_section.compound ? currentIdentRole() : -1;
    m_bitTable->setReservedBits(reservedBits(probe, reservedIdent));
    m_bitTable->setFrame(frameRows, alignment, byteCount, length);

    // A compound section's identifiers are mutually exclusive frame variants —
    // they may reuse the same bits on purpose — so the map shows ONE identifier
    // at a time and says which, rather than piling every variant into one grid
    // and inventing overlaps. This is the same slice validation checks.
    QString title = transmit
                        ? tr("Frame Layout — %1-byte message, %2").arg(length).arg(
                              alignmentWord(alignment))
                        : tr("Frame Layout — %1-byte frame, this message reads %2, %3")
                              .arg(byteCount)
                              .arg(length == 1 ? tr("1 byte") : tr("%1 bytes").arg(length))
                              .arg(alignmentWord(alignment));
    if (m_section.compound) {
        const int role = currentIdentRole();
        title += role >= 0 ? tr("  ·  ID %1 only").arg(role + 1)
                           : tr("  ·  select an identifier");
    }
    // The legend for the shaded byte. In the TITLE, not only the cell tooltips:
    // a tooltip explains a cell after the user wonders about it, and the one job
    // of the marking is to be understood before a channel lands there.
    if (crcByte >= 0) {
        const QList<int> stamped = checksumBitPositions(probe);
        title += (stamped.size() == 8 && probe.crcBitOffset == 0)
                     ? tr("  ·  checksum stamped into Byte %1").arg(crcByte)
                     : tr("  ·  %1-bit checksum from Byte %2 bit %3")
                           .arg(stamped.size())
                           .arg(crcByte)
                           .arg(probe.crcBitOffset);
    }
    if (transmit && probe.counterEnabled)
        title += tr("  ·  alive counter from bit %1").arg(probe.counterStartBit);
    // The same argument as the CRC legend: a tooltip explains a cell after the
    // user wonders about it, and the one job of marking the selector is to be
    // understood before a channel lands on it.
    if (reservedIdent >= 0 && !identifierBitPositions(m_section.identifiers.at(reservedIdent))
                                   .isEmpty())
        title += tr("  ·  ID %1 selector reserved").arg(reservedIdent + 1);
    m_bitGroup->setTitle(title);
    updateBitSelection();
}

// Moves the highlight to whatever the channel list has picked. The placeholder
// item in an empty list is not a row, so anything out of range clears it.
void SectionEditorDialog::updateBitSelection()
{
    if (!m_bitTable)
        return;
    const QList<CommsChannelRow> *rows = activeRowList();
    const int row = m_channelList->currentRow();
    const bool valid = rows && row >= 0 && row < rows->size();
    m_bitTable->setSelectedRow(valid ? row : -1);
    m_bitCaption->setText(valid ? m_bitTable->selectionSummary()
                                : tr("Pick a channel to see where it sits in the frame. "
                                     "Cell numbers are Start Bit values."));
}

void SectionEditorDialog::onMessageTypeToggled()
{
    const bool wantCompound = m_compoundRadio->isChecked();
    if (wantCompound == m_section.compound) {
        m_typeStack->setCurrentIndex(wantCompound ? 1 : 0);
        rebuildChannelList();
        updateButtons();
        updateTxModeControls();
        return;
    }
    bool hadConfiguredIdents = false;
    for (const CompoundIdentifier &ident : m_section.identifiers)
        if (ident.configured)
            hadConfiguredIdents = true;
    const bool hadChannels = !m_section.allRows().isEmpty();
    if (hadChannels || hadConfiguredIdents) {
        const auto answer = QMessageBox::question(
            this, tr("CAN Communications Setup"),
            tr("Changing the message type will remove all channels and identifiers.\n"
               "Are you sure you want to change the message type?"),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (answer != QMessageBox::Yes) {
            // Revert the radio without re-triggering.
            QSignalBlocker blockSingle(m_singleRadio);
            QSignalBlocker blockCompound(m_compoundRadio);
            m_singleRadio->setChecked(m_section.compound ? false : true);
            m_compoundRadio->setChecked(m_section.compound);
            updateTxModeControls();
            return;
        }
    }
    m_section.compound = wantCompound;
    m_section.rows.clear();
    m_section.identifiers.clear();
    if (wantCompound) {
        // Pre-create empty identifier slots for the numbered table.
        for (int i = 0; i < 16; ++i)
            m_section.identifiers.append(CompoundIdentifier{});
    }
    m_typeStack->setCurrentIndex(wantCompound ? 1 : 0);
    rebuildIdentifierTable();
    rebuildChannelList();
    updateButtons();
    updateTxModeControls();
}

int SectionEditorDialog::currentIdentRole() const
{
    QTreeWidgetItem *item = m_identifierTree->currentItem();
    return item ? item->data(0, Qt::UserRole).toInt() : -2;
}

QList<CommsChannelRow> *SectionEditorDialog::activeRowList()
{
    if (!m_section.compound)
        return &m_section.rows;
    // Compound sections carry channels only inside identifiers — no shared
    // always-present set. Every channel belongs to a multiplexor value.
    const int role = currentIdentRole();
    if (role >= 0 && role < m_section.identifiers.size())
        return &m_section.identifiers[role].rows;
    return nullptr;
}

// Where the row with this key sits once the list is sorted, or -1.
//
// Identity by the SORT KEY rather than by the whole row: the key is what
// decides the position, and two rows the comparator calls equal are
// interchangeable for the one thing this is for — keeping the row that was just
// added or edited selected after it has moved.
static int indexOfSortedRow(const QList<CommsChannelRow> &rows, const CommsChannelRow &row)
{
    for (int i = 0; i < rows.size(); ++i)
        if (!commsRowPrecedes(rows[i], row) && !commsRowPrecedes(row, rows[i]))
            return i;
    return -1;
}

// Every row list this section owns put into frame order, not just the one on
// screen. A compound section's other identifiers are not visible from here, and
// leaving them alone would save a message whose variants were sorted or not
// according to which ones the user happened to click on.
//
// CALLED WHERE THE ROWS CHANGE — the constructor and the three row handlers —
// and deliberately NOT from rebuildChannelList(), which would have been the
// tidier-looking place. rebuildChannelList() also runs from the channelRenamed
// handler, and that fires WHILE the row editor is open: a rename made through
// its channel picker walks m_section, and a name is the third sort key. Sorting
// there would move rows out from under the index onChangeRow is holding across
// the modal, and the edit would land on whichever row had slid into that place
// — overwriting a channel the user never opened. So the order is settled
// after each edit, never during one.
void SectionEditorDialog::sortSectionRows()
{
    sortCommsRows(m_section.rows);
    for (CompoundIdentifier &ident : m_section.identifiers)
        sortCommsRows(ident.rows);
}

void SectionEditorDialog::rebuildChannelList()
{
    // Each row is tinted with the colour its bits carry in the frame map below,
    // so "which block is this channel" needs no legend. The placeholder is left
    // uncoloured — ColorItemDelegate passes anything without a background
    // straight through to the stock painter.
    const auto addRows = [this](const QList<CommsChannelRow> &rows) {
        const bool receive = m_section.isReceive() || m_section.isUds(); // rows decode a frame
        for (int i = 0; i < rows.size(); ++i) {
            auto *item = new QListWidgetItem(rowSummary(rows[i], m_config->catalog(), receive),
                                             m_channelList);
            const QColor fill = BitLayoutTable::signalColour(i, palette());
            item->setBackground(fill);
            item->setForeground(BitLayoutTable::signalTextColour(fill));
        }
    };

    m_channelList->clear();
    if (m_section.compound) {
        const int role = currentIdentRole();
        if (role >= 0 && role < m_section.identifiers.size()) {
            m_channelListLabel->setText(tr("Channels (ID %1)").arg(role + 1));
            addRows(m_section.identifiers[role].rows);
        } else {
            m_channelListLabel->setText(tr("Channels"));
            updateButtons();
            refreshBitTable();
            return;
        }
    } else {
        m_channelListLabel->setText(tr("Channels"));
        addRows(m_section.rows);
        if (m_section.rows.isEmpty()) {
            auto *placeholder = new QListWidgetItem(tr("(No Channels selected)"), m_channelList);
            placeholder->setFlags(Qt::NoItemFlags);
        }
    }
    updateButtons();
    refreshBitTable();
}

void SectionEditorDialog::rebuildIdentifierTable()
{
    m_identifierTree->clear();
    for (int i = 0; i < m_section.identifiers.size(); ++i) {
        const CompoundIdentifier &ident = m_section.identifiers[i];
        auto *item = new QTreeWidgetItem(m_identifierTree);
        item->setText(0, QString::number(i + 1));
        item->setData(0, Qt::UserRole, i);
        const bool used = ident.configured || !ident.rows.isEmpty();
        if (used) {
            // Byte by byte, byte 0 first (compoundBytesText), as the dialog.
            const int shown = compoundSelectorBytes(ident.id, ident.idMask);
            item->setText(1, QString::number(ident.byteOffset));
            item->setText(2, compoundBytesText(ident.id, shown));
            item->setText(3, compoundBytesText(ident.idMask, shown));
        }
    }
    if (m_identifierTree->topLevelItemCount() > 0)
        m_identifierTree->setCurrentItem(m_identifierTree->topLevelItem(0));
}

void SectionEditorDialog::onEditIdentifier()
{
    const int role = currentIdentRole();
    if (role < 0)
        return;
    CompoundIdentifierDialog dialog(m_section.identifiers[role],
                                    m_section.messageLengthBytes, this);
    if (dialog.exec() != QDialog::Accepted)
        return;
    dialog.apply(&m_section.identifiers[role]);
    rebuildIdentifierTable();
    m_identifierTree->setCurrentItem(m_identifierTree->topLevelItem(role));
    // The selector moved, so the reserved bits did. Without this the map keeps
    // shading where the identifier USED to be, which is worse than not shading
    // at all: the user routes around a phantom and into the real one.
    refreshBitTable();
}

void SectionEditorDialog::onAddIdentifier()
{
    if (!m_section.compound)
        return;
    const auto device = SectionDevice(m_deviceCombo->currentData().toInt());
    const bool transmit =
        device == SectionDevice::TransmitMessage || device == SectionDevice::TransmitCrc8;
    if (transmit && m_section.identifiers.size() >= MAX_TX_MUX_IDS)
        return;
    m_section.identifiers.append(CompoundIdentifier{});
    rebuildIdentifierTable();
    m_identifierTree->setCurrentItem(
        m_identifierTree->topLevelItem(int(m_section.identifiers.size()) - 1));
    updateButtons();
}

void SectionEditorDialog::onRemoveIdentifier()
{
    const int role = currentIdentRole();
    if (role < 0 || role >= m_section.identifiers.size())
        return;
    const int channels = int(m_section.identifiers[role].rows.size());
    if (channels > 0) {
        const auto answer = QMessageBox::question(
            this, windowTitle(),
            tr("Identifier %1 has %2 channel(s). Remove the identifier and its channels?")
                .arg(role + 1)
                .arg(channels),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (answer != QMessageBox::Yes)
            return;
    }
    m_section.identifiers.removeAt(role);
    rebuildIdentifierTable();
    if (!m_section.identifiers.isEmpty())
        m_identifierTree->setCurrentItem(m_identifierTree->topLevelItem(
            qMin(role, int(m_section.identifiers.size()) - 1)));
    rebuildChannelList();
    updateButtons();
    refreshBitTable();
}

void SectionEditorDialog::onClearIdentifier()
{
    const int role = currentIdentRole();
    if (role < 0)
        return;
    m_section.identifiers[role] = CompoundIdentifier{};
    rebuildIdentifierTable();
    // Keep the cleared slot selected so a follow-up Change… edits it, not slot 1.
    m_identifierTree->setCurrentItem(m_identifierTree->topLevelItem(role));
    rebuildChannelList();
    refreshBitTable(); // a cleared slot reserves nothing
}

// Communications Setup's view of the buses with this dialog's in-progress
// section written over the top, so a row added or deleted here counts from the
// moment it happens. Everything is captured by value — the row editor holds the
// patch, and must not reach back into a dialog that may be mid-teardown.
ConfigPatch SectionEditorDialog::liveView() const
{
    return [parent = m_livePatch, section = m_section, bus = m_busIndex,
            index = m_sectionIndex](Configuration &c) {
        if (parent)
            parent(c);
        QList<CommsSection> &sections = c.bus[bus].sections;
        if (index >= 0 && index < sections.size())
            sections[index] = section;
        else
            sections.append(section); // a section still being created
    };
}

void SectionEditorDialog::onAddRow()
{
    QList<CommsChannelRow> *rows = activeRowList();
    if (!rows)
        return;
    syncParametersFromUi();
    // The RAW TIER travels, not isEditLocked(): the dialog locks on `!= None`
    // exactly as before, but it also names the tier in its title, and passing
    // the bool made every locked row claim "Read Only". Both call sites took the
    // default until 2.3.0, which was safe only for as long as this editor
    // refused to open at all for a marked section.
    // The bits this variant already gives away. currentIdentRole() for a
    // compound section, so a row being added under identifier 2 is refused on
    // identifier 2's selector and not on some other variant's.
    AddChannelDialog dialog(m_config, CommsChannelRow{}, m_section.alignment,
                            m_section.messageLengthBytes, m_section.isTransmit(), liveView(),
                            this, m_section.protection,
                            reservedBits(m_section,
                                         m_section.compound ? currentIdentRole() : -1));
    if (dialog.exec() != QDialog::Accepted)
        return;
    // Re-fetched, never the pointer from before exec(): a rename committed
    // through this dialog's picker (Configuration::channelRenamed) walks
    // m_section mutably, which detaches its implicitly-shared lists from the
    // live-view copies — a compound section's pre-exec pointer would then aim
    // at the abandoned buffer and the append would land in the wrong list.
    rows = activeRowList();
    if (!rows)
        return;
    const CommsChannelRow added = dialog.row();
    rows->append(added);
    sortSectionRows();    // so the new row is not necessarily last
    rebuildChannelList();
    if (const QList<CommsChannelRow> *sorted = activeRowList())
        m_channelList->setCurrentRow(indexOfSortedRow(*sorted, added));
}

void SectionEditorDialog::onChangeRow()
{
    QList<CommsChannelRow> *rows = activeRowList();
    const int row = m_channelList->currentRow();
    if (!rows || row < 0 || row >= rows->size())
        return;
    syncParametersFromUi();
    // See onAddRow: the section's tier travels, so Change… on a marked message
    // shows the row, writes nothing, and says which marking stopped it.
    AddChannelDialog dialog(m_config, rows->at(row), m_section.alignment,
                            m_section.messageLengthBytes, m_section.isTransmit(), liveView(),
                            this, m_section.protection,
                            reservedBits(m_section,
                                         m_section.compound ? currentIdentRole() : -1));
    if (dialog.exec() != QDialog::Accepted)
        return;
    // Re-fetched — see onAddRow for the detach this dodges.
    rows = activeRowList();
    if (!rows || row >= rows->size())
        return;
    const CommsChannelRow edited = dialog.row();
    (*rows)[row] = edited;
    sortSectionRows();
    rebuildChannelList();
    // NOT `row` again: changing a Start Bit or a Bit Length moves the row, and
    // re-selecting the old index would leave the highlight on whichever channel
    // slid into that place — with the frame map following the highlight, the
    // shading would then be pointing at the wrong signal.
    if (const QList<CommsChannelRow> *sorted = activeRowList())
        m_channelList->setCurrentRow(indexOfSortedRow(*sorted, edited));
}

void SectionEditorDialog::onRemoveRow()
{
    QList<CommsChannelRow> *rows = activeRowList();
    const int row = m_channelList->currentRow();
    if (!rows || row < 0 || row >= rows->size())
        return;
    rows->removeAt(row);
    rebuildChannelList();
}

void SectionEditorDialog::updateButtons()
{
    QList<CommsChannelRow> *rows = activeRowList();
    const bool haveList = rows != nullptr;
    const int row = m_channelList->currentRow();
    const bool haveRow = haveList && row >= 0 && row < rows->size();
    // The tier is ANDed in here as well as in updateProtectionUi, because this
    // function runs on every selection change and would otherwise re-enable the
    // three buttons a locked message has just had taken away.
    const bool editable = protocolFieldsEnabled();
    m_addButton->setEnabled(haveList && editable);
    m_changeButton->setEnabled(haveRow && editable);
    m_removeButton->setEnabled(haveRow && editable);
    if (m_section.compound) {
        const bool haveIdent = currentIdentRole() >= 0; // not the always-present row
        m_identChangeButton->setEnabled(haveIdent && editable);
        m_identClearButton->setEnabled(haveIdent && editable);
        m_identRemoveButton->setEnabled(haveIdent && editable);
        const auto device = SectionDevice(m_deviceCombo->currentData().toInt());
        const bool transmit =
            device == SectionDevice::TransmitMessage || device == SectionDevice::TransmitCrc8;
        const bool full = transmit && m_section.identifiers.size() >= MAX_TX_MUX_IDS;
        m_identAddButton->setEnabled(editable && !full);
        m_identAddButton->setToolTip(
            full ? tr("A transmitted compound message carries up to %1 identifiers.")
                       .arg(MAX_TX_MUX_IDS)
                 : tr("Add an identifier slot. A received compound message takes any number."));
    }
}

void SectionEditorDialog::accept()
{
    const bool relay =
        SectionDevice(m_deviceCombo->currentData().toInt()) == SectionDevice::MessageRelay;
    QString addressText = m_addressEdit->text();
    if (addressText.startsWith(QLatin1String("0x"), Qt::CaseInsensitive))
        addressText = addressText.mid(2);
    bool addressOk = false;
    addressText.toUInt(&addressOk, 16);
    if (!addressOk) {
        QMessageBox::warning(this, windowTitle(),
                             tr("Enter a valid hexadecimal base address (e.g. 0x640)."));
        return;
    }
    if (relay) {
        QString maskText = m_bitmaskEdit->text();
        if (maskText.startsWith(QLatin1String("0x"), Qt::CaseInsensitive))
            maskText = maskText.mid(2);
        bool maskOk = false;
        maskText.toUInt(&maskOk, 16);
        if (!maskOk) {
            QMessageBox::warning(this, windowTitle(),
                                 tr("Enter a valid hexadecimal message bitmask (e.g. 0x7F0)."));
            return;
        }
        int fwdCount = 0;
        for (int i = 0; i < 3; ++i)
            if (m_relayBusCheck[i]->isChecked() && i != m_busIndex)
                ++fwdCount;
        if (fwdCount == 0) {
            QMessageBox::warning(this, windowTitle(),
                                 tr("Select at least one bus to forward matching frames to."));
            return;
        }
    }
    bool lengthOk = false;
    const int length = ct::parseIntText(m_lengthEdit->text(), &lengthOk);
    static const QList<int> kFdLengths = {0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 20, 24, 32, 48, 64};
    const bool fd = m_fdCheck->isChecked();
    // A UDS request: its bytes, its response's identifier and length.
    const bool udsSection =
        SectionDevice(m_deviceCombo->currentData().toInt()) == SectionDevice::UdsRequest;
    if (udsSection) {
        bool reqOk = false;
        const QByteArray req = udsParseHex(m_udsRequestEdit->text(), &reqOk);
        if (!reqOk || req.isEmpty() || req.size() > UDS_REQUEST_MAX) {
            QMessageBox::warning(this, windowTitle(),
                                 tr("Enter the request as hex bytes, the service first (e.g. 22 "
                                    "F1 90): 1 to 64 bytes."));
            m_udsRequestEdit->setFocus();
            return;
        }
        QString rt = m_udsResponseEdit->text();
        if (rt.startsWith(QLatin1String("0x"), Qt::CaseInsensitive))
            rt = rt.mid(2);
        bool rOk = false;
        const uint resp = rt.toUInt(&rOk, 16);
        if (!rOk) {
            QMessageBox::warning(this, windowTitle(),
                                 tr("Enter a valid hexadecimal response ID (e.g. 0x7E8)."));
            m_udsResponseEdit->setFocus();
            return;
        }
        if (resp == addressText.toUInt(nullptr, 16)) {
            QMessageBox::warning(this, windowTitle(),
                                 tr("The response ID must differ from the request ID."));
            m_udsResponseEdit->setFocus();
            return;
        }
        if (!lengthOk || length < 1 || length > UDS_RESPONSE_MAX) {
            QMessageBox::warning(this, windowTitle(),
                                 tr("Response length must be 1 to 4,095 bytes: the bytes of the "
                                    "response the channels decode."));
            m_lengthEdit->setFocus();
            return;
        }
    }
    // A diagnostic answer (2.1.0): its request, its first bytes and its
    // addresses; its channel bytes are cut into frames whatever their number, so
    // 0 to 64 on a classic bus too.
    const bool diagAnswer = (SectionDevice(m_deviceCombo->currentData().toInt())
                                 == SectionDevice::TransmitMessage
                             || SectionDevice(m_deviceCombo->currentData().toInt())
                                    == SectionDevice::TransmitCrc8)
                            && chosenTxMode() == CommsSection::TxMode::OnRequest;
    if (diagAnswer) {
        bool ok = false;
        const QByteArray request = udsParseHex(m_diagRequestEdit->text(), &ok);
        if (!ok || request.isEmpty() || request.size() > DIAG_REQUEST_MAX) {
            QMessageBox::warning(this, windowTitle(),
                                 tr("Enter the request it answers as hex bytes, the service "
                                    "first (e.g. 01 0C): 1 to 7 bytes."));
            m_tabs->setCurrentIndex(0);
            m_diagRequestEdit->setFocus();
            return;
        }
        const QByteArray fixed = udsParseHex(m_diagFixedEdit->text(), &ok);
        if ((!ok && !m_diagFixedEdit->text().trimmed().isEmpty())
            || fixed.size() > UDS_REQUEST_MAX - request.size()) {
            QMessageBox::warning(this, windowTitle(),
                                 tr("Enter the answer's first bytes as hex bytes (e.g. 41 0C): "
                                    "at most %1 with a request of %2.")
                                     .arg(UDS_REQUEST_MAX - request.size())
                                     .arg(request.size()));
            m_tabs->setCurrentIndex(0);
            m_diagFixedEdit->setFocus();
            return;
        }
        for (QLineEdit *edit : {m_diagAddressEdit, m_diagFunctionalEdit}) {
            if (edit == m_diagFunctionalEdit && !m_diagFunctionalCheck->isChecked())
                continue;
            QString t = edit->text();
            if (t.startsWith(QLatin1String("0x"), Qt::CaseInsensitive))
                t = t.mid(2);
            bool idOk = false;
            t.toUInt(&idOk, 16);
            if (!idOk) {
                QMessageBox::warning(this, windowTitle(),
                                     tr("Enter the request's identifier in hexadecimal (e.g. "
                                        "0x7E0, 0x7DF)."));
                m_tabs->setCurrentIndex(0);
                edit->setFocus();
                return;
            }
        }
        if (!lengthOk || length < 0 || length > 64) {
            QMessageBox::warning(this, windowTitle(),
                                 tr("Channel bytes must be 0 to 64: the bytes of channels after "
                                    "the answer's first bytes."));
            m_tabs->setCurrentIndex(0);
            m_lengthEdit->setFocus();
            return;
        }
    }
    if (!relay && !udsSection && !diagAnswer
        && (!lengthOk || (fd ? !kFdLengths.contains(length) : (length < 0 || length > 8)))) {
        QMessageBox::warning(this, windowTitle(),
                             fd ? tr("Message length must be 0–8, 12, 16, 20, 24, 32, 48 or "
                                     "64 bytes for a CAN FD frame.")
                                : tr("Message length must be 0 to 8 bytes (enable CAN FD for "
                                     "longer frames)."));
        return;
    }
    // The rate or period as typed (any transmit period, 1.3.0), where it is read.
    if (m_rateCombo->isEnabled()) {
        int rate = 0, period = 0;
        if (!parseRateText(m_rateCombo->currentText(), &rate, &period)) {
            QMessageBox::warning(this, windowTitle(),
                                 tr("Enter the transmit rate as a rate (50 Hz, 12.5 Hz) or a "
                                    "period (40 ms): 5 ms to 65,535 ms, at most 200 Hz."));
            m_tabs->setCurrentIndex(0);
            m_rateCombo->setFocus();
            return;
        }
    }
    // A received identifier's mask (2.1.0), when it is used. By the device and
    // the box, not by visibility: a page that is not the current tab is hidden.
    const auto acceptDevice = SectionDevice(m_deviceCombo->currentData().toInt());
    if (acceptDevice == SectionDevice::ReceiveMessage && m_rxMaskCheck->isChecked()) {
        QString mt = m_rxMaskEdit->text();
        if (mt.startsWith(QLatin1String("0x"), Qt::CaseInsensitive))
            mt = mt.mid(2);
        bool ok = false;
        mt.toUInt(&ok, 16);
        if (!ok) {
            QMessageBox::warning(this, windowTitle(),
                                 tr("Enter the identifier mask in hexadecimal (e.g. 0x03FFFF00)."));
            m_tabs->setCurrentIndex(0);
            m_rxMaskEdit->setFocus();
            return;
        }
    }
    // The Data ID list (2.1.0), when an element reads it.
    bool readsDataIds = false;
    if (acceptDevice == SectionDevice::TransmitCrc8)
        for (int i = 0; i < qMin(m_crcCountSpin->value(), int(m_crcRows.size())); ++i)
            readsDataIds = readsDataIds
                           || m_crcRows.at(i).type->currentData().toInt()
                                  == int(CommsSection::CrcElement::DataId);
    if (readsDataIds && !parseDataIds(m_crcDataIdsEdit->text(), nullptr)) {
        QMessageBox::warning(this, windowTitle(),
                             tr("Enter the Data IDs as up to sixteen bytes of hex, the one for "
                                "counter value 0 first (e.g. 00 11 22 …)."));
        m_tabs->setCurrentIndex(2);
        m_crcDataIdsEdit->setFocus();
        return;
    }
    // Transmit CRC8: only what this dialog's own widgets can answer. The model's
    // validation owns the cross-checks — the CRC byte colliding with a channel,
    // and the rest — and restating them here is how the two drift apart. After
    // the length check on purpose, so the byte-location rule below compares
    // against a length already known to be a real one.
    if (SectionDevice(m_deviceCombo->currentData().toInt()) == SectionDevice::TransmitCrc8) {
        if (ct::channelField(m_crcChannelEdit).isEmpty()) {
            QMessageBox::warning(this, windowTitle(),
                                 tr("Select the channel the CRC publishes to."));
            m_tabs->setCurrentIndex(2); // the field lives on the CRC8 tab
            m_crcSelectButton->setFocus();
            return;
        }
        const int crcByte = m_crcByteCombo->currentData().toInt();
        if (crcByte >= length) {
            QMessageBox::warning(
                this, windowTitle(),
                tr("The checksum's byte location is Byte %1, but the message is only %2 "
                   "byte(s) long — there is no such byte to stamp the checksum into.")
                    .arg(crcByte)
                    .arg(length));
            m_tabs->setCurrentIndex(2);
            m_crcByteCombo->setFocus();
            return;
        }
        // Its constants fit its width (2.1.0: up to 16 bits).
        const int width = m_crcAlgoCombo->currentData().toInt() == CHKALGO_CRC
                              ? (m_crcWidthSpin->value() > 8 ? 16 : 8)
                              : m_crcWidthSpin->value();
        const int top = width >= 16 ? 0xFFFF : (1 << width) - 1;
        for (QLineEdit *edit : {m_crcPolyEdit, m_crcInitEdit, m_crcXorEdit}) {
            if (!edit->isEnabled())
                continue;
            bool ok = false;
            const int v = parseHexWord(edit->text(), &ok);
            if (!ok || v > top) {
                QMessageBox::warning(this, windowTitle(),
                                     tr("Enter the checksum's polynomial, init value and final "
                                        "XOR in hexadecimal, no wider than its %1 bits (at most "
                                        "0x%2).")
                                         .arg(width)
                                         .arg(QString::number(top, 16).toUpper()));
                m_tabs->setCurrentIndex(2);
                edit->setFocus();
                edit->selectAll();
                return;
            }
        }
        // Nearly unreachable — the validator filters and editingFinished
        // reformats — but Return inside a cleared field skips editingFinished
        // (an Intermediate value never emits it) and lands straight here, and
        // that path must not hand syncParametersFromUi garbage to guess at.
        ensureCrcRows(m_crcCountSpin->value());
        for (int i = 0; i < qMin(m_crcCountSpin->value(), int(m_crcRows.size())); ++i) {
            if (m_crcRows[i].type->currentData().toInt() != CommsSection::CrcElement::Raw)
                continue;
            bool rawOk = false;
            parseHexByte(m_crcRows[i].raw->text(), &rawOk);
            if (!rawOk) {
                QMessageBox::warning(this, windowTitle(),
                                     tr("Element %1: enter the raw value as one hexadecimal "
                                        "byte (e.g. 0x5A).")
                                         .arg(i + 1));
                m_tabs->setCurrentIndex(2);
                m_crcRows[i].raw->setFocus();
                m_crcRows[i].raw->selectAll();
                return;
            }
        }
    }
    // The length rule is enforced where the password is now CHOSEN — in the
    // prompt, which re-asks rather than accepting a short one — so there is no
    // late refusal to make here. What remains is the privilege check below,
    // about who may REPLACE a password rather than what a password may be.
    if (m_pendingKey != kNoAccessKey) {
        // REPLACING a password is exactly as privileged as unticking the box.
        // Both hand the message to somebody else, and only one of them used to
        // be guarded: Read Only never conceals, so its editor opens with no
        // challenge at all, and typing anything here made the section yours —
        // the tier never moved, so rule 2's ladder never ran. Reopen, untick
        // Read Only with YOUR password, and the message is legible and editable
        // with its owner never asked for anything.
        //
        // proveSectionPassword(), the SAME path rule 2 uses, so there is one
        // implementation of "prove this section's current password" and one place
        // for it to be got wrong. It answers true for free when the section
        // carries no key — nothing to prove, and setting a first password must
        // stay free or every section a Get produces would be unfixable — and true
        // again if the ladder already asked this session, so changing the tier
        // and the password in one visit costs one prompt rather than two.
        //
        // m_openedTier, not m_tier: the stored key belongs to the tier the
        // section ARRIVED on, so that is the tier being given up. Configuration::
        // applyBusSections refuses the same swap on the model side and does not
        // need this to have run — this is what makes the refusal a prompt the
        // owner can answer instead of a wall.
        if (m_section.messageKey != kNoAccessKey && !proveSectionPassword(m_openedTier))
            return;
    }
    // RULE 1: no marked tier leaves this dialog without a password of its own.
    // All three tiers, Protect Communication included — its device round trip is
    // an addition to the section password, not a replacement for it.
    //
    // There is no longer a SEAM here to explain away, and the comment that used
    // to sit in this spot is worth remembering as the shape of the bug: it said
    // Configuration::isSectionRevealed() treats a marked section with no
    // messageKey as OPEN, because every section a Get produces is keyless (the
    // wire carries reserved[4] and no key) and demanding a password of them would
    // turn them into bricks. That reasoning is what shipped a Get whose Hidden
    // messages were padlocked in the list and fully legible on a double-click.
    // The predicate fails closed now, and this refusal is what keeps the two
    // rules pointing the same way: you cannot CREATE a keyless marking, and one
    // that already exists conceals rather than opens.
    //
    // Refused in accept() and NOWHERE else on the way in. Cancel must still work
    // from any state — someone who opens a keyless marked section to look at it
    // has to be able to leave — so nothing here may live in a toggled() handler
    // or a field validator.
    if (!sectionPasswordSatisfied()) {
        const QString who =
            m_nameEdit->text().isEmpty() ? tr("This message") : m_nameEdit->text();
        QString why;
        if (m_tier == m_openedTier) {
            // Opened marked, keyless, and being kept that way — a migrated file or
            // anything a Get produced. It no longer offers "or untick the box":
            // unticking a keyless marking is refused in authoriseTierChange, and
            // Configuration::maySectionLower refuses it too, so naming it here
            // would send the user at a door this dialog has already locked.
            why = tr("\"%1\" is marked %2 and has no Message Password.\n\nFill one in. A marking "
                     "with nothing behind it can be neither opened nor unticked — nobody holds a "
                     "password for it, so nothing can authorise either — and giving it one is "
                     "what makes it a lock rather than a label.\n\nIf you do not want the "
                     "marking at all, Remove the message: that is allowed at every tier.")
                      .arg(who, protectionTierWord(m_tier));
        } else if (m_openedTier == CommsProtection::None) {
            why = tr("\"%1\" is now marked %2, and every marked message carries a password of "
                     "its own.\n\nUntick the box and tick it again to choose one.")
                      .arg(who, protectionTierWord(m_tier));
        } else {
            why = tr("\"%1\" has moved from %2 to %3, and the password it had guarded %2.\n\n"
                     "Untick %3 and tick it again to choose the password that will guard it — "
                     "it does not carry over — or put the marking back where it was.")
                      .arg(who, protectionTierWord(m_openedTier), protectionTierWord(m_tier));
        }
        // A BACKSTOP NOW, not a routine refusal. Taking a marking asks for its
        // password at the tick, so the ordinary path cannot reach here; what can
        // is a section that arrived marked and keyless. It says what to do rather
        // than pointing at a field that no longer exists.
        QMessageBox::warning(this, windowTitle(), why);
        return;
    }
    syncParametersFromUi();
    const quint32 maxId = m_section.extended ? 0x1FFFFFFFu : 0x7FFu;
    if (m_section.baseAddress > maxId) {
        QMessageBox::warning(this, windowTitle(),
                             tr("Base address 0x%1 exceeds the %2 identifier range.")
                                 .arg(QString::number(m_section.baseAddress, 16).toUpper(),
                                      m_section.extended ? tr("extended (29-bit)")
                                                         : tr("standard (11-bit)")));
        return;
    }
    // BIT COLLISIONS, last, on the section as it will actually be written.
    //
    // Last because it needs syncParametersFromUi() to have run — the checks
    // above read widgets, but this one reads the finished layout, and a rule
    // about where channels sit has to judge the channels the user is really
    // saving.
    //
    // Which collisions refuse is frame_layout.h's decision, not this dialog's:
    // channel-vs-channel on a RECEIVE message is a warning and closes normally,
    // because two receive rows reading the same bits is legitimate. Everything
    // else — any overlap on a transmit message, any channel under a compound
    // identifier's selector, any channel in the CRC8's byte — is written by the
    // device over the top of the channel, so the frame would not carry what
    // this configuration says it carries.
    QStringList blocking;
    for (const LayoutClash &clash : findLayoutClashes(m_section))
        if (clash.blocking)
            blocking << clash.message();
    if (!blocking.isEmpty()) {
        // The Channels tab, because that is where the offending rows are and
        // where the frame map shows the collision in colour. The first refusal
        // in this dialog to switch there.
        m_tabs->setCurrentIndex(1);
        QMessageBox::warning(
            this, windowTitle(),
            tr("This message cannot be saved as it stands:\n\n%1\n\n"
               "Each of these is written into the frame AFTER the channels, so the channel "
               "does not merely share those bits — it is replaced by them. Move the "
               "channel, or change what is written over it. The Frame Layout map shades "
               "every bit that is already spoken for.")
                .arg(blocking.join(QStringLiteral("\n"))));
        return;
    }
    QDialog::accept();
}

} // namespace ct
