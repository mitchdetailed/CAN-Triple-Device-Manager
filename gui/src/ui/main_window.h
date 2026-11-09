// Main window — menu shell: File, Connections, Calculations, Online, Tools,
// Help. Offline-first document workflow with explicit Send/Get Configuration.
#pragma once

#include <QMainWindow>
#include <QPointer>

#include <optional>

#include "../model/configuration.h"
#include "../model/secure_file.h"
#include "../protocol/device_link.h"
#include "../protocol/device_session.h"
#include "../protocol/hardware.h"

class QCommandLinkButton;
class QLabel;
class QStackedWidget;
class QTimer;

namespace ct {

class CanViewerDialog;
class HelpWindow;
class LuaConsoleDialog;
class MonitorChannelsDialog;
struct DeviceTables;

class MainWindow : public QMainWindow
{
    Q_OBJECT
public:
    explicit MainWindow(QWidget *parent = nullptr);

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    // File
    // A new, empty document for one product (File > New, the start page): the
    // CAN Triple 2.0 runs features the original does not, so a document is made
    // for one of them. Its target is the firmware installed with this Manager
    // for that board (productTarget, bundled_firmware.h); a CAN Triple 2.0
    // without that takes the connected one's numbers, or is refused with why.
    void newDocument(BoardFamily family);
    // Which product Ctrl+N makes: the board on the cable when there is one,
    // else the one made last.
    BoardFamily defaultNewFamily() const;
    // File > New's two items and the start page's two links: Ctrl+N on the
    // default product, each product's firmware in its description. Runs at
    // start, on every change of connection and after each New.
    void updateNewActions();
    void onOpen();
    bool onSave();
    bool onSaveAs();
    void onSecureBuilder();
    void onCheckChannels();
    void onConfigSummary();
    // Which firmware's capacities the document is sized against — see
    // TargetFirmwareDialog and Configuration::capacity().
    void onTargetFirmware();
    // File > Config Notes: the document's notes (Configuration::comments).
    void onConfigNotes();
    void onRevealProtectedComms();
    // Opens `path`, asking for a password when the file needs one. Shared by
    // Open… and the recent-files list so both handle a locked file identically.
    bool openPath(const QString &path);
    void openRecent();
    void updateRecentMenu();
    void addRecentFile(const QString &path);
    bool maybeSave(); // returns false when the user cancels
    // Opens one of the recent files. The File > Recent Files actions and the
    // start page's links both land here, so a locked file is handled the same
    // way from either.
    void openRecentPath(const QString &path);

    // Connections / Calculations
    void onCommunications();
    void onMathChannels();
    void onConditions();
    void onCounters();
    void onTimers();
    void onIntegrators();
    void onPidControllers();
    void onConstants();
    void onTables();
    void onDeviceScript();

    // Online
    void onSendConfiguration();
    // Push a .ct3s straight to the device without ever opening it as a document.
    // The package is read into a local Configuration that lives for the duration
    // of the call and is destroyed with it: nothing about its contents reaches
    // the open document, the window title, the recent-files list or the screen.
    // This is the path you hand a dealer — the one where "install it" does not
    // imply "and now you can read it".
    void onSendSecureConfiguration();
    // The policy pre-checks a package makes before a device is touched, shared
    // by the format-2 path (which then maps and sends) and the format-3 path
    // (which relays the sealed stream). False = refused, and the user told why.
    bool checkPackagePolicy(const SecurePackagePolicy &policy, const QString &path,
                            const QString &title);
    void sendSealedPackage(const QString &path, const SecureFileInfo &info);
    void onGetConfiguration();
    // The read half of onGetConfiguration, split out so it can be repeated once
    // after a password is proved. allowUnlockRetry is false on that second run,
    // so a device that is still refusing cannot put the prompt in a loop.
    void runGetTransfer(bool allowUnlockRetry);
    // Offered when a read comes back ERR_LOCKED: names Get Configuration, which
    // is the only function a 2.3.0 unit refuses a table read for, and proves it
    // (then Protected Comms too, silently, for a unit still running the
    // retired 2.2.x read gate). True means the read is worth trying again.
    bool offerProtectedCommsUnlock(const QString &title);
    // There is deliberately no unlockDeviceMessagesForSend(). It read the
    // device's message table before every Send and proved a per-message password
    // for each marked record, because the firmware refused to erase one. 2.3.0
    // deleted that gate, the per-message key and the CMD_MSG_ACCESS_RESPONSE
    // handler it used, so a Send is refused for exactly one reason — the Send
    // password — which onSendConfiguration proves at the top. Reinstating it
    // would send opcode 0x40 at a device that now NACKs ERR_INVALID_CMD.
    void onMonitorChannels();
    void onCanViewer();
    void onResetDevice();
    void onDeviceStatus();
    void onGetDeviceInfo();
    void onUpdateFirmware();
    void onLedBrightness();
    void onUsbMode();
    void onEventLog(); // a CAN Triple 2.0's event log (firmware 2.1.0)
    // Open the manual at one page — context help for dialogs that emit
    // helpRequested(). See HelpWindow::showPage.
    void showHelpPage(const QString &pageFileName);
    void onSetAccessPasswords();
    void onFirmwareLicense();

    // Tools / Help
    void onChannelEditor();
    void onLuaConsole();
    void onConnectionSettings();
    void onOptions();
    void onConnect();
    void onDisconnect();
    void onHelpContents();
    void onAbout();

    // Makes sure the connected device will accept what we are about to do:
    // reads which access passwords it has set and, if the one for `fn` is in
    // force, asks for it and proves it. Returns false when the user gives up or
    // the link fails, in which case the caller must not proceed.
    //
    // For EditProtectedComms it first tries the key this session already holds
    // — typed earlier, or carried inside a .ct3s — so a customer deploying a
    // locked configuration is never asked for a password they were never given.
    bool ensureDeviceAccess(AccessFunction fn);

    // Do these mapped tables fit the connected unit's reported capacity? Reads
    // CMD_GET_CAPACITY and, on a shortfall, names the tables in a warning
    // titled `title`. False means the caller must not send. See the definition.
    // `unit`, when given, gets the capacity the unit reported (builtIn() for
    // firmware without the report): what tablesForUnit() needs to send in the
    // unit's own record form.
    bool tablesFitDevice(const DeviceTables &tables, const QString &title,
                         DeviceCapacity *unit = nullptr);

    // Enables each Calculations item only when the target firmware has that
    // table at all: a variant built without integrators offers no Integrators
    // dialog, with a tooltip on the disabled item saying where to change the
    // target. Runs on document reset and whenever the target changes.
    void updateCapacityGates();

    // The status bar's memory figures (memoryUseOf, plan_budget.h): the flash
    // and RAM the document takes of a target that sizes it by memory (a CAN
    // Triple 2.0 from phase 4), beside what that target has; on a target with
    // fixed tables, a note that says so. Worked out from the whole document,
    // so changes reach it through m_memoryTimer, a moment after the last one.
    void updateMemoryStatus();
    // The status bar's word on which product and firmware the document is made
    // for (targetSummary, target_features.h): a link to File > Target Firmware.
    void updateTargetStatus();
    // Sizes the open document for the connected CAN Triple 2.0 when that unit
    // sizes a configuration by its memory: on its own for a document nobody
    // has chosen a target for (adoptsUnitTarget, unit_target.h), at a New and
    // when such a unit connects; whatever the document when `asked` (the
    // status bar's offer was clicked).
    void adoptUnitTarget(bool asked);

    // Reflects whether there is a document at all. From launch until the first
    // New, Open or Get there is none: the window shows the start page and every
    // command that reads or edits the document is disabled, with a tooltip
    // saying why. Runs at construction and after each of those three succeeds.
    void updateDocumentState();

    // "May this session lower a Protect Communication marking?" — which by spec
    // means a CONNECTED DEVICE confirming the Protected Comms password.
    // Handed to Communications Setup as a ProtectedCommsProver so the dialogs
    // never touch the link themselves. Reports its own failures; false means
    // leave the marking alone.
    bool proveProtectedCommsForEdit();

    void buildMenus();
    void buildCentral();
    // Reflects the document's protected-comms state: which of Reveal / Conceal
    // is useful, and what the status bar says. Unlike the old write-protection
    // gate this disables NOTHING wholesale — protecting a message locks that
    // message and its channels, not the rest of the document, so a customer can
    // still build their own math, transmit messages and calculations around it.
    void updateProtectionState();
    void updateWindowTitle();
    void updateConnectionStatus();
    bool ensureConnected(); // opens Connection Settings when offline
    // Ask the unit just connected which board it is (CMD_GET_HARDWARE) and
    // keep the answer for this connection; the status bar shows it. Quick to
    // give up on a port with nothing behind it.
    void identifyConnectedUnit();
    // Whether the connected unit is its own USB device (the CAN Triple 2.0),
    // whose port goes away whenever it restarts: its report says so, and a unit
    // not yet identified is recognised by its port (usb_port.h).
    bool unitIsUsbDevice() const;
    // After a restart this window asked for, wait for such a unit's port to
    // come back and reconnect, with a progress window titled `title`. False,
    // having said why, when it does not come back.
    bool reconnectAfterRestart(const QString &port, qint32 baud, const QString &title);

    Configuration m_config;
    DeviceLink m_link;
    QPointer<MonitorChannelsDialog> m_monitorDialog;
    QPointer<CanViewerDialog> m_viewerDialog;
    QPointer<HelpWindow> m_helpWindow;
    QPointer<LuaConsoleDialog> m_luaConsole;
    QMenu *m_recentMenu = nullptr;
    // False until the first New, Open or Get — see updateDocumentState().
    bool m_hasDocument = false;
    // The central area's two faces (buildCentral): the start page, and the
    // document page behind it.
    QStackedWidget *m_central = nullptr;
    QWidget *m_startPage = nullptr;
    QWidget *m_documentPage = nullptr;
    QLabel *m_recentHeading = nullptr; // the start page's recent-files block
    QLabel *m_recentLinks = nullptr;
    // New, per product: File > New's items and the start page's links
    // (updateNewActions).
    QAction *m_newV2Action = nullptr;
    QAction *m_newV1Action = nullptr;
    QCommandLinkButton *m_newV2Link = nullptr;
    QCommandLinkButton *m_newV1Link = nullptr;
    // Every menu item that reads or edits the document; updateDocumentState()
    // switches the lot. The Calculations items are not on it — they answer to
    // the target firmware as well, so updateCapacityGates() gates them.
    QList<QAction *> m_documentActions;
    QLabel *m_connectionLabel = nullptr;
    QLabel *m_documentLabel = nullptr;
    QLabel *m_lockLabel = nullptr;
    QLabel *m_targetLabel = nullptr; // updateTargetStatus()
    QLabel *m_memoryLabel = nullptr; // updateMemoryStatus()
    QTimer *m_memoryTimer = nullptr;
    // The connected unit's capacity report when it is a CAN Triple 2.0
    // (identifyConnectedUnit); empty otherwise, and once it disconnects.
    std::optional<DeviceCapacity> m_unitCapacity;
    // Whether this document's target was chosen in Target Firmware: then no
    // unit resizes it on its own. Cleared by New, Open and Get.
    bool m_targetPicked = false;

    QAction *m_revealAction = nullptr;
    QAction *m_concealAction = nullptr;
    QAction *m_connectAction = nullptr;
    QAction *m_disconnectAction = nullptr;
    // The Calculations items updateCapacityGates() switches.
    QAction *m_mathAction = nullptr;
    QAction *m_conditionsAction = nullptr;
    QAction *m_timersAction = nullptr;
    QAction *m_countersAction = nullptr;
    QAction *m_integratorsAction = nullptr;
    QAction *m_pidAction = nullptr;
    QAction *m_constantsAction = nullptr;
    QAction *m_tablesAction = nullptr;
    QAction *m_scriptAction = nullptr;
    // Online > Connect's memory, this session only: the port is chosen fresh
    // every run by design, but within a run "the one I was just using" is
    // almost always the answer.
    // Which board is on the other end of the link, as it answered when this
    // connection was made (identifyConnectedUnit). Empty while disconnected,
    // and when the unit did not answer.
    std::optional<DeviceHardware> m_deviceHardware;
    // A CAN Triple 2.0's USB mode as it answered on connecting, for the status
    // bar's note on a unit that starts as the SocketCAN adapter or fell back
    // from it. Empty while disconnected and on units that cannot say.
    std::optional<device_session::UsbModeInfo> m_usbMode;
    // Monitor Channels asked for with no document open: the user agreed to
    // read the device's configuration first, and the monitor opens when that
    // Get finishes (onMonitorChannels; runGetTransfer's finished handler).
    // Meaningful only while m_getInProgress.
    bool m_monitorAfterGet = false;
    bool m_getInProgress = false; // a ConfigTransfer::get is running
    // The open document is the project a CAN Triple 2.0 kept with its
    // configuration, opened by a Get and not saved yet: the title and the
    // status bar call it by the name it was sent under (m_unitProjectFile,
    // empty when it was sent before it had one). Cleared by every New, Open
    // and Get (documentReset), and moot once a Save gives it a path.
    bool m_fromUnitProject = false;
    QString m_unitProjectFile;
};

} // namespace ct
