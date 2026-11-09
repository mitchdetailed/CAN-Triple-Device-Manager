# CAN Triple Device Manager

A Windows desktop configurator for the [CAN Triple](https://github.com/mitchdetailed/CAN_Triple)
gateway (STM32G473CBT6, 3× CAN), with a classic dash-manager layout and
navigation for communications, messages, and channels.

Talks to the device over the ST-Link virtual COM port (USART1, PB6/PB7,
7,372,800 baud — ST-Link **V3** required for that rate). Built and released
together with the **firmware in [`firmware/`](../firmware/README.md)**: one
repository, one wire format, one release.

**Installing rather than building?** The Windows installer — application,
device drivers, firmware and the initial programming tool in one Setup — is
published on
the repository's **Releases** page. The manual is browsable under `docs/` in
the published repository, and ships inside the program as Help → Contents (F1).

Capacities: **500 messages** (receive or transmit, mixed freely), **1000
channels** (a shared pool), 100 math channels, 200 conditions, 50 up/down
counters, **50 timers**, 100 constants, 32 message relays, 20 Transmit CRC8
rules, 8 integrators, and
8 lookup tables of each kind — 2x16 (1 axis, 16 sites) and **8x8** (2 axes,
64 cells). Channel names reach the device as up to **31 UTF-8 bytes**.

## Highlights

- **Connections → Communications…** — per-bus tabs (CAN 1–3) with Mode, Rate,
  FD Data and a **Termination Resistor** toggle (drives the board's 120Ω
  resistor, persisted across reboots), a sections list, and
  New/Edit/Remove, exactly like Dash Manager's Communications Setup.
- **Section editor** — Parameters (device, alignment, timeout, standard/
  extended base address with hex↔dec readout, message length) and
  Received/Transmitted Channels tabs incl. compound (multiplexed) messages —
  every channel lives under a multiplexor identifier (no shared "always" set; a
  channel needed in every variant is defined in each identifier). **Compound
  transmit** adds a **Transmit Mode** (Batch = all IDs each period, Sequential =
  one ID per period round-robin), plus a CAN-Triple-specific
  gateway-routing group. A third Message Type, **Message Relay**,
  is a masked-ID gateway rule: it forwards whole frames whose ID
  matches `address & bitmask` (or, with **Invert Result**, the non-matching
  frames) from its bus to the other two selected buses — no channels involved.
  A fourth, **Transmit CRC8**, is a transmit message that stamps a configurable
  CRC-8 checksum (polynomial / init / final XOR / reflection, computed over up
  to 15 elements — identifier bytes, frame bytes after packing, or literal
  bytes) into one byte of each frame it sends, channels packed first and the
  stamp last, and publishes the value to a channel; the device runs up to 20
  such rules across the buses.
- **Add Comms Channel** — DBC-style start bit / bit length / DBC type
  (unsigned, signed, IEEE754) with DBC factor + offset scaling
  (`physical = raw × factor + offset`), live-validated against what the firmware
  can actually extract and read back exactly on Get.
- **Import DBC…** (per-bus button in Communications Setup) — opens a `.dbc`
  file into a checkable tree of messages and signals. Pick what to receive,
  rename channels and set their Channel Type inline, then import. Motorola
  start bits are converted to the app's LSB convention automatically, and
  multiplexed messages import as **compound sections** (one per multiplexor
  value). Set **Import as** to Transmit Messages to go the other way: each
  ticked signal becomes a row sending an existing channel (prefilled by name,
  or double-click to pick), no channel is created, the DBC offset changes
  sign to suit the transmit row's added Offset, and a `GenMsgCycleTime`
  becomes the message's period.
- **Select Channel** — searchable list of the document's user-created
  channels with any-order word-prefix matching ("temp eng oil" finds
  Engine Oil Temp); create and edit channels via New…/Edit….
- **Calculations** — Math Channels, User Conditions, **Timers**, **Up / Down
  Counters**, **Integrators**, **Constants**, **Tables** and **Device Script**
  editors, each mapping onto the matching firmware table. A constant is a custom
  channel carrying a fixed value the firmware writes every evaluation pass; an
  integrator accumulates a rate over time; a Device Script is code the device
  itself runs each evaluation pass. **Tables** are value lookups —
  8× 2x16 (one axis, up to 16 sites) and 8× **8x8**
  (X + Y axes, up to 8 sites each, 64 cells) — with each axis Interpolated or
  Discrete (centered); the looked-up value drives a generated output channel.
- **Online** — Send Configuration (F5, chunked + read-back verified, applies
  bus rates via CONTROL_CAN), **Send Secure Configuration…**, Get Configuration,
  Monitor Channels (F3, live value stream, per-channel overrides on
  firmware 1.0.12), CAN Viewer (raw
  frame monitor + frame injection), Reset Device, Device Status…, **Get Device
  Info…**, Update Firmware…, **Firmware License Manager…** and **Set Access
  Passwords…**. Get also reads the buses' modes, rates
  and termination back off the device via `CMD_READ_CAN_SETUP`, so the document
  reflects what the buses are actually running, not an assumption.
- **Online → Set Access Passwords…** — function passwords held
  **in the device**: Send a Configuration, Get a Configuration, **CAN Viewer**
  (device firmware 1.0.14: raw frames and frame injection), and **Protected
  Comms with four slots** (any slot opens, so one unit can accept sealed
  configurations from several suppliers; only Slot 1 also updates the open
  document's own password). Each folds into a 4-byte key the device stores
  write-only and proves by challenge-response, so a serial capture is worth
  nothing next time. Send and Get are real device gates; Protected Comms is
  what a unit confirms before a configuration containing **Protect
  Communication** messages will be sent to it, and before this application
  opens an existing Protected message. The Message Password guarding that
  message is still required; this is not a master key over it.
- **Message markings** (section editor: **Read Only**, **Hidden**, **Protect
  Communication**) are one ordered level. Read Only is visible and not editable;
  Hidden and Protect Communication also withhold the CAN detail; the channels a
  marked message carries are read-only at every level, with their names still
  visible so a customer can use the values. **A marked message is guarded by one
  of the configuration's four Message Passwords**, chosen on the Passwords tab
  of Communications Setup; moving a marking costs the password guarding it —
  raising as well as lowering — and a message wears one marking at a time. Opening a hidden message does not leave it open:
  closing the editor with the box still ticked re-locks it. **Removal is
  permitted at every level** — in the dialog, from a script and on the device —
  because protecting a message protects its protocol, not its place in a
  configuration. All three are conventions of this application: the device
  enforces none of them, and a plain `.ct3` — scrambled though it now is —
  carries its own key, so only a `.ct3s` keeps a marking closed on somebody
  else's machine.
- **Online → Firmware License Manager…** — the licence a unit carries: Firmware
  Manufacturer, Model and Version, plus two secrets that are not alike. The **FW
  Updater Password** is the gate: blank means anyone who connects may rewrite the
  record, set means the device demands it first. The **Firmware Key** is the
  claim: it is what a unit proves to show which licence it holds, and what a
  secure package checks before it will install. The key is also a master key over
  the access passwords, so a package proving it can re-provision a unit whose
  customer has locked it — a real elevation, said plainly because it is one. The
  record lives in the device's own flash pages, survives a Send, a Clear and a
  firmware update, and neither secret is ever read back, by this application or
  any command. This replaces **Fleet Identity**, which was compiled into the
  firmware and could only change with a rebuild and a reflash — unforgeable, and
  useless for anything issued after manufacture.
- **Online → Get Device Info…** — the manufacturing record burned into the
  STM32's one-time-programmable area: manufacturer, product, hardware version,
  serial number and date, with the chip's 96-bit MCU ID shown beside them. It is the one thing on the device that cannot change,
  which is why there is deliberately **no write command** to go with the read —
  burning it is a manufacturing step. An unburned part reads as Unknown
  throughout, and so does a read that faults, rather than resetting the unit.
- **Online → Send Secure Configuration…** — installs a `.ct3s` on the connected
  device **without ever opening it**. Send Configuration sends the document on
  screen and leaves it in the app afterwards, so handing that to a dealer turns
  "install this update" into "and here is the CAN protocol, have a browse". This
  one relays the package's sealed install stream frame by frame and the
  **device decrypts it** (firmware 1.0.8) — nothing about the package is decoded
  in the Manager at all, and your own open document is untouched. The package's
  policy is enforced **before the device is touched**: the licence fields it
  names must match, its Firmware Key must be *proved* by the unit against a
  proof the package carries in place of the key, and an unlicensed device takes
  no package at all.
  A refusal names the field and both values. There is no override for a failing
  rule — one that can be clicked past is a warning wearing a costume, and an
  installer has no way to tell which is which.
- **File → Check Channels** — full validation report on the current in-memory
  configuration (no save required — the header states exactly what was checked
  and when); the firmware validates almost nothing, so the GUI enforces the
  rules (see `FIRMWARE-NOTES.md`). Also lists **unused channels** (orphans left
  after removing messages) and offers **Remove Unused Channels** cleanup.
- **File → Config Summary…** — Channel Summary Report: summary
  info, comments, bus setup, used channels, channels by function (per-message
  Generates/From and Uses/For tables with the DBC extraction detail, compound
  Id[n] groups, calculations), incomplete channels, unused channels — with
  Print, Save PDF, and Save Text.
- **File → Secure Configuration Builder…** — packages a `.ct3` as a `.ct3s`
  the Manager cannot read: the configuration is mapped at build time and every
  install frame is sealed under keys derived from the Firmware Key, which never
  travels in the file. By default the package is install-only; tick the option
  to include an editable copy, and it opens only with the package password. A
  plain `.ct3` is binary too, but confers no concealment. The
  package also carries the rules for its own installation: optional matches on
  the licence's Manufacturer, Model and Version, optional matches on the unit's
  own MCU ID and HW Serial, a **Firmware Key the device
  must prove** — mandatory, so an unlicensed unit takes nothing — the access
  passwords the install sets as it lands, and the configuration version it
  stamps on the unit. See `DESIGN.md` for the container format and an honest
  account of what it does and does not defeat.
- **Gateway functions (1.3.0, a CAN Triple 2.0 on firmware 2.1.0)** — transmit
  messages sent **On Change** (with a heartbeat), **On Event**, **On Receipt**
  (a received frame rewritten and sent on at once) or **On Request** (an ECU's
  answer to a diagnostic request); **alive counters**; receive messages that
  take a range of identifiers through a **mask** (J1939 from any source);
  checksums of **CRC-16, Sum and XOR** kinds, with AUTOSAR E2E Data IDs;
  **vehicle sleep**; **OBD-II…** answers for a scan tool; live values in **UDS
  requests**; five maths operations with a memory (rate, slew, hold, peak,
  trough); an **event log** kept on the unit (Online → Event Log…); **PID
  controllers** (Calculations → PID Controllers…), closed loops the unit runs
  itself with anti-windup, a smoothed derivative, feed-forward, a bumpless
  enable and gains from channels; **table()** in device scripts; and the
  **Device Script Running** channel. On every unit: any transmit period,
  **Export DBC…**, a **Live Plot** in Monitor Channels, **Invert…** in Tables,
  and bitwise operators and functions in device scripts. Help → Contents,
  "Gateway Functions", covers them.

## Build

**The firmware sources are not needed to build this.** The application embeds
the device's own image validator and script VM — that is what makes the
configurator run the *device's* code rather than a re-implementation — and the
five C files behind them are the `ct_device_core` library, which the published
repository carries **prebuilt** as `firmware/lib/libct_device_core.a`. That is
what lets those implementations stay closed while a public clone still builds
as-is; in the private tree the same target builds from source instead. Either
way CMake finds the firmware tree in one of two places:

- `../firmware` — the layout of the published repository
  ([CAN-Triple-Device-Manager](https://github.com/mitchdetailed/CAN-Triple-Device-Manager)),
  where `gui/` and `firmware/` sit side by side. **A full clone builds with no
  extra step.**
- `./firmware` — a junction/symlink or checkout inside `gui/`, for split
  working copies (`mklink /J firmware ..\firmware`).

With Qt 6.7.2 (MinGW 64-bit), CMake ≥ 3.21, Ninja, from `gui/`:

```powershell
cmake -S . -B build -G Ninja -DCMAKE_PREFIX_PATH=C:/Qt/6.7.2/mingw_64 `
      -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++ -DCMAKE_C_COMPILER=gcc
cmake --build build
build\test_roundtrip.exe       # protocol/mapper self-tests
build\CANTripleDeviceManager.exe
```

(CMake stops with a clear message, not a cryptic "cannot find source file", if
the firmware tree is missing from both places.)

Distribution comes off the same build tree:

```powershell
cmake --build build --target deploy      # deploy/ — standalone payload: windeployqt,
                                         # MinGW runtime DLLs, help files, licences
cmake --build build --target package     # zips deploy/ into CANTripleDeviceManager-windows-x64.zip
cmake --build build --target installer   # dist/CANTripleDeviceManager-<version>-Setup.exe
                                         # (needs Inno Setup 6; ISCC found automatically)
```

> Two of the test executables — `test_firmware_link` and `test_preserve` —
> compile the firmware's engine, serial and flash sources directly rather than
> linking the library, so CMake builds them only where those sources exist,
> which is the private tree. A public checkout says so on the configure line and
> skips them. Everything else — the application, its tools and every other test
> — builds from what the repository carries.

Firmware: closed source, and not built from this repository. It travels as the
binaries in [`firmware/`](../firmware/README.md) — the `.ctf` the installer
carries and flashes, the bootloader, and the prebuilt device-core library the
application links.

## Documents

- `DESIGN.md` — UI inventory, protocol spec, UI→firmware mapping rules.
- `FIRMWARE-NOTES.md` — firmware findings the GUI works around (flash sizing,
  unimplemented commands, Motorola extraction, UART burst limits…), with
  suggested fixes.
- Configurations are saved as **`*.ct3`** — a short readable header giving the
  format, schema and writing version, then an encrypted binary body — or as
  **`*.ct3s`** (File → Secure Configuration Builder…) when the CAN protocol
  inside them is not for the reader to see — sealed for the device to decrypt,
  optionally with an editable copy under a package password, plus the policy
  deciding which devices may install it.
  Save As offers a third format, **`*.json`** — named in the dropdown as
  readable and not encrypted — for diffing in version control or handing to
  another tool; it is never a default, and a Save on a `.ct3` or `.ct3s` never
  turns into one. Open… picks the reader from the file's contents, not its
  extension. The device reloads its saved config from flash at every power-up;
  the PC file remains the editable master.

## Licence

MIT — the full text is [COPYING](COPYING), beside this file. The device
firmware and bootloader are NOT open source: the app links their desktop-side
portion (the image validator and script VM) as the `ct_device_core` library —
built from source in the private tree, prebuilt in the public one — and those
objects are © Minton Performance, all rights reserved. The shipped binaries
bundle Qt 6 and the MinGW runtime, so the third-party paperwork lives under
[`installer/`](installer/): `THIRD-PARTY-NOTICES.txt` (what is bundled, under
which licence, and where its sources are), `LICENSE.LGPLv3.txt`,
`LICENSE.GPLv3.txt` and `GCC-RUNTIME-EXCEPTION.txt`. The `deploy` target stages all of it into the
payload, so the zip and the installer cannot ship without it.
