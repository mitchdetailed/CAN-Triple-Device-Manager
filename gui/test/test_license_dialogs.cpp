// The two dialogs the licensing work added, driven offscreen with no device.
//
// Neither dialog can be tested end to end here — one writes flash on a unit,
// the other writes a package that only a unit can consume — so what is pinned
// is the half that decides things before any hardware is touched: which inputs
// enable the action, which refuse it, and why. Those rules are the difference
// between a Builder that produces packages nothing can install and one that
// stops you at the desk, and between a licence dialog that lets you tick
// "remove the password" while typing a new one and one that will not.
//
// Widgets are located by what a person sees — button role, placeholder, label
// and checkbox text — and where creation order is relied on, the choice is
// cross-checked against something visible so a reordered form fails loudly
// rather than passing against the wrong field.

#include <QAbstractButton>
#include <QApplication>
#include <QCheckBox>
#include <QDialogButtonBox>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QPushButton> // QDialogButtonBox::button() returns one; the base-class conversion needs the full type
#include <QSpinBox>
#include <QTableWidget>

#include <cstdio>

#include "../src/model/configuration.h"
#include "../src/protocol/device_link.h"
#include "../src/protocol/wire_structs.h"
#include "../src/ui/firmware_license_dialog.h"
#include "../src/ui/secure_builder_dialog.h"
#include "../src/ui/target_firmware_dialog.h"

static int fails = 0;

#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);              \
            ++fails;                                                                 \
        }                                                                            \
    } while (0)

namespace {

using namespace ct;

QCheckBox *checkboxNamed(QWidget *root, const QString &text)
{
    for (QCheckBox *c : root->findChildren<QCheckBox *>())
        if (c->text() == text)
            return c;
    return nullptr;
}

QLabel *labelStartingWith(QWidget *root, const QString &prefix)
{
    for (QLabel *l : root->findChildren<QLabel *>())
        if (l->text().startsWith(prefix))
            return l;
    return nullptr;
}

QAbstractButton *buttonWithRole(QWidget *root, QDialogButtonBox::ButtonRole role)
{
    auto *box = root->findChild<QDialogButtonBox *>();
    if (!box)
        return nullptr;
    for (QAbstractButton *b : box->buttons())
        if (box->buttonRole(b) == role)
            return b;
    return nullptr;
}

// ------------------------------------------------------------ the Builder

void testBuilderRefusesWhatCannotInstall()
{
    // Braces, not parentheses: `dlg(QString())` is the most vexing parse and
    // declares a function taking a function pointer, silently.
    SecureBuilderDialog dlg{QString()};

    QAbstractButton *build = buttonWithRole(&dlg, QDialogButtonBox::AcceptRole);
    CHECK(build != nullptr);
    if (!build)
        return;

    // Creation order: source, five match fields, the key, the package password
    // and its confirmation, seven password fields (Send, Get, the four Protected
    // Comms slots, the CAN Viewer). Cross-checked by what is visible so a
    // reordered form is caught.
    //
    // The Package version QSpinBox owns a QLineEdit of its own, which
    // findChildren() also returns — the first run of this test counted twelve
    // and every index past the spinbox was off by one. Exclude it by parent.
    QList<QLineEdit *> edits;
    for (QLineEdit *e : dlg.findChildren<QLineEdit *>())
        if (!(e->parent() && e->parent()->inherits("QAbstractSpinBox")))
            edits << e;
    CHECK(edits.size() == 16);
    if (edits.size() != 16)
        return;
    QLineEdit *source = edits[0];
    QLineEdit *matchModel = edits[2];
    QLineEdit *key = edits[6];
    QLineEdit *sendPassword = edits[9];
    QLineEdit *viewerPassword = edits[15];
    CHECK(source->placeholderText() == QStringLiteral("Choose a .ct3 to package"));
    CHECK(key->echoMode() == QLineEdit::Password);
    CHECK(key->isEnabled()); // the one secret with no checkbox: always live
    CHECK(sendPassword->echoMode() == QLineEdit::Password);
    CHECK(!sendPassword->isEnabled()); // gated behind its checkbox
    CHECK(!matchModel->isEnabled());

    // Nothing filled in: no source, no key. Refused.
    CHECK(!build->isEnabled());

    // A source alone is not enough — the key is mandatory and has no checkbox
    // to opt out of.
    source->setText(QStringLiteral("C:/anything.ct3"));
    CHECK(!build->isEnabled());
    key->setText(QStringLiteral("fleet master phrase"));
    CHECK(build->isEnabled());

    // A ticked match with nothing typed would compare against an empty string,
    // which no licence can equal: a package nothing could ever install. Caught
    // here, named, rather than at install where it would look like a device
    // fault.
    QCheckBox *matchModelCheck = checkboxNamed(&dlg, QStringLiteral("Match FW Model:"));
    CHECK(matchModelCheck != nullptr);
    if (!matchModelCheck)
        return;
    matchModelCheck->setChecked(true);
    CHECK(matchModel->isEnabled()); // the checkbox is what enables the field
    CHECK(!build->isEnabled());
    CHECK(labelStartingWith(&dlg, QStringLiteral("Match FW Model is ticked but empty")) != nullptr);
    matchModel->setText(QStringLiteral("CAN Triple TD"));
    CHECK(build->isEnabled());
    matchModelCheck->setChecked(false);
    CHECK(!matchModel->isEnabled());
    CHECK(build->isEnabled()); // unticked: not asked for, whatever the field holds

    // A password row: ticked and EMPTY is a clear, and allowed. Ticked with a
    // weak phrase is refused under the same policy every other dialog applies —
    // a package sets that password on every unit it touches.
    QCheckBox *sendCheck = checkboxNamed(&dlg, QStringLiteral("Update Send Config Password:"));
    CHECK(sendCheck != nullptr);
    if (!sendCheck)
        return;
    sendCheck->setChecked(true);
    CHECK(sendPassword->isEnabled());
    CHECK(build->isEnabled()); // empty = clear that password
    sendPassword->setText(QStringLiteral("a"));
    CHECK(!build->isEnabled());
    CHECK(labelStartingWith(&dlg, QStringLiteral("Send Config Password:")) != nullptr);
    sendPassword->setText(QStringLiteral("a-long-enough-fleet-password"));
    CHECK(build->isEnabled());

    // The CAN Viewer row (firmware 1.0.14), last in the form: gated behind its
    // checkbox and held to the same password policy as the rest.
    QCheckBox *viewerCheck = checkboxNamed(&dlg, QStringLiteral("Update CAN Viewer Password:"));
    CHECK(viewerCheck != nullptr);
    if (!viewerCheck)
        return;
    CHECK(viewerPassword->echoMode() == QLineEdit::Password);
    CHECK(!viewerPassword->isEnabled());
    viewerCheck->setChecked(true);
    CHECK(viewerPassword->isEnabled());
    CHECK(build->isEnabled()); // empty = remove the CAN Viewer password
    viewerPassword->setText(QStringLiteral("a"));
    CHECK(!build->isEnabled());
    CHECK(labelStartingWith(&dlg, QStringLiteral("CAN Viewer Password:")) != nullptr);
    viewerPassword->setText(QStringLiteral("a-long-enough-viewer-password"));
    CHECK(build->isEnabled());

    // The package version: the one numeric input, bounded to the wire's u16.
    auto *version = dlg.findChild<QSpinBox *>();
    CHECK(version != nullptr);
    if (version) {
        CHECK(version->minimum() == 0);
        CHECK(version->maximum() == 65535);
        CHECK(version->value() == 0); // unversioned until somebody numbers it
    }
}

// ----------------------------------------------------- the licence dialog

void testLicenseDialogOfflineAndTheClearBox()
{
    DeviceLink link;
    CHECK(!link.isOpen());
    int connectAsked = 0;
    FirmwareLicenseDialog dlg(&link, [&connectAsked]() {
        ++connectAsked;
        return false; // "the user cancelled the connection dialog"
    });

    // Opens without hardware, says so, and keeps Apply live — connecting is
    // Apply's first step, not a toll on opening the dialog.
    CHECK(labelStartingWith(&dlg, QStringLiteral("Not connected")) != nullptr);
    auto *box = dlg.findChild<QDialogButtonBox *>();
    CHECK(box != nullptr);
    if (!box)
        return;
    QAbstractButton *apply = box->button(QDialogButtonBox::Apply);
    CHECK(apply != nullptr);
    if (!apply)
        return;
    CHECK(apply->isEnabled());

    // The two secrets are the only password-echo fields, in the order the form
    // lays them out: key, then updater password.
    QList<QLineEdit *> secrets;
    for (QLineEdit *e : dlg.findChildren<QLineEdit *>())
        if (e->echoMode() == QLineEdit::Password)
            secrets << e;
    CHECK(secrets.size() == 2);
    if (secrets.size() != 2)
        return;
    QLineEdit *key = secrets[0];
    QLineEdit *updater = secrets[1];

    // Removing the password is offered only while the field is empty: "set it
    // to this" and "take it away" are contradictory, and the box unticks itself
    // as it disables so a tick made earlier cannot fire once it is out of sight.
    QCheckBox *clear = checkboxNamed(&dlg, QStringLiteral("Remove the FW Updater Password"));
    CHECK(clear != nullptr);
    if (!clear)
        return;
    CHECK(clear->isEnabled());
    clear->setChecked(true);
    CHECK(clear->isChecked());
    updater->setText(QStringLiteral("a-new-updater-password"));
    CHECK(!clear->isEnabled());
    CHECK(!clear->isChecked()); // unticked, not merely greyed
    updater->clear();
    CHECK(clear->isEnabled());
    CHECK(!clear->isChecked()); // and it does not spring back on its own

    // A weak Firmware Key is refused locally, and the warning names the field —
    // the device could not tell a weak phrase from a strong one, since all it
    // ever sees is a derivation.
    key->setText(QStringLiteral("a"));
    CHECK(!apply->isEnabled());
    CHECK(labelStartingWith(&dlg, QStringLiteral("Firmware Key:")) != nullptr);
    key->clear();
    CHECK(apply->isEnabled());

    // Apply on a closed link asks to connect, and when that is declined it stops
    // there: no prompt for a password, no write, no message box to dismiss.
    CHECK(connectAsked == 0);
    apply->click();
    CHECK(connectAsked == 1);
}

} // namespace

// The two hardware matches are shape-checked before Build is offered: a
// package asking for a 23-digit MCU ID or a serial of "0x" could never install
// anywhere, and refused at install it would look like a device fault.
void testBuilderHardwareMatches()
{
    SecureBuilderDialog dlg{QString()};
    QAbstractButton *build = buttonWithRole(&dlg, QDialogButtonBox::AcceptRole);
    CHECK(build != nullptr);
    if (!build)
        return;
    QList<QLineEdit *> edits;
    for (QLineEdit *e : dlg.findChildren<QLineEdit *>())
        if (!(e->parent() && e->parent()->inherits("QAbstractSpinBox")))
            edits << e;
    CHECK(edits.size() == 16);
    if (edits.size() != 16)
        return;
    QLineEdit *source = edits[0];
    QLineEdit *mcuId = edits[4];
    QLineEdit *serial = edits[5];
    QLineEdit *key = edits[6];
    source->setText(QStringLiteral("C:/anything.ct3"));
    key->setText(QStringLiteral("fleet master phrase"));
    CHECK(build->isEnabled());

    QCheckBox *mcuCheck = checkboxNamed(&dlg, QStringLiteral("Match MCU ID:"));
    QCheckBox *serialCheck = checkboxNamed(&dlg, QStringLiteral("Match HW Serial:"));
    CHECK(mcuCheck != nullptr && serialCheck != nullptr);
    if (!mcuCheck || !serialCheck)
        return;

    mcuCheck->setChecked(true);
    CHECK(mcuId->isEnabled());
    CHECK(!build->isEnabled()); // ticked but empty
    CHECK(labelStartingWith(&dlg, QStringLiteral("Match MCU ID is ticked but empty")) != nullptr);
    mcuId->setText(QStringLiteral("0123456789ABCDEF0123456")); // 23 digits
    CHECK(!build->isEnabled());
    CHECK(labelStartingWith(&dlg, QStringLiteral("Match MCU ID must be the 24 hex digits"))
          != nullptr);
    mcuId->setText(QStringLiteral("0123456789abcdef01234567"));
    CHECK(build->isEnabled()); // case is normalised on the way out, not refused

    serialCheck->setChecked(true);
    CHECK(!build->isEnabled()); // ticked but empty
    serial->setText(QStringLiteral("0x3E9"));
    CHECK(build->isEnabled());
    serial->setText(QStringLiteral("1001"));
    CHECK(build->isEnabled());
    // The validator keeps letters out of a decimal serial, so the one shape
    // it lets through that still does not parse is a bare prefix.
    serial->setText(QStringLiteral("0x"));
    CHECK(!build->isEnabled());
    CHECK(labelStartingWith(&dlg, QStringLiteral("Match HW Serial must be a number")) != nullptr);
    serialCheck->setChecked(false);
    mcuCheck->setChecked(false);
    CHECK(build->isEnabled()); // unticked: not asked for, whatever the fields hold

    // The editable copy: off by default (install-only), and when on it needs a
    // password that passes the device-password policy and matches its
    // confirmation — a typo here is a package nobody can open.
    QLineEdit *pkgPassword = edits[7];
    QLineEdit *pkgConfirm = edits[8];
    CHECK(pkgPassword->echoMode() == QLineEdit::Password);
    CHECK(!pkgPassword->isEnabled() && !pkgConfirm->isEnabled());
    QCheckBox *editable = checkboxNamed(&dlg, QStringLiteral("Include an editable copy, opened only with this package password"));
    CHECK(editable != nullptr);
    if (!editable)
        return;
    editable->setChecked(true);
    CHECK(pkgPassword->isEnabled() && pkgConfirm->isEnabled());
    CHECK(!build->isEnabled());
    CHECK(labelStartingWith(&dlg, QStringLiteral("An editable copy needs a package password")) != nullptr);
    pkgPassword->setText(QStringLiteral("a"));
    CHECK(!build->isEnabled());
    CHECK(labelStartingWith(&dlg, QStringLiteral("Package password:")) != nullptr);
    pkgPassword->setText(QStringLiteral("a-long-enough-package-password"));
    CHECK(!build->isEnabled());
    CHECK(labelStartingWith(&dlg, QStringLiteral("The package password and its confirmation differ")) != nullptr);
    pkgConfirm->setText(QStringLiteral("a-long-enough-package-password"));
    CHECK(build->isEnabled());
    editable->setChecked(false);
    CHECK(build->isEnabled()); // install-only again, whatever the fields hold
}

// ------------------------------------------------------- Target Firmware
//
// The dialog with no device: what it says about a document sized against the
// built-in numbers, what it shows for a target that lacks a table, and that
// "Use Built-in Numbers" is the way back. The device and image routes are a
// round trip and a file chooser, exercised on a bench; the parsing behind them
// is pinned in test_firmware_link and test_roundtrip.
static void testTargetFirmwareDialog()
{
    Configuration cfg;
    DeviceLink link; // never opened
    {
        TargetFirmwareDialog dlg(&cfg, &link);
        CHECK(labelStartingWith(&dlg, QStringLiteral("<b>Target:</b> CAN Triple — this program's "
                                                     "built-in numbers"))
              != nullptr);
        auto *table = dlg.findChild<QTableWidget *>();
        CHECK(table != nullptr);
        if (!table)
            return;
        CHECK(table->rowCount() == 14);
        // The first row is messages: holds the built-in number, uses nothing.
        CHECK(table->item(0, 0)->text() == QStringLiteral("messages"));
        CHECK(table->item(0, 1)->text() == QString::number(MAX_MESSAGES));
        CHECK(table->item(0, 2)->text() == QStringLiteral("0"));
        // The last is the retained values: the CAN Triple's 20 when nothing says otherwise.
        CHECK(table->item(13, 0)->text() == QStringLiteral("values kept across power cycles"));
        CHECK(table->item(13, 1)->text() == QStringLiteral("20"));
        CHECK(table->item(13, 1)->toolTip().contains(QStringLiteral("minute to a flash store")));
        // No device: that route is off, the file route is live.
        for (QPushButton *b : dlg.findChildren<QPushButton *>()) {
            if (b->text() == QStringLiteral("Use Connected Device"))
                CHECK(!b->isEnabled());
            if (b->text() == QStringLiteral("Choose Firmware Image…"))
                CHECK(b->isEnabled());
        }
    }

    // A target that lacks integrators and holds forty CRC8 rules, under a
    // document using two constants.
    DeviceCapacity small = DeviceCapacity::builtIn();
    small.tables[int(DeviceTable::Integrators)].capacity = 0;
    small.tables[int(DeviceTable::Crc8)].capacity = 40;
    small.reported = true;
    small.label = QStringLiteral("can-triple-9.9.9.ctf (firmware 9.9.9)");
    cfg.setCapacity(small);
    for (int i = 0; i < 2; ++i) {
        ConstantRow k;
        k.name = QStringLiteral("K%1").arg(i);
        k.dataType = QStringLiteral("u16");
        k.value = i;
        cfg.constantRows.append(k);
    }
    {
        TargetFirmwareDialog dlg(&cfg, &link);
        CHECK(labelStartingWith(&dlg,
                                QStringLiteral("<b>Target:</b> CAN Triple — can-triple-9.9.9.ctf"))
              != nullptr);
        auto *table = dlg.findChild<QTableWidget *>();
        CHECK(table != nullptr);
        if (!table)
            return;
        int integratorsRow = -1, crc8Row = -1, constantsRow = -1;
        for (int r = 0; r < table->rowCount(); ++r) {
            const QString name = table->item(r, 0)->text();
            if (name == QStringLiteral("integrators"))
                integratorsRow = r;
            else if (name == QStringLiteral("CRC8 rules"))
                crc8Row = r;
            else if (name == QStringLiteral("constants"))
                constantsRow = r;
        }
        CHECK(integratorsRow >= 0 && crc8Row >= 0 && constantsRow >= 0);
        if (integratorsRow < 0 || crc8Row < 0 || constantsRow < 0)
            return;
        CHECK(table->item(integratorsRow, 1)->text() == QStringLiteral("none"));
        CHECK(table->item(crc8Row, 1)->text() == QStringLiteral("40"));
        CHECK(table->item(constantsRow, 2)->text() == QStringLiteral("2"));

        // Back to the built-in numbers through the button: the document's
        // target and the dialog both follow, and the document knows it changed.
        cfg.setDirty(false);
        QPushButton *builtIn = nullptr;
        for (QPushButton *b : dlg.findChildren<QPushButton *>())
            if (b->text() == QStringLiteral("Use Built-in Numbers"))
                builtIn = b;
        CHECK(builtIn != nullptr);
        if (!builtIn)
            return;
        builtIn->click();
        CHECK(!cfg.capacity().reported);
        CHECK(cfg.capacity().sameLayout(DeviceCapacity::builtIn()));
        CHECK(cfg.isDirty());
        CHECK(labelStartingWith(&dlg, QStringLiteral("<b>Target:</b> CAN Triple — this program's "
                                                     "built-in numbers"))
              != nullptr);
        CHECK(table->item(integratorsRow, 1)->text() == QString::number(MAX_INTEGRATORS));
    }

    // A CAN Triple 2.0 that takes a plan (phase 4): each table up to its
    // ceiling, then the rooms the document's tables take — and a room too
    // small shows red.
    DeviceCapacity planned = DeviceCapacity::builtIn();
    planned.labelBytes = LABEL_STORE_BYTES;
    planned.reported = true;
    planned.label = QStringLiteral("can-triple-2-9.9.9.ctf (firmware 9.9.9)");
    planned.plan.flags = CAPACITY_PLAN_STAGE;
    planned.plan.headerBytes = 512;
    planned.plan.flashBytes = 229296;
    planned.plan.arenaBytes = 65536;
    planned.plan.labelRegionBytes = 786432;
    planned.plan.labelAlign = 4096;
    planned.plan.refBytes = 2;
    planned.plan.ceiling = {4094, 65534, 4095, 4095, 4095, 4095, 4095, 4095,
                            4095, 4095, 4095, 4095 * TABLE_8X8_SITES, 4095, MAX_SCRIPT_CHUNKS, 254};
    planned.plan.measureCount = ARENA_MEASURE_COUNT;
    planned.plan.stageTables = {6, 8, 10, 2, 4, 3};
    planned.plan.slices = {PlanBudget::Slice{ARENA_MEASURE_CHANNEL, 4, 8},
                           PlanBudget::Slice{ARENA_MEASURE_MESSAGE, 4, 16}};
    cfg.setCapacity(planned);
    {
        TargetFirmwareDialog dlg(&cfg, &link);
        auto *table = dlg.findChild<QTableWidget *>();
        CHECK(table != nullptr);
        if (!table)
            return;
        CHECK(table->rowCount() == 17);
        CHECK(table->item(0, 0)->text() == QStringLiteral("messages"));
        CHECK(table->item(0, 1)->text() == QStringLiteral("up to 4094"));
        CHECK(table->item(13, 0)->text() == QStringLiteral("values kept across power cycles"));
        CHECK(table->item(14, 0)->text() == QStringLiteral("configuration storage (bytes)"));
        CHECK(table->item(15, 0)->text() == QStringLiteral("working memory (bytes)"));
        CHECK(table->item(16, 0)->text() == QStringLiteral("names (bytes)"));
        CHECK(table->item(15, 1)->text() == QLocale().toString(65536));
        // The two constants and their channels take storage: more than the
        // header alone, well inside the room.
        const qint64 storage = QLocale().toLongLong(table->item(14, 2)->text());
        CHECK(storage > 512 && storage < 229296);
        CHECK(table->item(14, 2)->toolTip().isEmpty()); // not over
    }
    planned.plan.flashBytes = 520; // the header and one constant's worth
    cfg.setCapacity(planned);
    {
        TargetFirmwareDialog dlg(&cfg, &link);
        auto *table = dlg.findChild<QTableWidget *>();
        CHECK(table != nullptr && table->rowCount() == 17);
        if (!table)
            return;
        CHECK(table->item(14, 2)->toolTip().contains(QStringLiteral("More than the target has")));
    }
    // One that keeps lookup tables of any shape (2.0.12): those and their
    // chunks in the rows the 2x16 and 8x8 had, which it is never sent.
    planned.plan.flashBytes = 229296;
    planned.tables.resize(DEVICE_TABLE_COUNT);
    planned.tables[int(DeviceTable::TableDefs)] = TableCapacity{16, int(sizeof(TableDef))};
    planned.tables[int(DeviceTable::TableData)] = TableCapacity{256, int(sizeof(TableChunk))};
    planned.plan.ceiling.resize(DEVICE_TABLE_COUNT);
    planned.plan.ceiling[int(DeviceTable::TableDefs)] = 4095;
    planned.plan.ceiling[int(DeviceTable::TableData)] = 65535;
    cfg.setCapacity(planned);
    {
        TargetFirmwareDialog dlg(&cfg, &link);
        auto *table = dlg.findChild<QTableWidget *>();
        CHECK(table != nullptr && table->rowCount() == 17);
        if (!table)
            return;
        QStringList names;
        for (int r = 0; r < table->rowCount(); ++r)
            names << table->item(r, 0)->text();
        CHECK(names.contains(QStringLiteral("lookup tables"))
              && names.contains(QStringLiteral("lookup table data chunks")));
        CHECK(!names.contains(QStringLiteral("2x16 tables"))
              && !names.contains(QStringLiteral("8x8 tables")));
        const int at = int(names.indexOf(QStringLiteral("lookup tables")));
        CHECK(at >= 0 && table->item(at, 1)->text() == QStringLiteral("up to 4095"));
    }
    // And back to a 1.x target: the rooms' rows go again.
    cfg.setCapacity(DeviceCapacity::builtIn());
    {
        TargetFirmwareDialog dlg(&cfg, &link);
        auto *table = dlg.findChild<QTableWidget *>();
        CHECK(table != nullptr && table->rowCount() == 14);
    }
}

int main(int argc, char **argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    testBuilderRefusesWhatCannotInstall();
    testBuilderHardwareMatches();
    testLicenseDialogOfflineAndTheClearBox();
    testTargetFirmwareDialog();

    if (fails == 0)
        std::printf("test_license_dialogs: all checks passed\n");
    else
        std::printf("test_license_dialogs: %d FAILURES\n", fails);
    return fails == 0 ? 0 : 1;
}
