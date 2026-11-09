# Online: Send, Get &amp; Flash

The Online menu moves configurations between the editor and a connected CAN Triple. The document model is offline-first: nothing you edit reaches the device until you send it, and nothing on the device changes the document until you get it. If no serial connection is open, commands that talk to the device first open Connection Settings so you can connect. That includes Monitor Channels, the CAN Viewer and the Firmware License Manager, which open only once a device is connected; the License Manager then opens showing the unit's current licence.

<table>
<tr><th>Command</th><th>Shortcut</th><th>What it does</th></tr>
<tr><td>Connect</td><td></td><td>Opens the serial link. Connection Settings
asks which port to use and closes itself once the link is open; with
<b>Remember last connection</b> ticked in <b>Tools → Options…</b>, Connect
goes straight back to the last port and asks only when that port is gone. The
status bar's right side shows the result, and which board answered — CAN
Triple or CAN Triple 2.0 — with its firmware version.</td></tr>
<tr><td>Disconnect</td><td></td><td>Closes the serial link. The device keeps
running its configuration; the live windows simply stop updating.</td></tr>
<tr><td>Send Configuration</td><td>F5</td><td>Programs the open document onto the device and saves it to flash.</td></tr>
<tr><td>Send Secure Configuration…</td><td></td><td>Installs a sealed <code>.ct3s</code> package without opening or displaying it.</td></tr>
<tr><td>Get Configuration</td><td></td><td>Reads the device's configuration back into the editor.</td></tr>
<tr><td>Monitor Channels…</td><td>F3</td><td>Live channel values, and per-channel overrides on firmware 1.0.12 — see <a href="monitor.md">Monitoring Live Values</a>.</td></tr>
<tr><td>CAN Viewer…</td><td>F4</td><td>Raw frame monitor and inject-frame form, with Vector <code>.asc</code>, SocketCAN <code>.log</code> and PEAK <code>.trc</code> export.</td></tr>
<tr><td>Reset Device</td><td></td><td>Reboots the device; it reloads its saved configuration.</td></tr>
<tr><td>Device Status…</td><td></td><td>Uptime, bus counters, which board it is, identity, passwords and fleet information.</td></tr>
<tr><td>Get Device Info…</td><td></td><td>The manufacturing record burned into the unit at build: maker, product, hardware version, serial and date, plus the chip's MCU ID.</td></tr>
<tr><td>LED Brightness…</td><td></td><td>A CAN Triple 2.0's LED brightness, 5 % to 100 % of standard, kept by the unit — see <a href="#brightness">LED Brightness…</a>.</td></tr>
<tr><td>USB Mode…</td><td></td><td>Whether a CAN Triple 2.0 is the Device Manager's port or a SocketCAN adapter for Linux, now and at power-up; the way back from the adapter — see <a href="#usb-mode">USB Mode…</a>.</td></tr>
<tr><td>Set Access Passwords…</td><td></td><td>Device-held function passwords — see <a href="licensing.md">Firmware Licensing &amp; Access Keys</a>.</td></tr>
<tr><td>Firmware License Manager…</td><td></td><td>Writes the unit's licence: manufacturer, model, version, Firmware Key and FW Updater Password — see <a href="licensing.md">Firmware Licensing &amp; Access Keys</a>.</td></tr>
</table>

## Send Configuration (F5)

To program the device with the open document, choose Online → Send Configuration. The command runs these steps in order:
1. **Access password.** If the device protects "Send a Configuration", you are asked for that password first — there is no point mapping a send the device will refuse.
2. **Fleet identity check.** The same rules the uploader applies are run against the connected unit. Here a failing rule is *advisory*: it is shown with its reason and a Yes/No question defaulting to No, because Send is the engineer's command and a bench unit is routinely re-loaded. Upload Configuration… is the path that refuses outright.
3. **Validation.** If the configuration has any Error, the send stops and Check Channels opens — see [Validation &amp; the Config Summary](validation-report.md).
4. **The Protect Communication gate.** If any message being sent is marked **Protect Communication**, the connected unit must confirm the **Protected Comms** password the configuration carries — any of the unit's four slots will do. A unit that cannot is **refused**, with the reason named: it has no Protected Comms password set, the configuration carries none of its own, the two do not match, or the unit could not even be asked. See [Sending a configuration that contains protected messages](communications.md#protectedsend). When the only Protect Communication messages are switched **Off** — not sent, so the gate does not run — a unit with no Protected Comms password gets a Yes/No warning instead: it cannot guard what those markings promise, and the fix is Online → Set Access Passwords…
5. **The target.** A document is checked against its [target firmware](files.md#target), the firmware it was made for. When the connected unit is not that firmware, the configuration is checked again against the unit. Anything the unit cannot run (a CAN Triple 2.0's CRC8 elements or CAN FD data rates above 2 Mbit/s on a CAN Triple, for instance) stops the send with the list, and nothing is sent. Anything that comes out differently on the unit, above all names it keeps shorter, is listed in the confirmation under **On this unit**, so you can cancel. To work on the configuration for that unit, make it the target (File → Target Firmware…) and use Check Channels.
6. **Confirmation.** A dialog summarises what will be sent (messages, channels, math, User Conditions, counters, timers), the bus settings that will be applied, and any mapper warnings. It asks for a required **Configuration Title :** (stored on the device, up to 32 bytes) and offers two checkboxes:
    - **Lock this configuration to this device** — stores the device's unique chip ID with the configuration, so the device refuses to run it if it is copied to a different CAN Triple. Sending to another device re-binds it. Offered only when the firmware can report a device ID.
    - **Reset device after sending** — reboots the unit once the transfer completes.
    - **Store this project on the unit** — offered by a CAN Triple 2.0, which keeps this whole document with the configuration, so [Get Configuration](#get-project) gives it back as it is now: its script source, comments and every name as typed. Ticked unless you untick it, and the choice is remembered for each document file. Untick it to send the configuration alone; the unit then keeps no project. Greyed, with the reason in its tooltip, when the project is larger than the unit keeps.

> **Note:** Nothing on the device asks for a password because of a message marking — the Protect Communication check above runs before the transfer starts, and acting on it is this program's doing. Earlier releases asked for one during the transfer — the device refused to erase a marked message, so a send to a unit somebody else had protected stopped at the first step. That rule is gone: **removal is permitted at every protection tier**, so a send always clears what the unit is holding. See [Communications Setup](communications.md).

The transfer itself opens with a **configuration clear**: the device's running configuration is erased before the new tables are written. The tables are then sent in chunks, the per-bus CAN setup is applied (v2 firmware; v1 NACKs the step and it is reported as skipped), the sent tables are **verified by reading every record back and comparing the echoed bytes** with what was written, and finally the image is **saved to flash**, which is what makes it boot-persistent — it reloads automatically at every power-up. The configuration's own revision number rides the save step, so the version the device reports afterwards matches the tables it just committed. A project being stored goes in after everything else and is read back with the rest; one that does not go in whole fails the Send before the save, and a CAN Triple 2.0 keeps running what it had.

> **Warning:** Cancelling or losing the link mid-send leaves the device cleared but not reprogrammed — the clear has already happened and the flash save has not. Send again before relying on the unit.

> **Note:** On firmware too old to save to flash, the result message says so: the configuration lives in device RAM and is lost at power-off. If the device guards "Get a Configuration" and that password is not proved, the verify pass is skipped and listed under "Skipped" in the result — the send itself still completes.

## Send Secure Configuration…

Installs a `.ct3s` package on the connected device **without opening it**: the package's sealed install stream is relayed frame by frame and the device decrypts it, so nothing about the package reaches the document, the screen, or this process at all. The configuration you have open stays untouched. This is the command to use when the person at the laptop is entitled to install a configuration but not to read it.
- A plain `.ct3` is refused by name — open it and use Online → Send Configuration, or build a package with File → Secure Configuration Builder… first. See [Configuration Files (.ct3)](files.md).
- A package with **no install policy** is also refused, and so is a package with **no install stream** (one saved from the editor rather than built). "This package makes no demands" is not something a package is allowed to be; rebuild it with the Secure Configuration Builder.
- The policy is checked **before the device is touched** and before a single frame goes out — a package that does not belong on this unit must never get as far as partially overwriting it. A failure refuses with no override, and names the field and both values so you can tell whether you picked up the wrong file or the wrong unit.
- The Firmware Key is not a string comparison: the device must **prove** it by answering a challenge the package carries, so a look-alike reporting the right manufacturer and model still fails — and this Manager never holds the key. A unit with no licence cannot match anything, so it takes no packages at all — issue a licence first. See [Firmware Licensing &amp; Access Keys](licensing.md).
- No Send password is asked for. The sealed frames carry their own authority on the device, and if the package sets device passwords they are written from inside the stream, **before** the configuration, so they commit to flash with it.
- The install saves to flash and stamps the package version. There is no verify pass: the device answers every frame as it lands, and a refused frame ends the install with the frame named. A refusal also ends the sealed session on the device, so the install starts again from the beginning rather than resuming — "try again" is the whole remedy.
- Needs device firmware **1.0.8** or newer. An older unit refuses the first frame and the message says which firmware to update to. A package built by an older Manager (format 2) installs through the path it always used, with the Send password prompt and verify pass that path has.

## Get Configuration

Reads the device's configuration into the editor, replacing the current document (you are asked first if it has unsaved changes). If the device protects "Get a Configuration", that password is proved first.

The read recovers every message, channel, math channel, User Condition, counter, timer, constant, table and integrator, the stored configuration title, and — on current firmware — the live bus setup (mode, bit rates, termination), so what comes back can be re-sent without guessing. A [device script](device-scripts.md) comes back as well, as the **compiled bytecode** the device stores — sending that document back puts the same script on a unit byte for byte. What a Get cannot recover from the configuration alone is a script's *Lua source*, because bytecode does not turn back into source: the Script Editor shows a retrieved script as a [read-only disassembly](device-scripts.md#retrieved), and replaces it only if you deliberately ask it to. A CAN Triple 2.0 that keeps the project it was sent with gives the source back with it: see [below](#get-project).

On firmware that cannot report its bus setup, the assumed bring-up rates are used and a note tells you to check Connections → Communications before sending. A bus running listen-only reads back as enabled, and a note is raised whenever that conversion happens.

> **Note:** A device holding a configuration that was locked to a *different* CAN Triple reads back as empty, because its engine refused to load the image. Get Configuration says so instead of handing you a blank document: send a configuration to that device to replace it.

<a id="get-project"></a>

### A CAN Triple 2.0 that keeps its project

A CAN Triple 2.0 sent a configuration with **Store this project on the unit** ticked keeps the document it came from. Get Configuration then opens that document exactly as it was sent: its script's Lua source, its comments, its names and its layout, everything a configuration on its own leaves out. The status bar says so, and the window is titled with the name the project was sent under until you save it, which File → Save As offers.

It is opened only while the unit still runs exactly what was sent with it. If the configuration has been changed since, by another tool writing to the unit, you are asked whether to open the project as it was sent or the configuration as the unit runs it now. A stored project that cannot be read is named in the result, and the configuration is rebuilt from what the unit runs, as on any other unit. A unit sent a configuration without its project, or by a secure package, holds none.

### Reading a device that holds marked messages

It just works. A configuration containing [Read Only, Hidden or Protect Communication](communications.md) messages reads back in full — no password is needed to retrieve one, and Get is never refused because of a marking.

The markings survive the round trip, which is the only thing the device does with them: it carries the level on the wire so that a Get followed by a Send cannot quietly turn a Hidden message into an ordinary one. It never reads the level to decide anything.

> **Note:** **The passwords survive too.** The device stores the configuration's four [Message Passwords](communications.md#passwords) — as derived keys, in its configuration store — and each marked message records which of the four guards it, so a Get re-guards every marked message with the password it names. Where the open document already holds a password in a slot, the document's own value wins.

A **Read Only** message shows every field and cannot be edited. A **Hidden** or **Protect Communication** message is **concealed**: its CAN ID, frame layout, timing and every channel's bit positions are withheld from a viewer without the password, in the sections list, the section editor, Check Channels and the reports.

What the device cannot give back is the **name** you gave a section — message names are not stored on a CAN Triple at all. So a Get matches each message the device returns against the section already open in this document — first by bus, CAN ID and direction, and where that finds nothing, by bus and name — and puts the password and the name back on it. The second match matters because the first is made of exactly the field you are most likely to have just edited: renumber a message, Get, and without it the password went quietly over the side. A message the device no longer has drops from the document, as it should: a Get reports what the hardware holds.

Two consequences worth knowing. A message the open document has *never* seen arrives under a neutral name such as "Hidden message 1" rather than one built from its CAN ID — concealment extends to the name — and the placeholder is replaced with an ordinary automatic name the moment the marking is released. Such a message still arrives **guarded**, by the Message Password it names. What a device never delivers, a file still can: a marking with no password behind it is **concealed from everybody**, and reads **(hidden — no password)** so that nobody goes hunting for a password that was never written down — see [Marking a message](communications.md#marking).

> **Note:** Concealment, not visibility, is the deliberate choice here. The tempting alternative — showing such a message in full, on the reasoning that a marking nobody can supply a password for would otherwise be unopenable — has it backwards: it puts a padlock and the word "hidden" over a row that lists its channels and opens its whole layout on a double-click. A message nobody can open is exactly what a marking with no password *is*; the answer is to say so plainly, not to publish the message.

> **Warning:** Be clear about what this is and is not. **All three markings are conventions of this program.** The device enforces nothing about them: it holds those fields and hands them to anything that speaks its protocol, so any other serial tool reads a marked message in full and writes over it freely. A plain `.ct3` is scrambled rather than legible, so a text editor no longer defeats them there — but this program does, because a .ct3 carries its own key and opening one reveals everything in it. The one promise that is actually kept is a **.ct3s** package, which keeps the markings closed on somebody else's machine. If the protocol must stay secret from a determined reader, the answer is not to ship it to them.

> **Note:** The device could have been made to refuse overwriting or erasing a marked message without its password, and deliberately was not. Such a rule makes a unit whose password has been lost impossible to clear or reconfigure at all, and it is defeated on the bench anyway by clearing the device and writing a fresh message over the top. Enforcement that cannot hold is worse than an honest convention, and the help is written to match what the product does.

## Reset Device

Reboots the unit after proving the "Send a Configuration" password. It re-initializes and reloads its saved configuration from flash; live streams pause briefly.

> **Note:** There is deliberately no separate "save to flash", "load from flash" or "clear" command. Send Configuration already saves; the device runs its configuration directly out of flash, so what it is running and what it has stored cannot differ; and **wiping a unit is File → New followed by Send** — every Send begins with the same flash erase a dedicated clear performed, so an empty document empties the device. The empty-Send route also keeps the device's access passwords stored, where the old dedicated command erased their flash copy along with the configuration and a unit power-cycled after it came back with no passwords at all.

## Device Status…

One read-only report of what the unit is and what it is doing:
- Uptime and per-bus receive/transmit frame counters.
- Active table counts (messages, channels, math, User Conditions).
- Firmware protocol version.
- Which board it is — CAN Triple or CAN Triple 2.0, with the board revision where the unit records one — its processor, and the firmware and bootloader versions it runs. Firmware older than 1.0.15 cannot say, and every unit running it is a CAN Triple.
- MCU ID and whether the stored configuration is locked to a different unit (which is why an apparently inert device shows 0 active messages).
- Readout protection: whether the flash can be read over the debug port. A licensed unit locks itself at boot from firmware 1.0.9 — see [Readout protection](licensing.md#readout).
- Which access passwords are set — never their values. This tells you in advance that a Send or Get will ask for a password.
- The firmware licence (manufacturer, model, version) and which of its two secrets the unit holds, plus the configuration version it is running — see [Firmware Licensing &amp; Access Keys](licensing.md).

<a id="device-info"></a>

## Get Device Info…

Who built this board, what it is, and when. Five values, burned into the STM32's one-time-programmable area during manufacture, with the chip's own 96-bit MCU ID beside them — the same ID Device Status shows, and the one a package's Match MCU ID is checked against:

<table>
<tr><th>Field</th><th>Example</th></tr>
<tr><td>Manufacturer</td><td>Minton Performance</td></tr>
<tr><td>Product</td><td>CAN Triple</td></tr>
<tr><td>HW Version</td><td>1.05</td></tr>
<tr><td>HW Serial Number</td><td>1001</td></tr>
<tr><td>MCU ID</td><td>0123456789ABCDEF01234567</td></tr>
<tr><td>Date of Manufacture</td><td>31 August 2026</td></tr>
</table>

**None of it can ever change.** OTP memory is programmed once and has no erase, so what a unit reports here it reports for the life of the part — which is what makes it worth quoting on a warranty claim, and why this application has no way to write it. Burning the record is a manufacturing step performed once by a separate tool.

Below the record the dialog names the **Board** — CAN Triple or CAN Triple 2.0, with a revision where the unit records one — and its **Processor**. These come from the chip itself rather than from the burned text, so they are right even on a unit whose record was never burned (firmware 1.0.15 and newer). The exception is a CAN Triple 2.0's revision: from firmware 2.1.0 the unit reads it from the HW Version in its record, such as 2.01, so the two agree. A unit whose record has no HW Version in that form shows revision 2.00, which Device Status calls *assumed*.

It is a separate dialog from Device Status for that reason. Device Status answers *what is this device doing*, and every line of it can differ between two readings a second apart. This answers *what is this device*, and no line of it can differ at all.

> **Note:** **Unknown** means that field was never burned. Each field occupies a whole number of double-words and OTP is programmed one double-word at a time, so a board can carry a manufacturer and no serial number — that is what one looks like between two stages of provisioning, and each field is reported on its own. An unburned field reads back as all 0x00 or all 0xFF; neither is a value, so neither is shown as one. A unit whose OTP was never touched at all says so in a sentence rather than as five Unknown rows.

The date is read as DDMMYYYY. A field that is not a readable date is shown exactly as it was burned and labelled as such, rather than corrected to the nearest plausible day — a wrong date presented as a right one is worse than one that visibly does not parse.

No password is needed, deliberately. Nothing here describes a configuration, and an RMA cannot be conditioned on holding the password of the configuration being returned as faulty — so a locked-down unit still answers this. On firmware older than the command the dialog says so and points out that the record is in the chip either way, so nobody concludes the board was never provisioned and burns a second one over the top of it.

<a id="event-log"></a>

## Event Log…

A [CAN Triple 2.0](can-triple-2.md) with firmware 2.1.0 or later keeps a log of what has happened to it, in memory a power cut does not lose: the 128 most recent events, the oldest dropped first. **Online → Event Log…** reads it, newest first. It is the first thing to look at when a unit in a vehicle "did something odd last Tuesday".

<table>
<tr><th>What</th><th>Detail</th></tr>
<tr><td>Started</td><td>Why: power on, a brownout, the reset pin, a restart
asked for (an update, a command), or the watchdog — the firmware stopped
responding.</td></tr>
<tr><td>New firmware's first start</td><td>The version now running.</td></tr>
<tr><td>Configuration saved</td><td>Its version, from a Send.</td></tr>
<tr><td>Stored configuration not loaded</td><td>Why: it belongs to another unit,
or needs more memory than this firmware has, …</td></tr>
<tr><td>CAN<i>n</i> went bus-off</td><td>At most one record a minute for each
bus; a repeat says how many times since the last.</td></tr>
<tr><td>CAN<i>n</i> went error passive</td><td>The bus's transmit and receive
error counts.</td></tr>
<tr><td>Supply dipped</td><td>How low: below 8 V, once it had been above 9 V
(so a bench supply turned up slowly is not a dip).</td></tr>
<tr><td>Supply back</td><td>Above 9 V again, and the lowest it went.</td></tr>
<tr><td>Device script stopped on a fault</td><td>The fault.</td></tr>
<tr><td>Asleep / Awake</td><td><a href="gateway.md#sleep">Vehicle sleep</a>
beginning and ending.</td></tr>
<tr><td>Log cleared</td><td>The firmware that cleared it.</td></tr>
</table>

**When** is the start the event happened in — the unit counts its starts — and how long after it, plus how long ago for the current start. A record a power cut caught half-written reads as *lost* rather than as whatever was there before.

**Refresh** reads it again, **Save As…** writes it to a CSV file for a support request, and **Clear…** empties it; like a Send, clearing needs the unit's Send password. Reading it needs none.

<a id="brightness"></a>

## LED Brightness…

Sets how bright a [CAN Triple 2.0](can-triple-2.md)'s lights are, from **100 %**, the standard brightness, down to **5 %** of it. One setting covers every light, and bright and dim change together, so every light still reads the same way (a bus pulsing with traffic still pulses).
- The unit's lights follow the slider as you drag it, so you can judge the brightness where the unit is mounted. The percentage beside **OK** is the level the slider is at; the arrow keys move it one percent at a time. **OK** sends the brightness to the unit, which keeps it; **Cancel** puts back the brightness it had when the window opened.
- The unit keeps the setting itself, across restarts and firmware updates. It is not part of the configuration: a Send leaves it alone, and a Get does not read it.
- Changing it needs the unit's **Send a Configuration** password, when one is set; the window asks for it first.
- A CAN Triple has no brightness setting, and the command says so.
- While the unit installs a firmware update, its bootloader shows the update's colours at the standard brightness.

<a id="usb-mode"></a>

## USB Mode…

A [CAN Triple 2.0](can-triple-2.md) is one of two USB devices at a time: the **Device Manager's port**, the serial port everything in this application uses, or a **SocketCAN adapter**, which Linux's own `gs_usb` driver makes three CAN network interfaces of, one for each bus (the `cantriple-socketcan` package for Linux sets that up). As the adapter the unit has no serial port, so the Device Manager cannot reach it until it is the Device Manager's port again.

The window says which the unit is and which it starts as at power-up, and offers three choices:
- **The Device Manager's port, now and at every power-up** — the normal mode, and the way back for a unit that was set to start as the adapter. The unit stays connected.
- **A SocketCAN adapter until it restarts**, then the Device Manager's port again.
- **A SocketCAN adapter, now and at every power-up.**

Choosing the adapter ends the connection at once: the unit leaves the USB bus for a moment and comes back as the adapter. It asks for the unit's **CAN Viewer** password first, when one is set, since the adapter reads and writes the buses as the CAN Viewer does. Going back to the Device Manager's port never needs a password. While the unit is the adapter, its own configuration keeps running.

**Getting back from the adapter.** A PC that cannot use the adapter (Windows, or Linux without the package) gets the Device Manager's port by itself: plug the unit in and, within a few seconds on Windows or a minute on Linux, its port appears and Connect finds it. The status bar then says **fell back from SocketCAN**; choose the Device Manager's port here to keep it so, or the unit is the adapter again for the next computer once the cable comes out. A unit made the adapter until it restarts does the same from firmware 2.0.11, on every computer but the one that chose it. On Linux, **Online → Connect** also lists a unit that is the adapter now, as **CAN Triple 2.0 *ID* — SocketCAN adapter now**, and connecting to it switches it back (Linux's `ctriple manager` does the same).

The status bar also notes a unit that **starts as SocketCAN**, so it does not surprise anyone at its next power-up. The mode is the unit's own setting, kept beside its configuration: a Send leaves it alone, and a Get does not read it. It needs CAN Triple 2.0 firmware 2.0.10 or later.

## After a firmware update

> **Note:** Some firmware updates change the format the configuration is stored in. When that happens the device validates its stored image, rejects it, and comes up with an empty configuration that has to be sent again — the Update Firmware dialog warns you in advance when an image will do this. Most updates leave the stored configuration intact. See [Updating Firmware](firmware-update.md).
