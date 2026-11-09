# CAN Triple Device Manager — Design

A Qt 6 (C++/Widgets) desktop application for configuring the CAN Triple gateway
(STM32G473CBT6, 3× CAN) over the ST-Link virtual COM port, with a classic
dash-manager layout and navigation.

## 1. Serial link (as implemented by the firmware in `../src`)

- UART: **USART1**, PB6/PB7, **7,372,800 baud**, 8N1, no flow control
  (ST-Link **V3** VCP required at that rate). Port + baud are user selectable.
- Framing: standard **COBS**, one `0x00` delimiter **after** each frame.
  The GUI also sends a leading `0x00` for resync (firmware ignores empty frames).
- Raw packet (pre-COBS), all little-endian **except the CRC**:
  `[0x55][cmd][len u16 LE][payload…][crc16 hi][crc16 lo]`
  CRC16-CCITT-FALSE (poly 0x1021, init 0xFFFF) over header+payload, appended big-endian.
- **Host→device frames must stay ≤512 wire bytes** (`MAX_TX_WIRE_BYTES`),
  payload ≤**496** (`MAX_TX_PAYLOAD`). The worst-case frame is
  4 header + 496 payload + 2 CRC = 502 raw, +1 COBS code byte per 254 bytes
  and 2 delimiters = **506**, six under the cap; a `static_assert` in
  `wire_structs.h` re-derives that rather than trusting the arithmetic here.
  These numbers used to be 127 and 112, and only because of a v1 RX-DMA fault —
  a half-transfer re-arm bug at 128 B and a permanent lockup at exactly 256 B.
  That fault has been fixed since the DMA went circular (FIRMWARE-NOTES #5);
  the cap now answers to the device's 1 KB `rxBuffer`, which is what a frame
  larger than the buffer would be lapped by. The two moved together, and must
  keep moving together. One command in flight (stop-and-wait), timeout
  250 ms (**4000 ms** for flash ops — sized on CLEAR_CONFIG, which erases the
  whole configuration region before it ACKs and measures about 1.43 s), 5 retries,
  after which the command fails and the queue moves on immediately. There is no
  quiet period: the firmware auto-recovers UART faults on its own 1 Hz tick,
  which the host does not wait for.
- Responses: `0x80` ACK (payload = 3 bytes `[ERR_OK, req_crc_hi, req_crc_lo]`),
  `0x81` NACK (payload = `[error, req_crc_hi, req_crc_lo]`, does **not** echo the
  command), data responses **echo the request cmd**; the two trailing bytes echo
  the CRC16 of the request being answered, big-endian, which is what lets a host
  tell an answer to THIS command from a late answer to the last one; range reads echo `start,count`, which the GUI checks to
  reject stale duplicates from retries. Streams `0x82` (monitor, payload sized to
  the frame it carries) and `0x83` (value stream) are always on and are **framed
  like every other reply** — `serial_proto_send_frame()` sends all three — so the
  GUI's framed stream demux is live rather than waiting on the firmware.
- ASCII debug text is framed too, as `CMD_LOG` `0x90`, so nothing on this UART is
  unframed any more. Any inter-delimiter chunk failing COBS/CRC/0x55 checks is
  still silently discarded, which is what makes the link tolerate line noise.
- Write chunk sizes at the 496-byte cap: messages **15**/frame
  (4 + 15×32 = 484), signals 7 (4 + 7×64 = 452), math 20, conditions **7**
  (4 + 7×62 = 438), timers **15**, relays 16, 8x8 definitions 6
  (4 + 6×73 = 442), 8x8 grid rows 15 (4 + 15×32 = 484). Read chunk sizes are
  bounded by the **unchanged** 2030-byte device→host cap: messages ≤**50**
  (4 + 50×32 = 1604 — the cap allows 63, but 50 divides MAX_MESSAGES exactly ten
  ways), signals ≤**31** (4 + 31×64 = 1988; 32 would be 2052), math ≤84,
  cond ≤**32** (4 + 32×62 = 1988; 33 would be 2050), timers ≤50, 8x8 defs ≤8,
  8x8 rows ≤32 per request.
  Every one of these was recomputed from its record size when the cap rose —
  scaling the old numbers would have been wrong for signals in particular,
  whose record grew 48 → 64 at the same time. (`wire_structs.h` WRITE_CHUNK_* /
  READ_CHUNK_* are the authority if these drift, and `test_firmware_link`
  asserts each write chunk is not merely legal but **maximal**: a chunk one
  record short of the cap is a Send that takes more round trips than the wire
  requires, and nothing else would ever report it.)
- Table capacities, mirrored in `wire_structs.h` from the firmware's own
  header and asserted equal against it in the full tree: messages **500** (see the 9-bit
  ceiling in §3), signals **1000**, math 100, conditions **200**, counters 50,
  timers **50**, constants 100, relays 32, 2x16 tables 8, 8x8 tables **8**
  (and therefore 64 grid-row records — table `t` owns rows `t*8 .. t*8+7`),
  integrators 8, transmit-CRC8 rules 20 (100 on a CAN Triple 2.0, which says so
  in its capacity report), and 384 script chunks of 64 B. The GUI
  enforces each of these before a Send, so a configuration that would not fit is
  refused at the desk rather than part-written to a device. Since firmware
  1.0.10 the device also **reports** them — `CMD_GET_CAPACITY` (0x50), and the
  same bytes in every `.ctf` behind `FW_CAPS_MAGIC` — see "The capacity
  report"; nothing sizes itself from the report yet.
- **A capacity is bounded by the device's storage, and the shared channel
  pool.** The second is the one that binds more often and is visible from here:
  a condition, a counter, a timer, a constant, an integrator and a lookup table
  each own an output slot out of the 1000 signals, so the calculation tables and
  the message tables compete for the same pool. What the firmware spends in
  flash to hold them is the firmware's business and is not published.

Commands (`wire_structs.h` carries the host's copy): GET_STATUS 0x01, WRITE/READ
MSG 0x02/0x03, SIG 0x04/0x05, MATH 0x06/0x07, COND 0x08/0x09,
SAVE_TO_FLASH 0x0A (payload **optional**: two bytes carrying the configuration's
version number — see "The install policy", and READ_CONFIG_VERSION 0x4B reads it
back), CLEAR_CONFIG 0x0C,
CONTROL_CAN 0x0D, INJECT_CAN_FRAME 0x0E (71 B payload),
STREAM_VALUES 0x0F, WRITE/READ COUNTER 0x10/0x11, TIMER 0x12/0x13,
CONST 0x14/0x15 (v6), WRITE/READ CONFIG_NAME 0x16/0x17, RESET_DEVICE 0x18
(v7), WRITE/READ RELAY 0x19/0x1A (v11),
WRITE/READ TABLE2X16_DEF 0x1F/0x20 + TABLE2X16_OUT 0x21/0x22 (v13),
WRITE/READ INTEG 0x23/0x24 (v16), GET_DEVICE_ID 0x29 + WRITE_CONFIG_BINDING
0x2A (v18), the access / fleet block: READ/WRITE_ACCESS_KEYS
0x2B/0x2C, ACCESS_CHALLENGE 0x2D, ACCESS_RESPONSE 0x2E,
and **READ_CAN_SETUP 0x30** (see "Reading the bus setup
back"), WRITE/READ DEVICE_CHANNELS 0x32/0x33, and the 8x8 lookup table's four:
WRITE/READ TABLE8X8_DEF **0x34/0x35** + TABLE8X8_ROW **0x36/0x37**, the
firmware update block FW_UPDATE_BEGIN/DATA/END/STATUS/ABORT **0x38-0x3C**, the
device script's WRITE/READ SCRIPT **0x3D/0x3E** + SCRIPT_STATUS **0x3F**,
WRITE/READ CRC8 **0x41/0x42**, WRITE/READ MSG_PASSWORDS **0x43/0x44** (the
configuration's four Message Passwords, which unlike the access keys are read
back on purpose), GET_DEVICE_INFO **0x45** (88 raw OTP bytes), the licence block
READ/WRITE_LICENSE **0x46/0x47** + LICENSE_CHALLENGE **0x48** +
LICENSE_RESPONSE **0x49** + LICENSE_KEY_PROVE **0x4A**, READ_CONFIG_VERSION
**0x4B**, the sealed install tunnel SEAL_BEGIN/FRAME/END **0x4C-0x4E**,
GET_PROTECTION **0x4F** (see "Readout protection") and GET_CAPACITY **0x50**
(see "The capacity report"); on the CAN Triple 2.0 line, FW_CONFIRM **0x57**
(see "Updating a CAN Triple 2.0"). Replies are ACK **0x80**, NACK **0x81**,
MONITOR_STREAM **0x82**, VALUE_STREAM **0x83** and LOG **0x90**.

**0x0B is retired**: it was LOAD_FROM_FLASH, which reloaded a stored BACKUP
image over the live tables, and the flash-resident single-copy store removed the
backup copy it read from. The boot path still loads the store; no wire command
re-runs it. **0x40 is retired** too — it was the per-message access response,
and it must keep answering ERR_INVALID_CMD rather than ERR_LOCKED, because a
shipped 2.2.x Manager sends it before every Send and reads ERR_INVALID_CMD as
"this message has no key" and walks past. **0x2F and 0x31 are retired ground**: they were READ_FLEET_ID and
FLEET_ID_PROVE, and the fleet identity they served was replaced by the writable
firmware licence (0x46-0x4A, "The firmware licence" below). The licence DOES
have a write, and the identity that genuinely cannot change moved into OTP
instead (`CMD_GET_DEVICE_INFO`, 0x45) — nothing is compiled in any more. Neither
id is reused. `0x30` — briefly WRITE_UPDATE_ID, during the revision where the
identity was runtime state — went back into the pool and was handed to
READ_CAN_SETUP. That reuse is safe in a way the retirements below are
not: this is protocol v1 and nothing is deployed, so no host anywhere holds an
older meaning for it. A command gated behind an access password the
session has not proved NACKs **ERR_LOCKED 0x07**; which password is implied by
what was asked — a read trips Get; a write, a clear and a commit trip Send — so
the host can name the right one in its prompt without the device having to say
which key it tripped over. On the configuration path there are two: Protected
Comms gates no read, no write, no clear and no commit, so a host that prompts for
it on an ERR_LOCKED from one of those is asking for the wrong password. It gates
exactly one command, its own: `CMD_WRITE_ACCESS_KEYS` calls
`accessBlocked(request.function)` on the key being *written* — the one call site
in the firmware that takes a host-supplied function rather than a literal Send or
Get — so changing or clearing an already-set Protected Comms password that this
session has not proved NACKs ERR_LOCKED, and there Protected Comms is precisely
the right prompt.
**0x1B/0x1C are retired** — they were the v12 2x8 table, and because the v13
definition record is also 70 bytes, reusing them would let a v12 host's record
pass the length check and be misread; a version mismatch now fails cleanly on
ERR_INVALID_CMD. **0x25-0x28 are retired too** — they were the v18 single
configuration password (READ/WRITE_CONFIG_LOCK, LOCK_CHALLENGE, LOCK_RESPONSE),
replaced by the per-function access keys, and are likewise not reused: a v18 host
would otherwise get a plausible-looking answer from a device that no longer means
the same thing by it, and would conclude the device is unprotected.
**0x1D/0x1E are retired as well** — the v12 4x4 lookup table, replaced by the
8x8 at fresh ids rather than in place. Its 105-byte record would probably have
failed the length check against the 8x8's 73-byte definition, but "probably" is
not the standard a replaced table gets, and the two failures do not read the
same to whoever is holding the cable: ERR_INVALID_CMD says the device does not
have this feature, a length NACK says the record is malformed.
Compound (multiplexed) messages are v8
(per-signal mux selector); a per-bus termination-resistor byte in
`ControlCanPayload` is v9; compound transmit (Batch/Sequential via
MSGFLAG_TX_SEQUENTIAL) is v10; the message-relay table is v11; the lookup
tables are v12, the 1-axis one widened to 2x16 in v13 and the 2-axis one
replaced by the 8x8; the three per-function access keys and the firmware
licence block came after those, and the capacity expansion (message, signal and timer
tables widened, the label back to 32 bytes, the payload cap raised, the 8x8
replacing the 4x4) is the most recent.
Known firmware gaps are collected in `FIRMWARE-NOTES.md`.

**The version numbers were reset.** `PROTOCOL_VERSION` and `FLASH_STORE_VERSION`
were both set to **1**, and the dead `PROTOCOL_VERSION_V2`…`_V17` ladder is
deleted — it was never compared against anything, so it recorded a release
history no customer ever saw. Nothing has shipped; a version whose only two
readers are halves of one repository that are always rebuilt together is a
liability, not a compatibility guarantee. v1 is the first protocol anyone
outside this repo will meet. The
`v6`/`v8`/`v13`… tags above and throughout this document therefore read as
**development milestones** — the order features arrived in — and no longer as a
number that crosses the wire. The practical consequence is the same one every
`FLASH_STORE_VERSION` bump has had: any image stored by an earlier build is
rejected rather than misread, so the first boot after flashing comes up on
bring-up defaults and the configuration has to be sent again.

The two numbers have not stayed together since, and that asymmetry is the
point. `PROTOCOL_VERSION` is **still 1** — the length check
(`4 + count*item_size`) is what makes a version mismatch fail cleanly, so the
wire number buys nothing a record size does not. A stored *layout*, on the
other hand, really does move, and the store version is **18**. What changed at
each bump is the firmware's business; what matters to a host is that an image
written by a build with a different store version is REJECTED rather than
misread. The GUI's `EXPECTED_STORE_VERSION` is that number, and Send
Configuration checks it against the unit **before it writes anything**, so a
mismatch is named up front rather than discovered as a part-written device.

**The `.ct3` FILE schema was deliberately NOT reset with it.**
`kConfigSchemaVersion` keeps counting — it is **21** (17 let a transmit section
name the User Condition that triggers it, 18 made a User Condition Momentary or
Set/Reset, 19 added `clampToRange`, 20 gave a timer's Start and Stop full
comparison rows, 21 gave an integrator a rollover flag) — and files written at
2 through 20 are on people's disks right
now. Each bump is additive, and the bump is
mandatory for the familiar reason: `"cyclic": false` has been a legal, inert
value in every file since the beginning, so an older Manager reads a Triggered
section as a perfectly ordinary message, finds nothing missing, and sends one
that transmits **continuously** — traffic on a customer's bus nobody asked
for, out of a file that looked like it loaded cleanly. Refusing the file names
the real remedy instead. What each bump was for lives beside the constant in
`configuration.cpp`; the one the migration below is about is **12**, the schema
in which the two-axis lookup table became an 8x8 (the `tables4x4` key became
`tables8x8`). Those keep
loading: a schema-11 `tables4x4` entry is read and placed in the top-left of an
8x8, counts and cells intact, because a 4x4 row always carried variable-length
site lists and an `outputs` grid strided by its own X width, never a fixed 4.
A saved 4x4 already *is* an 8x8 whose sites stop early. `readWrapper()` refuses a file whose `fileVersion` is
ahead of what this build knows, which is the guard against a document saved by a
newer app; renumbering the schema to 1 would make every one of those existing
files look like it came from the future and be refused. A file format's version
answers to the files in the world. A wire version answers to the two programs at
either end of a cable, and here those are always built and shipped together. The
mismatch between the two numbers is the point rather than an oversight.

## 2. UI inventory (mirrors Dash Manager; field lists verified on-screen)

- **Main window** — menu bar `File · Connections · Calculations · Online ·
  Tools · Help`, six menus and no toolbar; a central area with two faces on a
  stack: a **start page**, shown from launch until there is a document — the
  "CAN Triple / DEVICE MANAGER" title over four command links (New
  Configuration, Open Configuration…, Connect to Device…, Get Configuration
  from Device) and the recent-files list — and, once there is one, the same
  title over a grey hint naming Communications, Send Configuration (F5) and
  Monitor Channels (F3); status bar with the document name ("No configuration
  open" until then), a protected-messages lock indicator (hidden unless the
  document carries a comms password) and the link state.
  Nothing is open at launch — the program no longer starts on an untitled,
  editable document. Every command that reads or edits the document (Save, Save
  As, Check Channels, Config Summary, Target Firmware, Communications, all of
  Calculations, Send Configuration, Channel Editor, Lua Console) is disabled
  until the first New, Open or Get succeeds
  (`MainWindow::updateDocumentState`), with a menu tooltip saying so. Monitor
  Channels stays live although it lists the document's channels — greyed, it
  read as broken to someone who had just connected — and with no document it
  offers to Get the unit's configuration, opening once that Get finishes
  (`m_monitorAfterGet`, resolved in runGetTransfer's finished handler). The
  device-only commands (Connect, Send Secure Configuration, CAN Viewer, Device
  Status, Get Device Info, Update Firmware, passwords, licensing) and the Secure
  Configuration Builder, which reads its source from a file, stay live, so a
  dealer installing packages never needs a document — which is also why the
  start page is a page and not a dialog (offline-first document model; explicit
  Send/Get to move it to/from the device). Every window remembers its last size
  (`src/ui/window_memory.h`, header-only; `windows/<name>/size` in
  `{app}\Settings\windows.ini` — machine-wide, a fourth installer-granted
  folder, emptied on uninstall; the registry only where that folder is not
  writable —
  saved on hide or close, bounded to the screen on restore) and the main window
  its whole geometry (`windows/main/geometry`, QWidget save/restoreGeometry,
  the first-run centring kept as the fallback); switched on by main() only, so
  the tests and the --screenshots helper never write it.
- **Themes** — Tools → Options… (`src/ui/theme.h`/`.cpp`): Windows Default, the
  program as it always looked (the native style and the platform's palette,
  light or dark as Windows is set), and four of its own: Light, Dark, Midnight
  Blue and Carbon Red, each Qt's Fusion style under a full palette (every role,
  in all three colour groups, disabled text set back), so they look the same on
  every Windows version and whatever the desktop is set to. `applyTheme` sets
  the style, then the palette (a style change resets the palette), and applies
  at once to open windows; Windows Default goes back to the style noted before
  the first change and to an empty palette, which leaves the platform's. The
  choice is kept per Windows account (`appearance/theme` in QSettings, like the
  recent files) and applied in main() before the first window; `--theme <name>`
  draws one run in a theme without keeping it (the --screenshots helper stays
  on Windows Default unless one is named). Colours that carry a meaning are not
  in any palette, so the dialogs ask theme.h for them with the palette they are
  drawn in: `errorColor`, `warningColor`, `okColor`, `mutedColor`, `okFill`,
  and `themedHtml`, which swaps the #c0392b/#b9770e the dialogs' rich text has
  always spelled its errors and warnings in. Those are inline, so no test
  program built from a dialog needs theme.cpp. The CAN Viewer and the Lua
  console, which can be open while the theme changes, redo what they colour
  themselves on `QEvent::PaletteChange`. The help follows the theme
  (`src/ui/help_style.h`): every page links one stylesheet, help.css, and the
  help browser serves it through `themedHelpStyleSheet` — as shipped on a light
  palette, and on a dark one (the three dark themes, and Windows Default on a
  dark desktop) with each of its twelve colours swapped in one pass for the
  palette's: page and text from Base and Text, code, rules and table headers
  blended between them, notes and warnings tinted blue and amber into the page,
  and the link colour lifted until it reads at 4.5:1 (`readableOn`; Windows'
  own dark palette gives links #0063b1 on #2d2d2d, 2.2:1). An open page is
  reloaded on `PaletteChange`, where the reader was. The pages' links now carry
  `type="text/css"`: QTextBrowser imports a linked stylesheet only with it, so
  until 2026-09-28 the manual showed without help.css at all.
  `test_help_theme` holds the served stylesheet (as shipped when light; every
  colour mapped, readable and nothing else changed when dark; every page's link
  typed) and drives the real help window through the themes.
  `test_theme` holds every text colour of every theme to WCAG's
  4.5:1 on each surface it is drawn on (7:1 for body text), the meaning colours
  on every theme and on a plain light and dark desktop, and the switch, the way
  back and the kept choice.
## Set Access Passwords

**Online → Set Access Passwords…** (`src/model/access_keys.*`,
`src/ui/access_passwords_dialog.*`) — four protected functions across **seven
rows**, because Protected Comms has four slots and one unit can accept
configurations sealed under any of them (several vendors on one device). Send and
Get are single-slot. Laid out like the same screen in Dash Manager: a list of
protected functions, a Set… button, and a tick against the ones that carry a
password.

- **Send a Configuration** — the device refuses a Send without it.
- **Get a Configuration** — the device refuses a Get without it.
- **Protected Comms** — the device-confirmed half of a Protect Communication
  marking. On its own it reveals and edits nothing: a marked message is opened by
  its own Message Password, and this is what a connected unit must confirm before
  a configuration containing such messages will be sent to it. It gates no
  configuration traffic — no read, write, clear or commit is refused on it. The
  one command it does gate is its own: changing or clearing a Protected Comms
  password requires the current one proved, exactly as Send and Get do.
- **CAN Viewer** (device firmware 1.0.14) — the raw frame stream and
  `CMD_INJECT_CAN_FRAME`, and nothing else: decoded values and overrides stay
  open. The firmware withholds each monitor frame at the point it would leave
  (`serial_proto_stream_monitor`), so the stream mask need not change. Its key
  is stored apart from the other three, so adding it cost no store-version bump,
  which would have cost every unit its configuration and its passwords: a unit
  updated from 1.0.13 keeps both and reads as having no CAN Viewer password. Its
  set bit is derived from the key, never stored. READ_ACCESS_KEYS grew a third byte (functions the
  firmware has — the row is greyed on older units) and a fourth (functions open
  to this session), which the CAN Viewer uses to ask only once per power cycle.

They live **in the device**, not in the file, which is why the dialog sits under
Online and needs a connection; what it shows is read back from the unit every
time it opens rather than cached, because the interesting case is a device
someone else configured. They are also independent of each other: holding one
proves nothing about the others, and a session that has earned the right to Send
has not thereby earned the right to Get. Collapsing them would make the weakest
password the only one that mattered.

**One password, two derivations, and the reason there are two.**

- `deriveAccessKey()` → a **4-byte key**, PBKDF2-HMAC-SHA256 over a **fixed
  application salt**. This is what the hardware stores and compares, and what it
  proves by challenge-response. The salt has to be fixed because the same
  password must produce the same key on every unit in a fleet — that is exactly
  what lets one `.ct3s` update a hundred devices. A per-unit salt would make one
  password mean something different on each of them.
- `AccessVerifier` → a **32-byte verifier**, PBKDF2 over a **random per-file
  salt**, stored in a `.ct3`/`.ct3s` so the app can check a typed password
  offline. It deliberately cannot be turned into the 4-byte key, so a
  configuration file lying around does not hand over the thing that opens
  hardware.

A file therefore leaks nothing usable and the device holds the only copy of what
matters. Both derivations run 210 000 rounds. The verifier stores its own count
alongside itself so raising it later does not orphan existing files; the key
derivation cannot store one — the device has neither the room nor the need — so
`kAccessKeyIterations` is fixed for the life of the protocol, which is why it is
a separate constant rather than a shared one. Zero is reserved to mean "no
password", and a derivation that lands on zero is nudged off it: the alternative
is a password that silently reads as no password at all.

**Proving one is challenge-response.** `CMD_ACCESS_CHALLENGE` (0x2D) returns 16
random bytes and the host answers `CMD_ACCESS_RESPONSE` (0x2E) with the function
index plus HMAC-SHA256(the 4 key bytes, challenge). A serial capture is worth
nothing on the next connection, and a wrong guess costs a full round trip.
`CMD_READ_ACCESS_KEYS` (0x2B) answers two bytes: byte 0 a bitmask of *which*
functions are protected, byte 1 (v17) a bitmask of which of the four Protected
Comms slots are in use, so a host that predates the second byte reads byte 0 and
sees what it always saw. The keys themselves are write-only and nothing ever
reads one back off the wire.

**One exception to all of this, and it is deliberate.** A session that proves the
unit's Firmware Key (`CMD_LICENSE_RESPONSE`, 0x49) sets `g_license_key_proved`,
and `accessBlocked()` then answers false for every function — reads included —
until the next successful `SAVE_TO_FLASH`. That is what lets a secure package
re-provision a unit whose customer set passwords nobody present knows. It is the
manufacturer's master key over all three, and it is written down here rather than
left to be discovered.

Setting, changing or clearing one (`CMD_WRITE_ACCESS_KEYS`, 0x2C) requires the
current one to have been proved first, otherwise "set a new password" would be
the way past not knowing the old. The same is true document-side:
`Configuration::setCommsPassword()` refuses while comms are still concealed.
`AccessPasswordsDialog::promptAndProve()` is shared with the Send and Get paths,
so the prompt before a Send is the same one the dialog uses.

**What four bytes buys, and what it does not** — stated plainly, because a lock
trusted further than it reaches is worse than no lock:

- Against password **guessing** it is strong. 210 000 PBKDF2 rounds make each
  candidate cost real time, and the device answers one guess per serial round
  trip.
- Against a **flash dump** it is worth nothing: the key is right there, and the
  attacker never needs the password. The backstop is STM32G4 readout protection,
  a device programming decision rather than a code one.
- The key space is **2³²**. Unreachable online; reachable offline by someone who
  captures a challenge/response pair and is willing to spend the compute. Four
  bytes is what the hardware compares, so this is the floor the design sits on,
  not an oversight in it.

## Message protection — the three tiers

`CommsSection::protection` is **one ordered level**, not a set of flags:

```
CommsProtection::None(0) < ReadOnly(1) < Hidden(2) < Protected(3)
```

It replaced two independent booleans (v19 `protectedComms`, v20 `readOnlyComms`)
that described nested behaviours — eight representable states for four real ones,
with the implication `readOnlyComms = readOnly || protect` maintained by hand in
one dialog and walked around by a dozen other paths into the document. An ordered
level makes that invariant unrepresentable, and every consumer asks a comparison:
`isConcealed(revealed)` is `>= Hidden`, `isEditLocked()` is `!= None`. No call
site tests the level directly, so "which tiers hide things" is decided once.

| | View | Edit | Remove | To tick **or** untick |
|---|---|---|---|---|
| **ReadOnly** | allowed | refused | **allowed** | the section's own `messageKey` |
| **Hidden** | refused | refused | **allowed** | the section's own `messageKey` |
| **Protected** | refused | refused | **allowed** | the section's own `messageKey` **and** `AccessFunction::EditProtectedComms` **proved against a connected device** |

`Configuration::proofsRequiredFor(tier)` is the one statement of that last
column, and both dialogs read it rather than switching on the tier themselves. It
returns `{sectionPassword, deviceProof}`; only `Protected` sets both.

**Every marked tier carries a password of its own, `Protected` included.**
`SectionEditorDialog::accept()` refuses while `protection != None` and the
section has no key — that is the *only* place it is refused, so Cancel still
works from any state. Protected used to be the one marking with no per-section
secret: one document password opened every Protected message in a file.

**Moving a marking costs the current password, in either direction.** Raising was
free until 2.3.1, which meant the tier whose whole promise is "this needs my
password to change" could be walked *up* by anyone holding the file.
`SectionEditorDialog::authoriseTierChange()` is the single path for both
directions, and a move across the `Protected` boundary — on or off — takes the
device round trip as well. The key belongs to the marking rather than to the
message, so it does not carry onto a new one: `sectionPasswordSatisfied()` ties
the stored key to `m_openedTier` and demands a fresh password anywhere else.

**A grant stands for the whole of a tier's challenge.** `grantSectionAccess()` is
called once, after the last proof, by both `SectionEditorDialog` (via
`protectionUnlocked()`) and `CommunicationsDialog::unlockConcealedSection()`.
Recording it between Protected's two halves would hand out the device half for
free — for that section, everywhere in the app, for the rest of the session.

**A grant names a section, not a string the viewer picked.** It records the *bus
index*, the lower-cased *name*, and the `messageKey` it was proved against. The
bus, because a bare name was matched across every bus and a name is a value the
person being kept out chooses: a section added on another bus under that name,
unlocked with a password of their own, opened the real one. The key, because a
grant must not outlive the secret it stood for — replacing a section's password
retires every grant proved against the old one automatically, which is the belt
under the chokepoint's refusal below. `sectionAccessGranted(bus, section)` is the
exact question, and the dialogs ask it; the two predicates below are handed
section *values* with no bus (a live view's copy, an incoming candidate) and so
match on name **and** key, the half an impostor cannot reproduce.

**A grant does not outlive the editor while the marking still conceals.** Closing
the section editor — OK or Cancel — on a section that is still `>= Hidden`
re-conceals it in Communications Setup immediately. The revoke itself
(`Configuration::revokeSectionAccess()`) is QUEUED in
`CommunicationsDialog::m_pendingRevoke` and flushed *after* the
`applyBusSections()` loop, because the grant is also what authorises a lowering:
revoking first refuses the very edit that was just authorised, and
`Protected → Hidden` is exactly that shape — lowered, and still concealing.
`CommunicationsDialog::sectionRevealed()` is the single place that lays the
pending set over `Configuration::isSectionRevealed()` for display.

- **Withheld** means the CAN ID, length, alignment, timing and every row's start
  bit / bit length / DBC type / factor / offset, in the sections list, the
  section editor, the Config Summary and Check Channels. A concealed message's
  validation findings collapse into one entry keeping the **severity** (an Error
  still blocks Send) and dropping the detail. Channel *names* stay visible at
  every tier: the point is to protect the protocol, not the outputs.
- **The edit lock is not lifted by revealing**, deliberately. The password buys
  viewing and the right to untick; unticking is what allows editing.
  `isEditLocked()` takes no `revealed` argument so that "revealed, therefore
  editable" cannot be written.
- **The channels of a locked message are locked with it**
  (`Configuration::isChannelEditLocked()`) — data type, base resolution, decimal
  places, range, units. Not cosmetic: change a resolution and the message
  silently decodes to different numbers with nothing on screen to say why.
- `isChannelProtected()` **split in two** because ReadOnly is visible AND locked:
  `isChannelConcealed()` withholds a VALUE, `isChannelEditLocked()` disables a
  CONTROL. Driving a control from the first would leave a ReadOnly message's
  channels editable.

**Authorisation is per section, and the tier picks the password.**
`Configuration::isSectionRevealed()` (viewing) and `Configuration::maySectionLower()`
(unticking) are the two predicates, and both switch on the tier: `None`/`ReadOnly`
are always viewable, `Hidden` takes the section's own `messageKey`, `Protected`
takes a grant — which by `proofsRequiredFor()` means that `messageKey` *and* a
device-confirmed Edit Protected Comms. Unticking `ReadOnly` takes its `messageKey`
too. Both predicates share `protectedSectionProved()` so they cannot answer that
tier differently.

`commsRevealed()` is **not consulted by either predicate any more, at any tier.**
It used to survive as `Protected`'s *keyless* arm, justified as an upgrade path
for the pre-2.3.1 messages that carry no `messageKey`. That arm was the third
face of the 2.3.2 bug: `commsRevealed()` is true for every document with no Edit
Protected Comms verifier, and a Get into a fresh window produces exactly that
document, so the arm published every retrieved `Protected` message to anyone.

**Both predicates fail closed on a keyless marking.** A marked section with no
`messageKey` is concealed from everybody and lowerable by nobody, at all three
tiers, because no password for it exists to be produced. `grantSectionAccess()`
refuses to record a grant against `kNoAccessKey` for the same reason — every
keyless section shares that value, so such a grant would be decided by the
section's NAME alone. What a section in that state can still do: be removed (free
at every tier), be reordered and sent, have its channels used elsewhere, and be
given a FIRST password — which is free, and is what makes it lowerable
afterwards.

There is deliberately **no** document-wide `mayLowerProtection()`. It used to
exist and it was `commsRevealed()`, which is true for every document that carries
no Edit Protected Comms verifier — i.e. every document that uses per-section
passwords instead. So the chokepoint performed no check on exactly those
documents, and `commsRevealed()` passed as `revealed` at each suppression site
un-concealed every Hidden section in them. The Edit Protected Comms password is
**not** a master key over `ReadOnly` and `Hidden`; no code path substitutes it.

**One chokepoint.** `Configuration::applyBusSections()` is the only writer of a
bus's sections, and it refuses **two** changes to a still-present section (matched
by name, case-insensitively) unless `maySectionLower()` says otherwise **for that
section**, asked of the section as it stands in the document rather than of the
proposed replacement: its tier **lowered**, and its `messageKey` **replaced**.
Both hand the message to somebody else, and only the first used to be guarded —
Read Only never conceals, so its editor opened with no challenge and typing into
Message Password made the section yours, with the tier never moving and the
untick rule never firing. Setting a *first* password is free (there was no prior
owner), and removal is free at every tier. Two sections may share a name, so the
"before" side is a **list per name consumed in document order** — a single-slot
map let the unguarded one of a duplicate pair answer for the guarded one. The
guard is *not* on `QCheckBox::toggled`: the whole-bus
commit, the per-section overwrite, DBC import, a Get and the Lua bindings all
reach the document without a checkbox being touched. Anything added later that
can replace sections — an undo stack, a Duplicate command — must route through it.

**A Get does not launder the MARKING — and does not carry the LOCK.**
`mapFromDevice` calls `clearContent()`, not `clear()`, so the access verifiers,
the reveal state and the session's grants survive; and the tier rides the wire in
the top two bits of `CanMessageConfig` and `RelayConfig` flags (`MSGPROT_MASK`),
so a Get→Send round trip cannot turn a Hidden message into an ordinary one. That
is the *token*, and it is all the wire carries: the key field is `reserved[4]`,
so a configuration read off a unit arrives **marked and keyless** — and since
2.3.2 a marked keyless section is **concealed**, not open. Into a fresh document
a Get therefore produces messages nobody can read, which is the product's stated
purpose (the customer installs updates and does not read them) and is what the
reported bug was: they used to come back padlocked *and* legible. What actually
survives a Get is whatever the open document already knew, per the snapshot
below — so a Get in the window the configuration was built in restores every
password and reads normally. Do not read the marking's survival as the
protection's.

**THE NAME NOW TRAVELS (store v18).** `CanMessageConfig` and `RelayConfig` each
carry an 18-byte `label` — 17 characters + NUL — written by `mapToDevice` and
read back by `mapFromDevice`, which is what makes a Get from a unit this host
has never seen come back with the author's names instead of "Receive 0x640"
invented from the id. The device WINS over the snapshot below: a Get reads what
is on the unit. A section the device stored no name for (an older store, or a
message nobody named) still falls through to the snapshot, which is the only
record in that case.

It was bought, not found. The device's storage is fixed, so the room for a name
on every message and relay came out of another table — the script region gave up
a quarter of its chunk count to pay for it. That trade is why `MAX_SCRIPT_CHUNKS`
is the number it is, and it is the shape every such request takes: not "is there
room" but "which table is paying".

A name longer than 17 bytes is clipped on the way out and `mapToDevice` warns,
because a name that survives a Get as a DIFFERENT name than the one on screen,
silently, is worse than either alternative.

`clearContent()` does empty the buses, though, so a Get rebuilds every section
from scratch and the per-section facts the wire does not carry — `messageKey`,
and the **name** for anything stored before v18 — would be lost with it. `mapFromDevice` therefore
snapshots both before `clearContent()` and re-applies them to the matching
rebuilt section; a section the device no longer has simply drops. Two indexes
over one set of snapshots, each record handed out once:

1. the section's identity **on the wire** (bus + CAN ID + direction/kind), tried
   first — names are regenerated by the rebuild, so a name-first pass would
   pair against a name that means nothing;
2. failing that, the **bus and name** the rebuilt section is about to carry. Its
   absence was a bug in its own right: renumbering a message meant its identity
   named nothing the document knew, so its password went silently over the side.
   Scoped to the bus, because a cross-bus name match would let a section someone
   else created donate its key to this one. Without that, every `messageKey` came back `kNoAccessKey`, which
means "no password", which means a Get opened every Hidden section in the document
and permitted every untick. A rebuilt section with no prior name and a concealing
tier gets a neutral name (`Hidden message 1`) rather than `Receive 0x640`, which
would print the withheld CAN ID in the sections list.

**What bounds all of it, said here rather than left to be discovered:**

- **The device enforces nothing.** As of 2.3.0 there is no message gate in the
  firmware at all: no write gate, no `CMD_CLEAR_CONFIG` gate, and opcode `0x40`
  (`CMD_MSG_ACCESS_RESPONSE`) is retired and answers `ERR_INVALID_CMD`. The
  `MSGPROT_*` bits are transported for round-trip fidelity **only**. Any other
  serial tool reads a marked message in full and writes over it freely.
- **Both formats carry the same key material, and neither carries a password.**
  A `.ct3` and a `.ct3s` are written from one `buildBody()`, so a marked section
  travels with its tier and its `messageKey` — the DERIVED four bytes — in
  either. Since format 2 both are sealed, so a text editor no longer defeats the
  tiers. What conceals a marked message is this application's rule, applied to
  both formats alike, not something a `.ct3s` withholds and a `.ct3` gives away.
- **ReadOnly is accident prevention, not security.** The viewer sees every field
  and may remove the section, so remove-and-retype reproduces the message without
  the password. Hidden and Protected differ substantively for the one reason that
  matters: a viewer who cannot see the message cannot retype it, so removal
  destroys rather than reveals.
- **With no password set, NOBODY can view or untick — and you can no longer make
  one.** A section with no `messageKey` is concealed at `Hidden` and `Protected`
  and un-lowerable at all three tiers. This inverts the pre-2.3.2 rule ("anyone
  can view and untick", mirroring the firmware's treatment of keyless records),
  which was the reported bug: the wire carries `reserved[4]` and no key, so every
  section a Get produces is keyless and that rule handed back every message the
  author had marked. There is no seam left to explain: the editor will not let you
  *create or keep* a keyless marking (`accept()` refuses), and one that already
  exists conceals rather than opens.

  The cost is deliberate and bounded. A configuration retrieved from a device
  cannot have its marked messages read in this application, by anyone. The person
  who built it holds the original `.ct3`, which holds the passwords; the retrieved
  section can be removed, reordered and re-sent; and giving it a first password is
  free, after which it behaves like any other guarded section. Because of that,
  the file writers ask `anyKeyedSectionConcealed()` rather than
  `anySectionConcealed()` — a keyless concealed section has no secret to launder,
  and refusing it would have made "back up this unit" impossible.
- **Removal is permitted at every tier**, in the dialog, from Lua and on the
  device. Nothing anywhere refuses it.

## UDS requests

A **UDS Request** section (`SectionDevice::UdsRequest`, schema 25; Mitch,
2026-10-08) makes a CAN Triple 2.0 from firmware 2.0.4 a diagnostic tester:
one request of one ECU over ISO 15765-2, cyclic or triggered, and its response
decoded into channels. On the unit it is three records (`device_mapper.cpp`,
the section loop; the response message stays when no response is awaited —
the ECU's flow control for a multi-frame request arrives on it — and
`UDSFLAG_NO_RESPONSE` marks the record): the request, a transmit message
flagged `MSGTX_UDS_REQUEST`
whose identifier, bus, frame format and timing are the section's transmit
fields; the response, a receive message flagged `MSGRX_UDS_RESPONSE` with the
section's `udsResponseAddress`, whose channels are the section's rows laid out
over the reassembled response (byte 0 the service byte) and whose receive
timeout is the section's; and a `UdsConfig` (the sixteenth table,
`DeviceTable::Uds`, store v23) naming both and carrying the request's bytes
(`udsRequest`, up to 64), the timeouts, padding, the flow control the unit
sends and a status channel. The section's name is the request message's and
stands for the response in a condition's message terms. A Get folds the three
back into one section after the CRC8 restore pass, dropping the response's
section and keeping `msgSection` in step. Response identifiers may be shared
among the UDS requests on a bus (one ECU answers every request on 0x7E8; the
unit's transport tells the responses apart by the request in flight), never
with a receive message, which only the first message with an identifier
matches (validation.cpp, idUsers). A UDS request's rows are receive rows
everywhere the Manager asks (generated channels, timeouts, conditions'
message terms), its timing a transmit message's. The target must say
`CAPACITY_CAN_UDS_REQUESTS` with a table to hold them
(`DeviceCapacity::udsRequests`): validation refuses the section elsewhere, and
the mapper never writes the table to a unit without it.

Each bus's ISO-TP buffer is the largest request or kept response of the bus's
records, counted after the references and before the queues' floors
(`planUdsBytes`, `arenaWithReferences`), as the unit counts it at the SAVE; a
package's policy records it (`udsBytes`) for the verdict. The firmware's
`v2/README.md`, "UDS requests", has the transport.

## Compound identifiers of 32 bits

Mitch, 2026-10-10: a compound message selected by four bytes, "Byte 0 & 0xF0,
byte 1 & 0xFF, byte 2 & 0xFF, byte 3 & 0xFF, for the validation 0xF0FFFFFF".
`CompoundIdentifier::id`/`idMask` hold what the unit compares — the window
from `byteOffset` read low byte first, so the byte at the offset is bits 0..7
— and are written and shown byte by byte, byte 0 first
(`compoundBytesText`, `parseCompoundBytes`, `compoundSelectorBytes` in
comms_types.h): the mask F0 FF FF FF is 0xFFFFFFF0 in the model and in files,
which keep their meaning. Only the display of multi-byte identifiers changed.

What the unit compares (`checkSelectorWidth`, asked by both validation and the
mapper so they cannot disagree):

- **A CAN Triple 2.0 from 2.0.6** (`CAPACITY_CAN_SELECTOR_32`, store v24)
  compares 32 bits both ways. Its signal record ends with the identifier's and
  the mask's upper halves (u16 each), which ours has no room for:
  `DeviceTables::signalMuxHigh` keeps them beside the records, and
  `ConfigTransfer` sends, verifies, reads and fingerprints them as the
  record's last `V2_SIGNAL_HIGH_BYTES` (`Slice::high`). `tablesForUnit` gives
  the tables the unit's selector bits, so the record's form follows the unit.
- **A CAN Triple from 1.0.16** (`CAPACITY_CAN_SELECTOR_32_RX`) compares 32
  bits of a RECEIVED identifier with no store change: the identifier's upper
  half in `tx_source` (which a received signal never reads), the mask's in
  whole hex digits, one bit each in the four bits no 1.x record used
  (`SIG_FLAG_RX_MUXHI_D4..D6`, msg_and_flags 13..15; `SIG_BITS_RX_MUXHI_D7`,
  bits 31; `sigSetRxMuxHigh`, `sigRxMuxMaskHi`). Those are the 2.0's message
  index top bits and `SIG_BITS_RETAIN`, so they are read of a 1.x record only,
  and every reader of "keep this channel" asks only a target that keeps
  channels (`retainsChannels`). Its capacity report became format 2: the
  entries, then the head of the 2.0's extension block up to `can_features`,
  everything else zero ("not stated"). 1.0.15 and 1.0.16 share store v20, so
  `tablesExceeding` refuses a configuration with such identifiers for a unit
  whose report does not say it; validation warns on a target that does not.
  Transmit stays 16 bits on the 1.x (its composer reads `tx_source`).
- Anything else compares 2 bytes, and a wider mask is an error.

Which form a record is in follows the LINE, not the plan: `isCanTriple2()`
(names kept apart, or a plan) says a CAN Triple 2.0, whose 2.0.2 to 2.0.5 take
no 4-byte identifier at all, and only a target that is not one gets the 1.x
encoding. `signalMuxHighOf` reads a channel's upper halves from either form,
and the Get's fold, the fit check and the Builder all read them through it.

**Across the lines.** A document may be sent to the other line's unit when the
unit can run it (unit_target.h). `tablesForUnit` then moves each identifier's
upper halves into the unit's form, reading and clearing the tables' own before
the message index moves (a 1.x mask digit sits where a 2.0 keeps its index's
top bits) and writing the unit's after; a transmitted one never goes into a
1.x record. It also clears the 2.0's "keep this channel" bit for a unit that
keeps no channels: on a 1.0.16 that bit is digit D7 and would gate the channel
on byte 3 of its message (a 2.0 document with kept channels is only warned on
a 1.x, so this was a live path). `tablesExceeding` judges what the unit will
compare in its own form: anything on a 2.0.6, received identifiers in whole
digits on a 1.0.16, nothing wider than 2 bytes anywhere else.

**Sealed packages** carry their records in the form they were built for, so
the policy says which: `signalRecordsHigh` (channel records of 36 bytes, a
2.0.6's) is held to the unit's both ways (`signalFormMismatch`; a 2.0 package
built before 2.0.6 needs rebuilding for a 2.0.6 unit), and
`receivedSelectors32` (1.x records with mask digits) installs only on a unit
whose report says `CAPACITY_CAN_SELECTOR_32_RX` (`receivedSelectors32Missing`).
A 1.0.15 would take such a stream and compare 2 bytes, so the stream also
leads, before its CLEAR, with the 1.0.16 requirement check: `CMD_GET_CAPACITY`
carrying the bits it needs, which 1.0.16 answers ACK (or `ERR_INVALID_CMD`
for a bit it lacks) and 1.0.15 refuses as a length. Whichever Manager relays
the stream, an older unit stops it with nothing changed.

The identifiers table grew **Add** and **Remove** (a received message takes
any number of identifiers, a transmitted one `MAX_TX_MUX_IDS`); the frame map
shades all 32 bits (`identifierBitPositions`); the DBC import takes
multiplexors of up to 32 bits, Motorola ones over several bytes too (each bit
placed at its frame position). `test_roundtrip` (`testCompound32`) holds the
notation, both encodings, the folds, the refusals, twenty identifiers on a
message, the moves across the lines and the kept-channel bit, and the package
verdicts; `test_firmware_link` sends 1.x ones through the real 1.0.16 firmware
and gates frames with its engine digit by digit, asks it the requirement
check, and installs a sealed package that carries one; `test_firmware_v2`
holds the 2.0's record.

## The gateway functions (1.3.0)

Mitch, 2026-11-02, after a review of what a CAN gateway is usually asked for:
"create a fork, up by 0.1.0 and apply all capable functionality to the
gateways". Manager 1.3.0 with CAN Triple 2.0 firmware 2.1.0 (store v26, schema
28); the CAN Triple's firmware is unchanged. Each function is a
`TargetFeature` since "2.1.0" (target_features.h) read from the capacity
report's flags, so the editor greys it, says why, and Check Channels refuses it
on a target that lacks it; a document that uses none writes the file it always
did (each new JSON key only when set). The firmware's `v2/README.md`, "The
gateway functions", has the engine side.

- **Transmit modes, alive counters, identifier masks.** `CommsSection::txMode`
  (Standard, OnChange, OnEvent, OnReceipt, OnRequest), `txGapMs`,
  `txRepeats`, `txHeartbeat`, `txSourceBus`/`txSourceMessage`,
  `txKeepLength`; `counter*`; `rxMasked`/`rxIdMask`/`rxIdChannel`. The mapper
  writes a `MessageOptionConfig` (table 18) for each section that
  `hasMessageOptions()`, sorted by message index, and a Get folds them back.
- **Any transmit period** (both lines): the rate box takes a rate or a
  period; `transmitPeriodMs` is authoritative when set.
- **The checksum rule.** `crcAlgorithm`, `crcWidth`, `crcBitOffset`,
  `crcNegate`, `crcNibbles`, `crcDataIds`, and the Length and DataId elements.
  `Crc8Config` in wire_structs.h is a 46-byte superset; each unit takes its
  slice (a 1.x unit `CRC8_1X_RECORD_BYTES`, a 2.0 before v26 the v22 slices, a
  v26 one the rest too), so a link test sends `CRC8_1X_RECORD_BYTES`, never
  `sizeof`. Likewise `ControlCanPayload` (13 bytes with `idle_ms`) goes at
  `CONTROL_CAN_V1_BYTES` to a unit without `CAPACITY_CAN_BUS_SLEEP`.
- **Vehicle sleep**: `BusConfig::sleepIdleMs`; the device channels Device
  Asleep and Device CAN1..3 Idle Time (extended device ids 48..51).
- **Maths ops 32..36** (Rate of change, Slew limit, Hold, Peak hold, Trough
  hold), gated as `MemoryMaths`.
- **Diagnostic answers** (`TxMode::OnRequest`, `diag*` fields): a plain
  transmit section is the answer; the mapper shares one `MSGRX_DIAG_REQUEST`
  receive message per bus, format and request address among the answers that
  use it, flags the section's own message `MSGTX_DIAG_RESPONSE` (not a
  transmit row), and writes a `UdsConfig` with `UDSFLAG_RESPONDER` whose
  `request[]` is the match bytes then the fixed bytes. A Get skips the request
  messages and folds the records back into their sections. A transmit row ADDS
  its offset, so an OBD answer row carries J1979's offset negated
  (`obd_answers.cpp`, found by the oracle run). Each bus's responder buffer is
  counted after the tester's (`planUdsBytes`).
- **OBD-II…** (Communications; `ui/obd_answers_dialog.*`,
  `model/obd_answers.*`): 22 mode 01 PIDs with their J1979 scaling, the
  supported-PID bitmaps derived from the PIDs answered, 01 01, 03/04/07, 09 00,
  09 02 and 09 0A, as ordinary On Request sections; Check Channels warns when
  the bitmaps drift from what is answered.
- **UDS request channels**: `CommsSection::udsRequestRows`, transmit rows laid
  over the request's bytes; a Get folds the request message's rows into them
  before the response's replace `rows`.
- **The event log** (Online → Event Log…; `device_session::readEventLog` in
  pages of `EVLOG_READ_MAX`, `clearEventLog` behind the Send password,
  `ui/event_log_dialog.*`).
- **DBC export** (Communications → Export DBC…; `model/dbc_export.*`): the
  importer's inverse — Motorola start bits back to the MSB, transmit offsets
  negated back, compound identifiers as one multiplexor, value names, floats,
  cycle times, FD frame formats — leaving out, with a note, what a DBC cannot
  carry or a marking withholds. `test_dbc_export` reads the file back through
  `parseDbc` and the import's conversions.
- **Live plot** (Monitor Channels → Plot…; `ui/live_plot_dialog.*`,
  `model/plot_history.*`): up to eight lanes, each scaled to its window, drawn
  a pixel column at a time (first, lowest, highest, last), CSV out.
- **The script language** (compiler only, so every firmware that runs scripts
  runs it): `& | ~ << >> //` onto the VM's existing AND/OR/XOR, MUL, DIV and
  FLOOR, and functions of the script's own, compiled at each call
  (script_compiler.h, "FUNCTIONS"). `test_script_compiler` checks them against
  real Lua 5.4 (`runInLua`).
- **PID controllers** (Calculations → PID Controllers…; `PidRow`,
  `Configuration::pidRows`, JSON "pidControllers" written only when there are
  some; `ui/pid_controllers_dialog.*`). The mapper writes a `PidConfig` (table
  19, `DeviceTable::Pid`) per active row, a fixed setpoint or gain as
  `SIG_MSG_NONE` beside its constant, and a Get folds them back. Gated as
  `PidControllers` (the target's PID table); the menu item opens while a
  document holds rows for a target without them, so they can be removed.
  `test_pid_controllers` runs the records through the 2.0 engine.
- **table() in device scripts** (bytecode version 3, `ScriptTables`):
  `ScriptSymbols::tables` maps each mapped `TableDef` by its output channel's
  name; `parseTable` emits `SCRIPT_OP_TABLE` with one register per axis; the
  image is version 3 when its CODE holds one (a trial compile does not count).
  The simulator reads the mapping's Defs and chunks (`setTables`) through the
  2.0's `script_table_eval`, so its answer is the unit's. A channel only the
  script writes still needs a reader in the configuration to get a slot.
  `test_script_tables` (the unit's script readings against the tables' own
  bits) and `test_script_sim`.
- **Device Script Running** (extended device id 52), a boolean catalogue row
  published from 2.1.0 like the sleep channels.
- **Invert…** (Tables; `invertTable` in lookup_table.h, `InvertTableDialog` in
  tables_dialog.cpp): a new table reading one the other way round along a chosen
  axis — at the table's own values for a 1-axis table (exact), else evenly
  spaced over a range, each line inverted on its own, held past its ends, and
  refused where a line rises and falls. `test_lookup_tables` `testInvert`.

**The read classification.** Every new read command had to join
`DeviceLink::isReadResponse` and `echoesRequestRange`; Phase C's
`CMD_READ_MSG_OPTIONS` did not (the eighth time a read has been missed), and
`ConfigTransfer::planClassificationFaultForTest` had not caught it because it
built a 1.x plan only. It now fills every table a full 2.0 target has, and
`test_roundtrip` runs it for one. `CMD_READ_PID_CFG` joined both lists in the
edit that added it.

**Tests.** `test_gateway_v2` maps each function and runs the tables through
the 2.0 engine compiled for the host (`v2_plan_oracle.c`,
`v2o_gateway_run`), device-channel lists included; `test_firmware_v2` pins
every new wire value against the firmware's headers; `test_event_log_view`,
`test_message_type_gating`, `test_comms_template` and `test_monitor_channels`
cover the dialogs.

## Options

Tools → Options… (`src/ui/options_dialog.*`; Mitch, 2026-10-09) holds what
belongs to the program rather than to a document: the theme, which was a
submenu of its own, and **Remember last connection** (`connection/rememberLast`
in QSettings, off by default). Off, Online → Connect opens Connection Settings
every time; on, `MainWindow::updateConnectionStatus` keeps each successful
port and baud (`saveConnection`) and `onConnect` tries them first, falling
through to the dialog when the port is gone. Turning the option off forgets the
kept connection. The theme applies as the combo changes (so it can be seen) and
Cancel puts the opening theme back; `themeApplied` lets the main window redraw
its memory figures. `test_options_dialog` covers all of it against an INI file
in a scratch directory.

## The .ct3s container

**File → Secure Configuration Builder…** (`src/model/secure_file.*`,
`src/ui/secure_builder_dialog.*`). The old contrast — legible JSON versus opaque
binary — is gone: since format 2 a plain `.ct3` is itself a 128-byte readable
preamble over the same sealed container (`src/model/config_file.h`), so neither
file shows a CAN ID to Notepad, and both carry the same key material — one
`buildBody()` writes either. What a `.ct3s` adds is the two things a package
handed to somebody else needs. **The Protected Comms key travels with it**: a
`.ct3s` can carry the four-byte Protected Comms key, so the customer's copy
satisfies a device's protected-comms gate without them ever typing the password.
And it carries **the rules for its own installation**. Open… routes on the
file's magic rather than its extension.

**The `.ct3`'s own format number is a different count** from the container's:
it is the `format` line of the preamble (`kConfigFileFormatVersion`), 1 for the
indented JSON of the first releases, 2 for the sealed body, and 3 from Manager
1.2.8 (Mitch, 2026-10-08), where the body is compressed before it is sealed.
What a format-3 `.ct3` seals is `kConfigPackedBodyMagic` ("CT3Z") and then
`qCompress`'s output, and the marker inside the seal, not the preamble, says how
the body is read, so a relabelled preamble changes nothing; a stated length over
64 MB, or a stream that does not inflate to exactly the length it states, is
refused as damaged. Real configurations come out ten to forty times smaller.
Builds before 1.2.8 refuse a format-3 `.ct3` by name ("saved by a newer
version"). Save writes format 3 for any `.ct3`, including a legible one from
the first releases: a document stays JSON only when its file is named `.json`
(`Configuration::loadFromFile`), which is what Save As gives a JSON file.

**Format 3 (Manager 1.2.0) is where the file stopped carrying its own key.**
Formats 1 and 2 had one honest story each: format 1 wrapped the file key under a
password, format 2 dropped that and let the key ride inside the file, obfuscated
— readable by anyone holding this source. Format 3 keeps the carrier and the
scatter exactly as format 2 laid them down and changes what is INSIDE the seal:
the configuration no longer has to be there at all. What a Builder-written
package carries is a **sealed install stream** (`src/model/sealed_stream.h`) —
every command frame of a Send, mapped at build time and encrypted under keys
derived from the Firmware Key with the firmware's own `seal.c` — and a policy
that names a proof of that key rather than the key. The device derives the same
keys from the licence it holds and decrypts each frame itself
(`CMD_SEAL_BEGIN/FRAME/END`, firmware 1.0.8); the Manager relays. The
configuration is optionally present as an **editable copy**, and then only
wrapped under a package password with PBKDF2 (`deriveKeys()` from
`config_lock.h`) — the file key that opens the carrier does not open it.
Install-only is the Builder's default.

So a `.ct3s` now says three different things, and the header flags say which:
`kSecureFlagInstallStream` (it can be relayed), `kSecureFlagRequiresPassword`
(its editable copy wants the package password), `kSecureFlagInstallOnly` (there
is nothing to open). A plain **Save Secure Config…** from the editor writes a
format-3 file with none of them set — openable as before, not installable — and
a format-2 file still opens and installs exactly as it did, through the old
path. What stops a package being *used* where it should not be is still the
install policy below; what stops it being *read* is now the seal, and the two
are offered as the different guarantees they are.

**File layout** — all multi-byte integers LITTLE-ENDIAN.

```
Header, 64 bytes, cleartext:
    0   u8[8]  magic          kSecureMagic
    8   u16    formatVersion  1, 2 or 3 (kSecureFormatV1, kSecureFormatV2,
                              kSecureFormatVersion); v1 is read, never written
   10   u16    flags          v2: must be 0. v3: kSecureFlagRequiresPassword |
                              kSecureFlagInstallStream | kSecureFlagInstallOnly;
                              any other bit refuses the file
   12   u8[16] salt           random; seeds wrapping AND chunk placement
   28   u32    iterations     vestigial: written, never read, now that nothing
                              is derived from a password
   32   u32    carrierLength  bytes of carrier following the header
   36   u32    payloadLength  bytes of sealed payload hidden in the carrier
   40   u8[24] padding        random; ignored on read

Carrier, carrierLength bytes: CSPRNG noise, divided into 16-byte slots,
into which the secret material is SCATTERED rather than laid down in one
run. In order, the material is:
    chunks 0-1  wrapped file key   (32 bytes)
    chunks 2+   sealed payload     (payloadLength bytes, zero-padded to a
                                    multiple of 16 in the final chunk)
```

Both checks are exact on purpose. **Format 1 is read, never written** (1.2.6).
From 1.1.15 it was refused, on the reasoning that a package is rebuilt from its
`.ct3` — which missed that the `.ct3` is itself this container behind a text
preamble, so every configuration Manager 1.1.1–1.1.14 saved (and every
pre-update backup it wrote) stopped opening and was reported as "damaged".
Format 1 is format 2's cryptography exactly — same labels, same wrap, same seal
— except that its plaintext is `[embedded key][body]` with no policy, and flag
bit 0 (the only one it defined) folds `PBKDF2(password, salt, iterations, 32)`
into the wrap mask. A v1 package carries no install policy, so Send Secure
Configuration refuses it by name and it opens as a document; any other flag bit
on a v1 header refuses the file. The fixtures in `testLegacyFormat1Files` were
written by the v1.1.14 writer itself. Undefined flag bits refuse the file because an unused
field that is merely ignored is a field somebody can flip. The three v3 flags
are legal to set, so they are handled the other way: format 3 folds the header's
version and flags into the wrap mask — `HMAC-SHA256(salt, "ct3s/wrap/v3" ||
u16le(version) || u16le(flags))` — so a flipped flag, or a version edited down
to 2, derives a different file key and the tag fails. `peekSecureFile()` reads
the flags to route Open… and word a prompt; it never has to decide whether they
are telling the truth, because a file whose flags were touched does not open.

The sealed payload's **plaintext** starts the same way in both formats: the four
embedded-access-key bytes, a `u16` policy length, that many bytes of policy JSON.
Format 2 follows with the configuration body. Format 3 follows with a *section*:
`u8 hasStream`, then if set `u32 len` and the sealed install stream; then
`u8 bodyKind` and `u32 len` and that many bytes — kind 0 is no body
(install-only), kind 1 the configuration in the clear (a Save Secure Config…),
kind 2 `salt[16] || u32 iterations || sealPayload(body, deriveKeys(password,
salt, iterations))`, the editable copy under the package password. The policy
JSON of a Builder-written package has no `key`: it has `keyProofNonce` and
`keyProofMac` instead, and `passwordUpdates` (names only) in place of the
password keys, which are in the stream. The policy sits inside the seal rather than in
the cleartext header for two reasons, and either alone would settle it: in the
header it would be readable off a disk, so a package would advertise which
devices it was built for; and it would be editable, so the rules a package
carries could be lifted by anyone with a hex editor.

Slot order comes from a Fisher-Yates shuffle of the slot indices driven by the
placement keystream — `HMAC-SHA256(salt, "ct3s/placement/v1" || u32be(ctr))`,
counter from 0, consumed 4 bytes at a time as a big-endian `u32` — so consecutive
chunks land nowhere near each other and unclaimed slots stay indistinguishable
noise. Everything a reader needs to reverse this is derived from `salt`, which is
in the clear: **the scatter buys unreadability, the encryption buys secrecy**, and
neither is asked to do the other's job.

Wrapping, in the same terms:

- `fileKey` — 32 random bytes, generated per save.
- `wrapMask` — format 2: `HMAC-SHA256(salt, "ct3s/wrap/v1")`; format 3:
  `HMAC-SHA256(salt, "ct3s/wrap/v3" || u16le(version) || u16le(flags))`;
  `wrapped = fileKey XOR wrapMask`. The password-derived term went with the
  password mode, so the mask is always reproducible from the cleartext header
  — which is the honest statement of what the wrap is worth: it binds the
  header, it hides nothing.
- `encKey` / `macKey` — `HMAC-SHA256(fileKey, "ct3s/enc/v1" / "ct3s/mac/v1")`,
  fed to `sealPayload()` / `openPayload()` from `config_lock.h`. The `.ct3s` body
  therefore uses exactly the authenticated encryption (HMAC-SHA256 in counter
  mode, encrypt-then-MAC) that the rest of the app already relies on. No PBKDF2
  is involved in sealing or opening a `.ct3s` — nothing here is derived from a
  password any more; Qt6::Network is still linked for `QPasswordDigestor`, which
  the access-key derivation uses.
- `accessKey` — the 4 big-endian key bytes, prepended to the plaintext before
  sealing. This is the Protected Comms key, carried so the app can satisfy a
  **device's** protected-comms gate on the customer's behalf without them ever
  typing the password.

  It began life in a chunk of its own, masked with `HMAC(salt, …)`. That was
  wrong twice over and the reasoning is worth keeping: the salt is cleartext at
  offset 12, so the mask hid nothing from anyone holding the source, and nothing
  authenticated the four bytes, so a single flipped bit produced a file that
  opened perfectly and yielded a silently wrong key — surfacing much later as an
  unexplainable refusal from a device. Folding it into the payload costs nothing,
  because the key only ever needs to be reachable in exactly the cases the
  payload is, and there is now only one such case.

`SecureSaveOptions::noiseRatio` (0.35, clamped to 0..8) sizes the noise as a
fraction of the material chunks, under a floor of `kMinNoiseChunks` (6) — a
fraction of very little is still very little. That much is deterministic; what
makes two saves of the same document differ in LENGTH is the random spread added
on top of the floor, so a file's size says nothing about how much configuration
is in it. A tampered file fails at the payload's HMAC tag; a truncated one is
caught earlier, because every length in the cleartext header is tested against
the buffer actually held before a byte of it is indexed. Either way the file is
rejected whole — nothing is ever half-parsed, and there is no "wrong password"
case left to distinguish. `peekSecureFile()` reads the 64 cleartext bytes, which is enough
to route Open… and to name a version this build cannot accept; the policy and the
embedded key live in the sealed carrier, so a peek deliberately cannot reach
them. A package's demands are not readable off a file lying on a disk.

## The firmware licence

**Online → Firmware License Manager…** (`src/ui/firmware_license_dialog.*`,
`firmware/src/license_store.c`). The problem it exists for: you ship a customer a
device running a configuration whose CAN protocol is yours, not theirs. They must
be able to install updates; they must not be able to read them; and an update
must not install on anything it was not built for.

This replaces the **fleet identity**, which was compiled into the firmware and
could only change with a rebuild and a reflash. That made it unforgeable and
useless for anything issued after manufacture — and a licence is something you
grant, revise and re-issue. The hardware record that genuinely cannot change now
lives in the chip's OTP area instead, read by `CMD_GET_DEVICE_INFO` (0x45) and
shown by **Online → Get Device Info…**: manufacturer, product, hardware version,
serial number and date, burned once at manufacture. There is deliberately no
write command to go with that read.

**The record.** Manufacturer (32 B), Model (32 B), Version (8 B), and two
16-byte derived secrets. It is stored apart from the configuration, so it
survives a Send, a Clear and a firmware update, and the write is arranged so that
losing power part-way leaves the previous licence intact rather than a blank,
re-licensable unit.

**Two secrets, and they are not alike.**

- The **FW Updater Password** is the gate. Blank means anyone who connects may
  rewrite the record; set means the device demands a licence proof first. It
  guards the licence and nothing else. Note what satisfies it: `g_license_proved`
  is set by a correct answer under EITHER secret, so a host holding the Firmware
  Key can rewrite the record too. The comment beside the check in
  `serial_proto.c` says the opposite — that the Firmware Key deliberately does
  not gate this — so the code and its own commentary disagree, and the code is
  what runs.
- The **Firmware Key** is the claim. It is what a unit proves to show which
  licence it holds, and it is what a secure package checks before installing.

Neither is ever read back — not by this application, not by any command. The
device stores derived keys, never the passphrases, and answers only challenges.

**On the wire.** `CMD_READ_LICENSE` (0x46) returns the three text fields plus
flags saying which secrets are set. `CMD_WRITE_LICENSE` (0x47) writes the record,
gated — when an updater password is set — on a licence proof having been given in
this session, by either secret.
`CMD_LICENSE_CHALLENGE` (0x48) issues a nonce and `CMD_LICENSE_RESPONSE` (0x49)
answers it under either secret. `CMD_LICENSE_KEY_PROVE` (0x4A) runs the other
way: the HOST supplies the nonce and the device answers under the Firmware Key,
which is how a package confirms the unit really holds the licence rather than
merely claiming the name.

Those two directions use **different labels** — `CT3/license/auth/v1` for
host→device, `CT3/license/prove/v1` for device→host — and that domain separation
is load-bearing rather than tidy. Without it the device would answer
`HMAC(key, nonce)` for a nonce it had just issued, which is precisely the reply a
host must produce to authenticate: a cable and no secret would have been enough
for master-key authority on any licensed unit. The suite performs that attack and
expects it to fail.

**The Firmware Key is a master key over the access passwords.** A session that
proves it has every access function open until the next successful save
(`accessBlocked()` returns false while `g_license_key_proved`). That is
deliberate and it is a real elevation: it is what lets a package re-provision a
unit whose customer set passwords nobody present knows. It is stated here, in the
help and in the release notes for the same reason — an elevation nobody documents
is a back door.

## The install policy

A `.ct3s` carries a `SecurePackagePolicy` (`src/model/secure_file.h`) sealed
inside its payload, and **Online → Send Secure Configuration…** enforces it
before the device is touched. This is what the removed Upload Configuration
command used to do with a fleet identity, moved into the package itself, where it
cannot be separated from the configuration it governs.

The policy holds:

- Optional matches on the licence's **Manufacturer**, **Model** and **Version**,
  compared against what the device reports from `CMD_READ_LICENSE`.
- A **Firmware Key the device must prove** — not optional, and not a string
  compare. An unlicensed unit therefore takes no packages at all.
- The **access passwords the install sets** as it lands (Send, Get, the four
  Protected Comms slots and, from firmware 1.0.14, the CAN Viewer, each as a
  derived key, or a clear). The CAN Viewer write leads the stream, and a unit
  whose firmware cannot hold that password is refused by the verdict before
  anything is sent (`DeviceMatchFacts::viewerPasswordSupported`).
- The **configuration version** the install stamps on the unit.

`packageInstallVerdict()` is the decision, extracted as a pure function so a test
can reach it while the window keeps only the wording. A refusal names the field
and both values; there is no override, because a rule that can be clicked past is
a warning wearing a costume, and an installer has no way to tell which is which.

The order matters and is fixed: read the licence, decide the verdict, prove the
key read-only, map the configuration, confirm with the operator, then — only
when the package actually sets passwords — prove the key as master and write the
access keys, and finally take the Send gate and transfer. Nothing is
written until every question has been answered.

Passwords a package sets land atomically with the configuration, which closes a
documented trap: access keys live in the write-once header, so a password set
through Set Access Passwords on an already-configured unit only ever lasted until
the next power cycle. A package install re-commits that header anyway.

### Readout protection

`lockReadoutIfLicensed()` in `user_code.c` (firmware 1.0.9) runs right after
`license_store_init()`: a unit whose licence page holds a Firmware Key and
whose option bytes say RDP level 0 programs level 1 through the pre-existing
`setRDP()` and resets in the option-byte launch; every later boot returns at
the first test. The gate is the key rather than "always" because level 1 is
undone only by a mass erase that takes the bootloader, the licence and the
configuration with it: a production unit is licensed and should lock, a bare
development board is not and should stay open until it is. Level 2 is never
written. `CMD_GET_PROTECTION` (0x4F, ungated, one byte) reports the level for
Device Status through a `readout_level` callback, like every other MCU register
this protocol layer reaches, so the host test suite can wire a fake one. The
initial programming tool grew `--unlock` for the way back: OpenOCD's
`stm32l4x unlock` then `option_load`, which is the erase, followed by the
ordinary programming pass. The threat this closes is the one the sealed
package leaves open by design — a unit in someone else's hands giving up its
flash, key included, over the debug port.

### The capacity report

Every capacity in §1 used to exist only as a constant compiled into both sides.
That is fine while there is one firmware; it stops being fine the day a build
ships with 40 CRC8 rules for one customer and 16 lookup tables for another,
because a Manager that assumes 20 and 8 refuses what the first can take and
reads back only part of what the second holds. Firmware 1.0.10 therefore
reports its own numbers, twice over. `CMD_GET_CAPACITY` (0x50, ungated, fixed
shape, empty request — a payload is refused) answers a `CapacityReportHeader`
(format, table count, store version) followed by one `CapacityEntry`
(`u16 capacity, u16 item_size`) per table in `DeviceTable` order; and the
identical bytes sit in every `.ctf` at `FW_CAPS_OFFSET` (0x240, immediately
after the image header) behind `FW_CAPS_MAGIC`, so the Manager can ask a file
what it will hold before installing it. On the device the two are one object:
`flash_store.c` generates the report from `FLASH_TABLE_LIST`, the list the flash
layout is built from, and places it in the image's `.fw_caps` section, which is
what the wire handler sends — the numbers a host is told cannot be edited apart
from the numbers the store is laid out from. The packer refuses a build that
has lost the block; the bootloader never looks at it, and it sits inside the
image CRC like everything else.

`protocol/capacity.h` is the host's one parser for both sources.
`parseCapacityReport` reads the count off the wire and tolerates trailing
bytes (an image has code after the block), refuses a `format` it does not
know, and fills a `DeviceCapacity` — the store version plus a `TableCapacity`
per table, indexed by `DeviceTable`, with `capacityOf()` answering 0 for a
table the firmware lacks. `device_session::readCapacity` reads it from a unit
and leaves `reported == false` on firmware without the command;
`FirmwareImage::capacity()` reads it from a file and is `nullopt` for an image
that predates the block. In both cases the caller substitutes
`DeviceCapacity::builtIn()`, the `MAX_*` constants this build carries, which is
exactly what such firmware holds. A report in a format this build cannot read
is an error naming the Manager update rather than a fallback: falling back
would size checks against numbers the unit has just said are wrong.
`test_firmware_link` holds the STANDARD firmware's reply equal to `builtIn()`
table for table, so a standard unit reporting anything else is a unit the two
headers have drifted about; a variant reports its own numbers, which is the
point.

**Format 2 (the CAN Triple 2.0 line)** appends a `CapacityExtension` after the
entries: its own `size` first, so a later firmware can lengthen it without
another format, then what the unit holds besides its tables. Today that is its
retained values: how many counters and integrators with Preserve value it keeps
(together), how often it writes them while they change, and whether writing
them wears anything (`CAPACITY_RETAINED_NO_WEAR`). A 2.0 keeps them in FRAM, so
it keeps every counter and integrator, writes them every 0.1 s and wears
nothing. The CAN Triple (1.x) sends format 1 and states none of this; the
Manager then assumes its flash ring: 20 values, once a minute, with a wear
budget (`kRetainedValuesBuiltIn`, held against the 1.x `PRESERVE_MAX` in
`test_firmware_link`). The figures ride in `DeviceCapacity` and the document's
target like the tables do, but are not part of `sameLayout()` or the layout
identity: no table moves for them. They set the limit Check Channels enforces
and the wear note it gives, the Counters and Integrators editors' budget and
tooltips, a row in Target Firmware, and `tablesExceeding`, so a Send refuses a
configuration that preserves more values than the unit on the cable keeps.
`test_firmware_v2` parses the 2.0 firmware's own report initializer with the
Manager's parser.

The extension also carries the unit's **script cost model**: its tick budget
and what each opcode costs (`script_budget`, `script_op_costs`). A 2.0 charges a
table measured on its floating-point hardware, in units about half the size of
the CAN Triple's, against a budget set so that a whole budget finishes inside
the VM's cycle ceiling. The Manager reads them into
`DeviceCapacity::scriptBudget` and `scriptCosts` (recorded in the document like
the retained figures), and the script editor holds a `ScriptCostScope` for its
document's target while it is open: the compiler's straight-line cost, the
disassembly's per-line charge and the simulator's budget are then the unit's.
The VM's C is the firmware's own, linked from `libct_device_core`, and keeps the
model in two globals behind host-only hooks (`script_set_host_costs`,
`script_set_host_budget`) that every firmware image compiles out; a scope puts
the previous model back when it ends, so scopes nest. Format 1, and a 2.0
extension that ends before these fields (the first 2.0 builds), state no model:
such a unit charges the CAN Triple's table, and so does the Manager.
`test_firmware_v2` puts the 2.0 report's model in force and checks every opcode
and the budget against the firmware's own table; `test_script_sim` checks the
simulator charges and stops per target.

From firmware 2.0.12 the extension also states the device script's **bytecode
version** and its **frame buffers** (`script_version`, the links' limits and the
frame opcodes' costs). Version 2 lets a script link messages of the
configuration — a receive message as a buffer of its frames, a transmit message
as the bytes it sends (`buffer()`, `message()`, `send()` in Lua) — through a
link table after the code and the opcodes 0x40..0x4A. The Manager reads
`DeviceCapacity::scriptVersion` and the limits, puts the frame opcodes' costs
into `scriptCosts` at their opcodes, and offers the feature where
`TargetFeature::ScriptFrames` says so: the compiler resolves a message by its
Communications name (`MappingResult::messageToSection`), emits version 2 only
for a script that links something, and refuses frames for any other target; a
transmit section may be sent by the script alone (`CommsSection::scriptSent`,
`MSGTX_SCRIPT_ONLY`, schema 27). The buffers' RAM is the unit's working memory,
so `planBufferBytes` counts it beside the UDS buffers. The VM the Manager links
is the CAN Triple 1.x tree's, which runs version 2 in its host build only,
through the 2.0's own `script_frames.c`; a 1.x unit runs version 1.
`test_script_frames` runs a Manager-compiled script on the 2.0's engine.

The extension ends with **`crc8_features`**: what the unit's Transmit CRC8 does
beyond the CAN Triple's. A 2.0 states two bits, each also meaning byte positions
0..63 for the stamp and a Data element (`DeviceCapacity::crc8MaxByte()`, 7
without them):

- `CAPACITY_CRC8_WHOLE_ID` is an element feeding the identifier's bytes in one
  row. On the wire it is type 3, with the value's low three bits the count (0
  means by frame, 2 or 4) and bit 7 meaning LSB first.
- `CAPACITY_CRC8_DATA_RUNS` is an element feeding a run of frame bytes. On the
  wire it is type 0x40 | first, with the value the last byte. It counts down
  when the first is the higher, and leaves the stamp's own byte out.

The model holds them as `CrcElement::IdAll` (value the count, `lsbFirst`) and
`CrcElement::DataRun` (value the first, `last`). The mapper encodes and decodes
them, and refuses a section that uses what the target does not state
(`crc8Unsupported`). A firmware that does not know an element type feeds nothing
for it, and a byte past 7 has nowhere to go, so the unit would stamp a different
CRC and every receiver checking it would drop every frame. The same guard
appears in three places:
- Check Channels says it as errors naming the 2.0;
- the section editor greys the two types and ends its byte lists at 7, or at
  the highest byte the section already uses, so an existing recipe still shows;
- `sameCrc8()` makes a target change that alters the features a document edit,
  the way the other figures do.

File schema 22 exists for these elements: an older build would read either one
as a single Data byte.

After it comes **`can_features`**, a word that was a reserved 0 until it had a
meaning, so every earlier 2.0 build states none. `CAPACITY_CAN_FAST_DATA` says
the unit runs CAN FD data phases of 4, 5 and 8 Mbit/s: its CAN clock divides
them exactly and it compensates for the transceiver's loop delay. Without that
compensation no node transmits a data phase much above 4 Mbit/s. The Manager
reads it into `DeviceCapacity::canFeatures` / `fastData()`, recorded in the
document like the other figures (`sameCan()`). Communications Setup lists 4M,
5M and 8M after 2M, greyed on any other target. Check Channels calls a bus at
one of them an error there, rather than the old quiet fall-back to 2M. On such a
target the dialog still opens an old file's 4M or 5M as 2M, the fastest that
target runs. Schema 22 covers these rates too: an older build would open them
as 2M and Send them so.

What the report does not make flexible: record shapes (CRC8 elements per record,
table sites, condition terms, name lengths) are fixed by the wire format (a CAN
Triple 2.0 from store v22 runs a CRC8 rule on into more records, 8 elements a
record and up to 70 a rule, which its crc8_features state); the
channel pool is the signal table's capacity and every calculation still takes
a slot from it; and messages stop at 510 whatever the flash budget says.

**What sizes itself from it.** A `DeviceCapacity` rides on `DeviceTables`
("the layout these tables are sized against") and on `Configuration`
(`capacity()`, builtIn() for a new document, not yet written to the file and
not dirty-tracked). `mapToDevice` judges every "table is full" and every
channel-slot bound against the document's capacity and stamps it on the
tables; the editing dialogs' "supports at most n" and the Communications
"n of m messages used" read the same; `validateConfiguration`'s Device usage
line reports "n/m" against it; the script compiler chunks against its Script
entry and verifies against its channel count. A Get reads each table over the
range the UNIT reports (`ConfigTransfer::get` takes the capacity;
`runGetTransfer` and the firmware-update backup read it first), skips a table
the firmware lacks, and `mapFromDevice` sizes the rebuilt document like the
unit — so a document read from a larger variant can carry everything that
unit held, and `copyContentTo` keeps a live view at the same numbers. A Send
asks `tablesExceeding(tables, deviceCapacity)` first (`MainWindow::
tablesFitDevice`, and the firmware-update restore): the mapper sized the
tables against the document's capacity, the unit on the cable may hold less,
and the refusal names the tables rather than surfacing as ERR_OUT_OF_BOUNDS
after CLEAR_CONFIG has erased the unit. The `MAX_*` constants survive only
inside `builtIn()`, in the chunk arithmetic (record sizes, not capacities),
and as the script simulator's FLOOR: `ScriptSimulator::load` takes the
channel count the script was compiled against and sizes its table to the
larger of that and `MAX_SIGNALS`, so a script for a variant with more
channels than this build's constant simulates as it runs.

**The target firmware.** A document's capacity is its target: File > Target
Firmware… (`TargetFirmwareDialog`) sets it from the connected unit's report,
from a `.ctf` (`FirmwareImage::capacity()`; an image or unit that predates
the report yields builtIn() with a label saying so), or back to the built-in
numbers, and shows what the document uses against what the target holds. A
chosen target (`reported`) is written to the `.ct3` as `"targetCapacity"`
(`DeviceCapacity::toJson`: label, store version, `[capacity, itemSize]` per
table) and restored on load; a document that never chose one carries nothing
and loads as builtIn(), which keeps every existing file byte-identical and
earned the key no schema bump (the note beside `kConfigSchemaVersion` gives
the test it passes). Choosing is an edit (`setCapacity` marks dirty and emits
`capacityChanged`); a Get labels the unit's report "device on COMn" and
mapFromDevice makes it the target. `MainWindow::updateCapacityGates` disables
each Calculations item whose table the target lacks, with the tooltip naming
the dialog. Shrinking a target is allowed — it is how a document is brought
down to a smaller variant — and never silent: the dialog reports how many rows
no longer map, and Check Channels names them.

**Sealed packages.** The relay cannot see inside a format-3 stream, so the
Builder records `tableCountsOf(mapped.tables)` in the policy
(`SecurePackagePolicy::tableCounts`), `checkPackagePolicy` reads the unit's
capacity when a package carries counts, and `packageInstallVerdict` fills
`InstallVerdict::shortfalls` from `countsExceeding` — the one comparison
behind a Send's `tablesExceeding` too. A package built before the report
recorded nothing and is not judged; neither is a unit whose capacity could
not be read.

**Variants, and the layout identity.** Firmware 1.0.11 makes a variant a
build setting (firmware `include/variant.h`): a header under
`include/variants/` defines the capacities it changes and which table pays,
`protocol.h`'s `MAX_*` defaults are `#ifndef`-guarded behind it, and a
PlatformIO environment per variant (`custom_variant = crc40`) builds its own
`.ctf`, whose capacity block and build description ("77c24c1 crc40") say what
it is. Two ship as worked examples, `crc40` and `tables16`. Nothing on the
Manager side is per variant — a document targets one through the report — but
one hazard is: two builds of the same store version can lay the same fifteen
tables out at different offsets, and the store version alone cannot refuse
the other's image. So the configuration header carries a **layout identity**
(store v19): the CRC32 of the report's entries, written by every commit and
required by every validate, which refuses a foreign layout before reading a
record and reports it as "no configuration". The Manager's consequence is
that "same store version" no longer means "same layout": the update dialog
reads the unit's report beside the image's and warns from
`layoutDifferences` ("CRC8 rules: 20 → 40") through the one predicate
(`FirmwareUpdateDialog::layoutChanges`) that also words the confirmation and
the post-update message, falling back to the version comparison only when a
side predates the report. `test_firmware_link`
pins the identity to `fw_crc32` over the entries at header byte 6 and shows
a header with any other identity refused, CRC or no CRC.

**Keeping up under load (firmware 1.0.13, store v20).** A bench sweep on three
PCAN channels found that 1.0.12 did not degrade under overload, it stopped.
1.0.13 is the firmware's answer, and what it changes for the Manager is short:

- *Five device channels appended after the MCU block* — `Device CAN1..3 Rx
  Dropped`, `Device CPU Load`, `Device Loop Time` (`channel_catalog.cpp`; the
  ids are in `wire_structs.h`). `DeviceChannelsConfig` grew 72 → 82 bytes in
  the configuration header; no table moved and the layout identity is
  unchanged, but the header's CRC span is, hence store **v20** and
  `EXPECTED_STORE_VERSION` 20. The old 72-byte payload is still a valid prefix
  on the wire. An update across v19 → v20 costs the unit its stored
  configuration once; the update dialog backs it up and offers the re-Send.
- *A configuration does not run until it is saved.* `CMD_CLEAR_CONFIG` puts the
  engine in a held state: table writes land and read back, but nothing runs
  until `CMD_SAVE_TO_FLASH` publishes the tables together. The Manager needs
  no change — it always ended a Send with a save — and a Send over a live bus
  no longer runs half-written tables against the traffic.
- *The streams start with the host.* Both were on from boot whether or not
  anything was listening. They now start at the first frame that passes its
  CRC, so every released Manager — none of which sends `CMD_STREAM_VALUES` —
  sees no difference, and a host that does send it owns the mask. (A tool that
  leaves an explicit mask of 0 behind leaves the next Manager an empty Monitor
  until the unit is power-cycled.)
- *Overload costs frames and nothing else.* The unit keeps its transmit timing
  and the host link, drops from the bus that is over its share, and counts
  what it dropped. It also recalculates only what a frame or a clock changed,
  and the claim there is equivalence, not approximation:
  `testIncrementalEqualsFull` in `test_firmware_link` drives random hostile
  configurations and traffic through the incremental chain and the full one
  and compares every channel bitwise after every step. `testMessageRowLists`
  and `testSerialRxWrap` hold the transmit scheduler and the host link's
  receive path to their previous behaviour the same way, each beside a
  reference that is required to agree (or, for the rule that was wrong, to
  fail).
- *Two host-link defects are fixed*, neither needing a Manager change: a
  request frame that ended exactly on the device's receive-buffer wrap had
  stale requests answered a second time (a long stall every minute or two on a
  polled unit, and replies nobody was waiting for), and a UART error — noise
  on the cable, a terminal opened at the wrong baud rate — could stop the unit
  answering until its power was cycled.

The firmware's own account of these changes is kept with the firmware.

### The hardware report

There are two boards now. The CAN Triple (1.x) carries a 48-pin STM32G473 and
talks through an ST-LINK's serial port; the CAN Triple 2.0 carries a 100-pin
STM32G474 with native USB, QSPI flash and FRAM. Each takes its own firmware. An
image carries its board as the `product_id` in its header
(`FW_PRODUCT_CAN_TRIPLE` 0x4333, `FW_PRODUCT_CAN_TRIPLE_2` 0x5632), and every
bootloader, application and Manager already refuses a product ID that is not
its own — so no version of anything installs a 2.0 image on a 1.x unit, or the
reverse.

What the product ID cannot do is tell a host which board it is talking TO.
Firmware 1.0.15 answers `CMD_GET_HARDWARE` (0x54, ungated, fixed shape, empty
request — a payload is refused) with a `HardwareReport`, three kinds of fact
each read from where it is true. The *family* the running firmware was built
for, and the product ID in its own header. The *silicon*: the package code and
flash size ST writes into every part, and the debug ID code — a 1.x's part says
48-pin, a 2.0's 100-pin, and a family that disagrees with its silicon
(`DeviceHardware::siliconMismatch()`) is an image running on the wrong board.
The *board revision* and its hardware options (`HW_FEAT_*`), from a
machine-readable board descriptor burned into OTP after the manufacturing record
when there is one. Otherwise the options are the family's defaults, and the
revision is the record's HW Version where it reads as one of the family's
(`2.01`: `HW_REV_SOURCE_RECORD`, from 2.1.0), else the family's first. It also
carries the running firmware and bootloader versions, which until now only
`FW_UPDATE_STATUS` gave, behind the Get password. A feature bit means the board
has the hardware AND the running firmware drives it, so a host gates on the bit
alone. Everything in the reply a host test can reach — the descriptor checks
(magic, format, family and CRC; anything else reads as no descriptor), the fold
of descriptor, record and defaults, the masking — is `hw_identity.c`, free of the HAL and
compiled into `test_firmware_link`; only the register reads are in the board's
glue.

Firmware without the command NACKs `ERR_INVALID_CMD`, and the Manager reads
that as a CAN Triple 1.x (`DeviceHardware::builtIn()`, `protocol/hardware.h`):
every 2.0 ships with firmware that answers, so that reading is always right. The
Manager asks on connecting — a short timeout and one retry, so a port with
nothing behind it costs a moment — and shows the board in the status bar,
Device Status and Get Device Info. Then it refuses by board. Update Firmware
stops on a unit of a board this Manager does not know, on an image for the
other board than the unit's, and on a report it cannot read while the status
reads fine.
`FirmwareImage::load` names another board's file ("firmware for the CAN Triple
2.0") before any other check, so the wrong file is never called too large or
corrupt. The Initial Programming Tool reads the package code and debug ID in
its read-only probe, after the option register (a protected part may refuse
the reads, and OpenOCD stops at the first refusal), and turns away a 2.0 or
anything that is not a CAN Triple before it erases or writes.

### The extended device channels

Firmware 1.0.15 adds `Device CAN1..3 Tx Dropped`: frames each bus was asked to
send, by a transmit message, a relay or an injected frame, that never reached
the wire. Either the bus's transmit queue was full, or the frames were still
waiting when the bus was stopped. On a CAN Triple 2.0 they also count a
transmit message's data replaced by a newer period while its frame waited, and
frames still waiting when a new configuration took over (see "Transmit
messages on a CAN Triple 2.0"). They are counted since boot, saturate, and
survive a configuration clear like the other totals.

They could not join the header's list. `DeviceChannelsConfig` is part of the
configuration header, so growing it again would cost a store version, and with
it every unit's stored configuration. Every Manager up to 1.2.6 also discards a
`CMD_READ_DEVICE_CHANNELS` reply longer than the 82 bytes it knows, so a longer
list would break every Get those Managers make. So the ids continue past
`DEVCH_COUNT` (`DEVCH_EXT_BASE` and `DEVCH_TOTAL` in `wire_structs.h`) into an
*extended* list with a command pair of its own:
`CMD_WRITE_DEVICE_CHANNELS_EXT` (0x55, Send password) and
`CMD_READ_DEVICE_CHANNELS_EXT` (0x56, Get password, empty request). The list
has its own stored record, committed with the configuration but outside its
CRC, so a unit taken back to older firmware still loads its configuration. The
write takes a shorter list as a prefix, as the header's pair does. It also
takes a LONGER one and drops the entries it does not publish, because this list
is meant to grow and a host one release ahead of the unit must still be able to
Send. Half an entry is refused. `CMD_CLEAR_CONFIG` empties the list along with
the tables it belonged to.

The Manager maps the new channels like the others (every device channel of the
configuration's product gets a slot on every Send; see below). It writes the list as an optional step after the header's
list, and a Get reads it as an optional step. Firmware before 1.0.15 NACKs both
with `ERR_INVALID_CMD`, and both steps take that quietly
(`ConfigTransfer::deviceLacked`) instead of listing a skipped step. Every unit
in the field before 1.0.15 answers that way, so the note would appear on every
Send and Get. The Get reads the list as empty. A Send says the channels read 0
only when the configuration reads one of them. Any other refusal of either step
is listed as before.

A sealed package cannot take that route. Every Manager's relay stops at the
first refusal, and by the time the list's write arrives the unit has been
cleared. So `buildSecurePackage` writes the list only when the configuration
READS one of the channels. That is `MappingResult::readsExtendedDeviceChannels`:
the mapper sets it for a table reference, and `mapWithScript` for a `LOADSIG`
in the script image, which also covers a retained image with no source. Such a
package records `needsExtendedDeviceChannels` in its policy, and the install
verdict refuses a unit whose hardware report says older than 1.0.15. Its stream
also opens with an empty write of the list, ahead of any password or table, so
a Manager without that check is refused by the unit itself at frame 1 with
nothing changed, and `SealedInstall::describeFailure` says so. A package whose
configuration does not read the channels leaves the write out and installs on
any firmware that takes sealed packages. On 1.0.15 the list is then empty,
which is right for a configuration that never reads it.

In `test_firmware_link`, `testTxDroppedDeviceChannels` pins the wire rules and
the stored record, `testExtendedDeviceChannelsTransfer` the Send and Get round
trip against units with and without the pair, and the Builder's end-to-end test
the stream's shape, opened with the fleet key.

The list's later entries are the CAN Triple 2.0's alone: the supply readings
(ids 44 to 47), vehicle sleep (48 to 51) and Device Script Running (52). The
catalogue marks them `Channel::canTriple2Only`, and they are its last rows. A
configuration made for the original CAN Triple (`!DeviceCapacity::
isCanTriple2()`) neither maps nor offers them: each would take one of its 1000
channel slots to read 0, since that line is frozen at 1.0.16 and will never
publish them. The mapper gives one a slot only when the configuration reads
it, and then warns that it reads 0; a user channel of the same name, from a
file older than the device channel, keeps its own slot and is never pointed at
by the list. The channel lists follow the target through
`ChannelCatalog::setForCanTriple2`, which the Configuration sets wherever its
target changes, while `findByName` and `isDeviceChannel` still know every
name. A device script's `sig()` of one the mapping left out compiles to the 0
it reads there, with a warning, and `setSig()` of one is refused. Every other
slot stays where it was, so nothing a CAN Triple configuration sends moves.
`test_x1_device_channels`.

### Sending to a CAN Triple 2.0

A Send is the same commands on both boards, and the Manager sends it the same
way. What differs is the unit's side: a CAN Triple 2.0 stages the Send beside
the configuration it is running, which keeps running until the SAVE. A host
sees three things. Reads during a Send answer what the Send wrote, not the
running configuration, so a Verify still verifies the Send; that includes the
name, version, message passwords, device channels and the bus setup, which
CONTROL_CAN holds until the SAVE instead of applying. The SAVE takes longer,
up to about a second for a large configuration, well inside the flash timeout,
because it is where the new configuration replaces the old one; a retry after a
timeout lands as a no-op commit. And a Send abandoned part way (the host went
away) leaves the unit on its running configuration, not on an empty one: the
unit gives up on a Send after a USB disconnect, or a minute without a Send
command. Access keys, the CAN Viewer key and the chip binding behave as on the
CAN Triple. Frames the running configuration queued and has not yet sent are
dropped at the SAVE rather than sent under the new one, and count as Tx
Dropped.

### Transmit messages on a CAN Triple 2.0

A cyclic message says what its channels are now, so a frame of it that has
waited a whole period is out of date. On the CAN Triple a message queues a frame
every period whether or not the last one has gone, and a bus that nothing
acknowledged for a while receives the whole backlog, oldest first, when a node
appears. A CAN Triple 2.0 keeps at most one period's frames of a message
waiting: if they are still waiting when the message comes due again, they are
given the new period's data where they stand and nothing new is queued. A
message sent one variant a period refreshes the variant that is waiting and
holds its rotation, so every variant still goes out in turn; one that sends
every variant each period refreshes the variants of the batch still waiting,
and queues the next batch only when all of this one has gone. The data a
refresh replaces never reaches the wire, so it counts as Tx Dropped, and a
refreshed frame is not a new one: it is not counted as transmitted again, sets
no transmit event, and does not appear in the CAN Viewer a second time. While
the unit is error passive, which is where a transmitter nothing acknowledges
sits, its CAN controller is given one frame at a time, so what waits stays
where it can still be refreshed. Relayed frames and injected frames are frames
in their own right and are never refreshed. When the messages on a bus ask for
more than it can carry, the shortfall is shared: every message sends the same
share of its periods, rather than some keeping their full rate while others
fall to half. Nothing about this reaches the Manager's side of the wire: the
counts and the channels are the ones it already reads.

### Names on a CAN Triple 2.0

A CAN Triple 2.0 keeps the names of its messages, signals and relay rules apart
from the records, in a label store: 32 bytes of UTF-8 each, zero-padded. Its
capacity report says so (`CapacityExtension::label_bytes`, 32; zero or absent
means the names are in the records, as on every 1.x and the 2.0 builds before),
and `DeviceCapacity::labelsApart()` is the one question the Manager asks.

**The records.** The three labelled records go to such a unit without their
label fields, as one run of the 1.x struct each: a message is the 14 bytes
before its label, a signal the 32 bytes after it (the label leads the 1.x
signal record), a relay the 11 bytes before it (`V2_*_AT` / `V2_*_BYTES` in
wire_structs.h). `sliceFor<T>()` in config_transfer.cpp encodes and decodes
them from the 1.x structs, so the mapper, the plans and the Get parse stay
single; a sliced record comes back into a zeroed struct, label fields empty.
The unit refuses a record of the wrong size (ERR_INVALID_LEN), so a Manager
that does not know the slices cannot half-write one. `test_firmware_v2` holds
every field's offset in each slice to the 2.0's own `protocol.h`.

**The names.** `CMD_WRITE_LABELS` (0x59) and `CMD_READ_LABELS` (0x5A) carry
`u8 kind, u16 start, u16 count`, then `count` 32-byte names on a write and on
a read's reply (the reply echoes the five bytes, which is why the write's
payload is the verify's expected echo). Kinds: message 0, signal 1, relay 2,
each indexed like its table. A write is taken only inside a Send (between
CLEAR and SAVE; ERR_FLASH_WRITE otherwise) under the Send password; a read
needs the Get password, like every read. The names switch with the
configuration at the SAVE, so an abandoned Send leaves the running
configuration's names, and a re-sent chunk that matches what is already there
is accepted (a retransmit after a lost ACK).

**The Manager.** `DeviceTables` carries a name list per labelled table beside
the records (`messageLabels`, `signalLabels`, `relayLabels`). `mapToDevice`
fills them for every target, clipped to what the target keeps
(`channelNameBytes()` / `messageNameBytes()`: 32 on such a 2.0, 31 and 17
otherwise), and still fills the records' own fields, so a 1.x Send is
unchanged. A Send to a unit with names apart writes the sliced records, then
every name slot the tables fill, and verifies both; a Get reads a name slot per
record over each table's range, and `mapFromDevice` prefers the list's name
over the field's. `settleLabels()` runs before every Send so that tables with
names on one side only (a Get from the other kind of unit, restored as a
backup) reach the target with them: the list from the fields, or the fields
from the list, clipped on a character boundary.

**The unit's form, not the document's.** The mapper judges the tables against
the document's target, but the record form is the connected unit's: the Send
command, an unsealed package install and the update window's restore all send
`tablesForUnit(tables, unitCapacity)`, from the capacity they already read to
check the counts. A document for a CAN Triple 2.0 sent to a CAN Triple goes as
whole records (the names clipped to its fields), and the other way round as
sliced records and names. Without it, the first case is refused by the CAN
Triple at the first record, after its CLEAR has erased the configuration in
place (`test_firmware_link` sends one both ways against the real firmware);
and an update that moves a 2.0's names out of its records could not restore
its own backup.

**A unit that is not the target.** The form is not the whole story: a document
made for a 2.0 may use what only a 2.0 runs (its CRC8 elements, FD data phases
above 2 Mbit/s), and its 32-byte names come out shorter on a CAN Triple.
`checkUnitTarget()` (model/unit_target.h) answers what the configuration
becomes on the connected unit, when that unit is not the document's target
(`DeviceCapacity::sameTarget`: the layout and every stated feature; the label
and `reported` are left out, since they say where the numbers came from). It
validates and maps the document twice, once against its target and once
against the unit, and keeps what only the unit's run has: its errors are
`problems` (the Send is refused, with the list), its warnings `changes` (the
confirmation lists them under "On this unit"). Both runs are on copies
(`copyContentTo`), and neither is ever sent, because a copy does not carry the
message passwords the mapper reads; judging both sides on copies means what a
copy lacks it lacks twice, and the difference is the unit's alone. The Send
command and the unsealed package install ask it (the package path counts,
never lists, since its contents are not shown); the update window's restore
does not, since the unit it restores to is the one the backup came from.
`test_roundtrip`'s `testUnitTarget` pins it, including a unit with the same
layout and one feature fewer.

**Sealed packages.** A package built from a document whose target keeps names
apart carries the sliced records and the name writes, and a unit that keeps
names in its records would refuse the first sliced record only after the
stream's CLEAR, which on a CAN Triple erases the configuration in place. So the
policy records `needsLabelStore`, and the install verdict refuses such a
package on a unit whose capacity report does not say `labelsApart()`, or cannot
be read (`labelStoreMissing`), and refuses a package without it on a unit that
does (`labelStoreUnexpected`; its records are the wrong size there). For a
Manager that predates the check, the stream leads with the label store's probe:
`CMD_WRITE_LABELS` with a count of 0, which writes nothing, needs no Send, and
is ACKed only by a unit that keeps names; to a unit that keeps them in its
records the command is unknown, and the relay stops at frame 1 with nothing on
the unit changed. `test_firmware_link` relays such a package to the real 1.x
firmware to show exactly that.

The name editors (`name_limits.h`: `channelNameLimit`, `messageNameLimit`),
DBC import, the communications templates and the scripting `ct.addChannel`
check take their limit from the document's target, so a 2.0 document holds
32-byte names and a 1.x one stops where it always did.

`test_roundtrip`'s `testLabelStore` runs a Send and a Get through
`ConfigTransfer` against a model of such a unit (`LabelStoreUnit`: the 2.0's
record sizes, refusing a 1.x-sized record), with a 32-byte name, a name cut on
a two-byte character, a name the unit holds wrongly (the verify fails before
the SAVE), and names crossing between the two formats both ways.

### The project kept on a CAN Triple 2.0

A CAN Triple 2.0 keeps the document a configuration was sent from beside the
configuration (`CMD_WRITE_PROJECT` 0x5D, `CMD_READ_PROJECT` 0x5E;
`CapacityExtension::project_bytes`, 1 MB, read as
`DeviceCapacity::keepsProject()`). The unit keeps the bytes and reads none of
them; their format is the Manager's (`stored_project.h`).

**The bytes.** A 128-byte header, then the body. The body is
`Configuration::projectBody()`: the object a `.ct3` seals (`buildRoot()`),
compressed with `qCompress` and then sealed with `sealSecureBlob` exactly as a
`.ct3` is, so it is no more legible than the file and several times smaller.
The header carries a magic, the body's size and CRC-32, the configuration's
fingerprint, when it was sent, the Manager's version and the document's file
name, under a CRC-32 of its own (IEEE, so a bench script checks it with
`zlib.crc32`).

**Encrypted on the unit.** The unit keeps the bytes encrypted under a key of
its own, drawn from its random number generator the first time a project is
written and never sent anywhere: HMAC-SHA256 in counter mode (as sealed
packages are keyed), with a fresh nonce each time a copy is written, so nothing
it keeps is legible read straight off its memory. None of it shows on the wire:
the Manager writes and reads the bytes it means, and a read past the end of
what was written still answers 0xFF, so a unit without a project reads as one.
The `.ct3` seal inside stays, so a project is no more legible than its file
even to whoever proves the Get password.

**Staged with the Send.** The unit takes a write only inside a Send, every byte
blank or already that byte (a retransmit is taken), and a Send's project takes
effect with its SAVE: an abandoned Send leaves the running project, and a Send
that writes none leaves the unit with none. The project a unit holds is always
the one its configuration came with, or nothing; a write to the configuration
outside a Send is the one way they can part, and the fingerprint is how a Get
notices.

**The Send.** `DeviceTables::storedProject` carries the bytes
(`buildStoredProject`); the mapper never fills it, and only the Send command
and the update window's restore do. `ConfigTransfer` writes the body and then
the header, after every other write: header last, so a Send that stops part way
leaves a copy with no header, which reads as no project rather than a damaged
one. The whole of it is read back at the end of the verify phase. The steps are
required: a project that does not go in fails the Send before its SAVE, and the
unit keeps running what it had. A unit that keeps a project may have to erase
one at a CLEAR when its own background erase has not run yet, about 2.8 s for a
whole megabyte, so the CLEAR gets 15 s instead of the 4 s flash timeout.
`planInstallFrames` drops the project: a sealed package never stores one, being
for someone who may install a configuration but not read it.

**The fingerprint.** `ConfigTransfer::configurationFingerprint()`: SHA-256, cut
to 16 bytes, over every table's records in the unit's form and the names apart
from them, each list cut after its last entry holding anything, which is where
a Send stops writing and where the zero-filled tail a unit answers past it
begins. The Send stamps it into the header from exactly the tables it writes,
whatever the caller put there; a Get computes it from what it read. The two
agree exactly when nothing has changed the configuration's records or names.
Left out: the bus setup, the configuration's name, the message passwords and
the device channels, which a Send does not read back, and the bus setup a unit
reports is the one it runs, which a script may change while the configuration
stays the same.

**The Get.** On a unit that keeps one, the Get reads the project's header last,
and its reply plans the body's reads (`addProjectReads`), so a small project
costs a few reads, not a megabyte. They are optional like the other late reads:
a refused or lost one drops the project, never the Get. The main window opens
the project when the fingerprints agree (`loadProjectBody`: untitled and
modified, titled with the file it was sent from, which Save As offers) and says
so in the status bar; when they differ it asks, defaulting to the configuration
as read; a project that does not open is named in the Get's result.

**The Send dialog.** "Store this project on the unit", shown when the unit
keeps one: ticked unless the document's file is among the exceptions kept in
`send/projectStoreOff`, greyed with the reason when the body cannot be made or
will not fit. The body is encoded again after OK, with the title just typed.

**The update window.** When the unit's project matches its configuration, the
backup is that project (`device-project-<stamp>.ct3`), and the restore stores it
again; otherwise the backup is rebuilt from the records as before.

`test_roundtrip`'s `testStoredProject` holds it to a model of the unit
(`ProjectUnit`: the label-store model with the project staged as the 2.0 stages
it): the body both ways, the header and every way it can be damaged, a Send
with the header last and the project verified, the fingerprint a Get computes
equal to the one the Send stamped, what changes it and what does not, a
verify that fails and a write the unit refuses (no SAVE either way), a Send
without a project, a Get whose project read is refused, and a package that
stores none. `test_firmware_v2` holds the commands, the sizes and the report's
field to the 2.0's `protocol.h`.

### A CAN Triple 2.0's own settings (LED brightness)

Some things belong to the unit rather than to any configuration. The first is
how bright its LEDs are: one percent for every LED, 5 to 100, where 100 is the
brightness the LEDs have always had and bright and dim scale together.
`CMD_READ_DEVICE_SETTINGS` (0x5B, ungated) answers a `DeviceSettings` record
(format, `led_brightness`, six reserved bytes); `CMD_WRITE_DEVICE_SETTINGS`
(0x5C, gated by the Send password like a table write) takes that record and a
`store` byte. The unit applies every write at once; `store` 1 also keeps it
across restarts and firmware updates, `store` 0 is a preview it forgets at a
restart. A Send never touches it, and a Get never reads it. The 1.x answers
both `ERR_INVALID_CMD`, which `device_session::readDeviceSettings` turns into
`supported == false` rather than an error.

`LedBrightnessDialog` (Online → LED Brightness…) makes the unit's lights follow
the slider: the first movement is previewed at once, and while the slider keeps
moving the unit is shown where it is every `kPreviewIntervalMs` (40 ms) at most,
ending with where it rests. It used to wait until the slider had rested for
120 ms, so nothing changed during a drag. OK sends the value with `store` 1 and
closes only once the unit has taken it; Cancel sends the value the unit showed
when the dialog opened, as a preview, so what the unit keeps is untouched. The
link waits for each reply in an event loop of its own, where the next mouse
move or a click on Cancel can land, so a movement during a preview waits for
the timer rather than sending inside it, and Cancel restores whenever a preview
was asked for, not only when one is known to have landed. A refused preview is
not repeated, and a unit that stops answering is not previewed again (each
unanswered request holds the window for its retries); OK and Cancel still ask.
Refusals are said in the dialog, which stays open: `ERR_LOCKED` wants the Send
password (the menu command proves it first, when one is set), `ERR_FLASH_WRITE`
means shown but not kept. `test_led_brightness` drives the real dialog
offscreen against a model of the unit behind `FakeDeviceLink` (a drag's
previews and their spacing, a move and a Cancel while a reply is out, a unit
that stops answering); `test_firmware_v2` holds the command numbers, the range
and the record to the 2.0's `protocol.h`.

On the unit the PWM gained resolution so the setting could reach 5 % without
bending colours: 40 steps per per mille at the same 1 kHz, and at 100 % every
compare value is exactly the old per-mille value times 40.

### Production and development builds of the CAN Triple 2.0

The 2.0 firmware is built twice from one source. The development build is
what the bench uses; the production build is the one the installer carries,
and so the one a unit ships and is updated with, and the public repository
publishes. The only difference is readout protection: the production build
turns the chip's readout protection on the first time it starts, licensed or
not, where the development build leaves it alone unless the unit holds a
Firmware Key. A unit at level 1 still updates itself (the chip writes its own
flash), and its bootloader still falls back on the previous or the factory
image, so a protected unit is updated and recovered exactly as an open one.

An image says which it is: "production" in its build description, and
`CAPACITY_BUILD_PRODUCTION` in its capacity block's `build_flags` (a reserved
0 until it had a meaning, so every earlier 2.0 build reads as a development
one), parsed as `DeviceCapacity::buildFlags` / `productionBuild()`. Not part of
`sameTarget()`: both builds run the same configurations. The update window
reads the unit's level (`CMD_GET_PROTECTION`), shows it, and when the chosen
image is a production build and the unit's protection is off, which in practice
means a bench unit, it says before the Update button that the image will turn
it on, and repeats it in the confirmation. It does not refuse. A unit that is
already protected, every unit a customer has, gets no such line.
`test_firmware_update_dialog` covers both levels, both builds and a unit that
cannot report its level; `test_firmware_v2` holds the flag and its offset to
the 2.0's `protocol.h`.

**The product record decides** (Mitch, 2026-10-09). The OTP manufacturing
record's Product (`CMD_GET_DEVICE_INFO`, `DeviceInfo::product`) is what a unit
IS: burned at manufacture, beyond any firmware's reach, where the board report
(`CMD_GET_HARDWARE`) is whatever the running firmware says. The update window
reads both, ungated, and `productRecordFamily` maps the record: blank or "CAN
Triple" is the CAN Triple, "CAN Triple V2" (what the burn tool writes) the CAN
Triple 2.0, anything else a product this build does not know, refused by name.
An image for the other family than the record's is refused before a byte is
sent; a record and a board report that disagree block the update until they
agree; a CAN Triple 2.0 that cannot show its record is not updated at all,
while a CAN Triple on firmware without the command is taken for what its board
report says. `test_firmware_update_dialog` holds every case against a unit
whose record is faked, blank and failing.

### Updating a CAN Triple 2.0

The CAN Triple 2.0 has its own firmware line, numbered from 2.0.0, and its own
bootloader (version 3). The wire side of an update is the 1.x one (BEGIN, DATA,
END, STATUS, ABORT), but what the unit does with the image differs. It keeps
copies of its firmware: the running version, the one before it and a factory
copy written at its first start. An update goes in beside the running version.
After the restart the new version runs *on trial*, and the unit goes back to the
version before it when the new one restarts three times without being
confirmed. A unit whose installed firmware fails its check at start-up is
repaired from its copy.

The installer carries the 2.0's image as `Firmware\CAN Triple 2.0\
can-triple-2-<version>.ctf` (`cmake/stage_firmware.cmake`), one folder down
because the initial-programming tool takes the highest-versioned
`can-triple-*.ctf` beside itself, and 2.0.0 outranks every 1.x image: beside
it, a blank CAN Triple would be given 2.0 firmware. Update Firmware's Browse…
opens in that folder when the unit on the cable is a CAN Triple 2.0
(`firmwareImagesDirectoryV2`), and in `Firmware` otherwise.

`FW_UPDATE_STATUS` answers the 32 bytes every unit sends, followed on the 2.0
line by `FwUpdateStatus2` (20 bytes): the copy the running image came from, the
one a rollback would go to, the trial starts so far, which copies hold an image
and their versions, and the version last rolled back from. Versions there are
packed as major.minor.patch in bits 23-16, 15-8 and 7-0
(`FirmwareImage::packedVersionText`). `FirmwareUpdater::readStatus` used to
demand exactly 32 bytes and refused every 2.0 status; it now reads with >= on
length and returns the copies when the reply carries them, which is how the
Manager tells the two lines apart. The status gains `FW_STATE_TRIAL` and three
results: `FW_RESULT_ROLLED_BACK`, `FW_RESULT_RECOVERED` and
`FW_RESULT_NO_IMAGE`.

`CMD_FW_CONFIRM` (0x57, ungated, empty request, always ACKed) ends a trial. The
Update Firmware window sends it once the unit is back from an update, answers,
and runs the image the window installed; the unit also confirms itself after a
minute of running. Sending it at once matters, because a unit switched off
inside that minute counts its next start against a perfectly good image. The
window does not confirm a trial it merely finds on opening. A 1.x unit answers
`ERR_INVALID_CMD`, which `FirmwareUpdater::confirm` takes as nothing to
confirm. The window lists the copies ("Firmware kept on the unit: A 2.0.1
(running), B 2.0.0 (previous), factory 2.0.0"), reports a rollback as one,
naming the version that did not start, and not as a failed install, and waits
longer for a 2.0 to come back, since a new image that hangs is restarted by the
watchdog and rolled back before the unit answers again.

`FirmwareImage` holds a file to its own board's numbers:
`appSlotSize`, `newestBootloader` (what the file is validated against) and
`oldestImageBootloader`. The last is new: a 2.0 file asking for a bootloader
older than 3 predates the 2.0 line. It was built for the provisional firmware's
layout, has a perfect header and CRC, and would not start, so the Manager
refuses it by name when it is picked, and the unit refuses it at END.
`test_firmware_v2` holds every one of these against the 2.0 line's own headers
through `test/v2_wire_values.c`, a library of its own because the two lines'
headers define the same names. It then drives the status read, the confirm and
the file checks. It is built only beside a firmware tree that has the 2.0 line.

## Send Secure Configuration

**Online → Send Secure Configuration…** (`MainWindow::onSendSecureConfiguration()`),
directly under Send Configuration in the menu because it is the same verb with a
different subject. It reads a `.ct3s` and installs it **without ever putting its
contents on screen**.

The gap it fills is one Send Configuration leaves open. That command sends the
document you are looking at and leaves it sitting in the application afterwards,
which is exactly right when the configuration is yours and exactly wrong when it
is not: hand it to a dealer and "install this update" quietly becomes "and here
is the CAN protocol, have a browse". The whole `.ct3s` arrangement exists so a
customer can deploy a configuration they are not entitled to read, and it would
be undone by the app opening the file for them.

**Nothing about the package reaches the document, and nothing reaches the screen.**
The file is decoded into a `Configuration` declared inside the function, used only
to produce the device tables, and destroyed on the way out; `m_config` is never
read and never written, so the operator's own work is still on screen and
unmodified when the install finishes. Nor is any of it displayed: not a message
count, not a channel name, not a bus rate, and deliberately not the per-stage
progress text — `ConfigTransfer` narrates "Sending channels (64/82)", which is
harmless-looking and still counts the package's contents out loud, so the progress
dialog takes the bar and drops the caption. A mapping failure reports **how many**
errors there were and not one word of what they were, because every mapper error
names a row. The line being held is between a file the app declines to show and a
file the app shows in pieces.

**The rules are the package's, and so is the answer to a failure.**
`packageInstallVerdict()` runs on the sealed policy against the licence read off
the unit, before the Send password is asked for and before a single record goes
out — a package that does not belong on this unit must never get as far as
partially overwriting it. A failure refuses outright, with each mismatch on its
own line naming its field: *this package was not built for this device* is true
and useless to the person holding the laptop, where *Manufacturer: package wants
"Acme", device says "Other"* tells them whether they picked up the wrong file or
the wrong unit, which is the only thing they can act on. There is no warning
tier — `InstallVerdict` carries `noPolicy`, `deviceUnlicensed` and `mismatches`,
and any one of them is fatal. This is a deployment command rather than an
engineer's, so unlike Send Configuration there is no "anyway".

A plain `.ct3` chosen here is refused by name rather than quietly sent.
`Configuration::peekFile()` reads the header first, and a file that is not sealed
has no business being installed by the command whose entire premise is that its
contents stay closed — the message points at Send Configuration or at Save Secure
Config… instead. A format-3 package with no install stream — saved from the editor rather than
built — is refused by name too, because a document that has been edited is a
package nobody sealed.

One case needed deciding rather than inheriting. When the identity cannot be read
at all — firmware older than the fleet commands, or a read that simply failed —
`evaluate()` returns no rules, and "no rule failed" is then trivially true. That is
the right answer for Send Configuration, where the operator owns both ends and an
unaskable bench unit has to stay usable. It is the wrong answer here, so the demand
comes from the **package**, exactly as it does for a blank field: one that names no
fleet and pins no serial asks nothing and installs anywhere, which is what an
unbadged development package should do, while one that names a fleet is refused
rather than installed on faith.

**Format 3 packages are relayed, not sent** (`src/protocol/sealed_install.*`,
`MainWindow::sendSealedPackage()`). `readSecureInstall()` opens the carrier — the
file key is derivable from the cleartext salt, as ever — and hands back the
policy and the sealed stream without touching the editable copy or asking for a
password. `checkPackagePolicy()` runs the same verdict as before, with one
substitution: where a format-2 policy carries the fleet key and the host proves
it with `proveLicenseKey()`, a format-3 policy carries `keyProofNonce/Mac` — a
challenge the Builder chose and the PROVE-label answer it computed while it still
held the key — and `checkLicenseKeyProof()` sends the nonce and compares. Anyone
can check the answer; only the key can produce it, and the key that could is the
one that sealed the stream. Then `SealedInstall` sends `CMD_SEAL_BEGIN` with the
stream's salt, one `CMD_SEAL_FRAME` per frame in order, and `CMD_SEAL_END`. The
device answers each frame with the *inner* command's own ACK or NACK, so a
refusal reads exactly as it would on a plain Send, with the frame number added.
No Send password is asked for: inside a sealed session `accessBlocked()` is
false, because the seal itself is the authority, and the password writes a
package carries are the first frames of its stream.

The frames come from `ConfigTransfer::planInstallFrames()`, which is
`buildSendSteps()` with no link — the same chunking and the same order as a Send,
minus the status ping, the verify reads and the reset, under a payload budget
shrunk by `SEAL_OVERHEAD + 1` so a frame still fits `MAX_TX_PAYLOAD` once the
index, the tag and the inner command byte are added. A refused frame ends the
session on the device, and there is deliberately no resume: the one hazard a
relay has that a Send does not is a lost ACK, whose retransmit carries an index
the device has already moved past, and "start again from BEGIN" is a smaller
thing to explain than a resume protocol. The stream is not a `Configuration`;
nothing about it reaches `m_config`, the screen, or this process in the clear.

**The honest boundary, restated for format 3**: nothing is decrypted in this
process. The passphrase that seals a package is typed into the Builder and goes
no further — neither it nor the derived key is written anywhere — and whoever
holds it can decrypt anything built under it, which is the statement of what the
seal is worth. The device holds the key in flash, so readout protection at
manufacture is still the backstop for a unit in someone else's hands. A
format-2 package is still decrypted here, because that format has no other way
to be sent, and the help says so.

- **File**: New, Open…, Save, Save As…, **Secure Configuration Builder…**
  (packages a `.ct3` as a `.ct3s`), Check Channels (live validation report with unused-channel cleanup),
  Config Summary… (Channel Summary Report via
  `src/model/config_report.*` — usage analysis incl. incomplete/unused channels,
  print / PDF / text export), Reveal / Conceal Protected Communications,
  recent files, Exit. Document = one config file: `*.ct3` indented JSON by
  default, `*.ct3s` when the protocol detail has to be unreadable (see "The
  .ct3s container"). Open… decides which reader to use from the file's magic.

  **What the three severities mean** (`src/model/validation.cpp`; Send
  Configuration refuses to run while any **Error** exists, so the ladder is a
  policy decision, not decoration):
  - **Error** — the device cannot be given this configuration, or a row was
    left half-finished: a length or CAN ID out of range, a signal that doesn't
    fit its frame, a duplicate receive ID, a calculation with no output, an
    input set to "channel" with no channel chosen, a blank table axis.
  - **Warning** — the configuration is buildable but a specific behaviour is
    surprising. The channel-level one is **two things writing the same
    channel**: the device has one slot per channel, so the writers overwrite
    each other and whichever runs last wins. Every writer counts — receive
    rows, math, conditions, counters, timers, integrators, constants *and*
    table outputs — with an inactive row counting as no writer at all, and one
    warning raised per channel naming all of them.
  - **Info** — worth knowing, never a problem. Notably: a channel referenced
    somewhere that nothing writes *yet*, which simply reads its default value.
    Referencing a channel — transmitting it, using it as a calculation input or
    a table axis — reads the value and never alters it, so it is never an Error
    or a Warning no matter how many sites do it.

  The device mapper agrees, and that is what makes the Info honest: every read
  resolves through `signalFor()`, which returns the channel's canonical value
  slot and **creates a virtual one** (`SIG_MSG_NONE`, factor 1 / offset 0) when
  nothing writes it. A transmit row has always worked this way; math,
  condition, counter, timer, integrator and table-axis inputs now do too, so a
  configuration that references a not-yet-written channel maps and sends
  instead of being refused. The firmware zeroes `g_signal_values[]` at init and
  only ever writes a slot from something that owns it, so an unwritten slot
  reads 0.0 — the "default value" the UI promises. What is *still* a mapping
  error is a **blank** input that is set to "channel", since there is no slot to
  read, and a full signal table (every distinct referenced channel costs one of
  the `MAX_SIGNALS` slots, which the Device usage line reports).
- **Connections → Communications…** — "Communications Setup" dialog:
  tabs **CAN 1 / CAN 2 / CAN 3**; per-tab `Options` row (Mode: CAN/Off,
  Rate: 1M/500k/250k/125k — display-only note that current firmware hardcodes
  bus bring-up); `Sections:` list (columns Section | Name) with button column
  **Select… / Import DBC… / New… / Edit… / Remove / ↓↑ / Remove All**; right
  pane `Channels:` listing channels of the selected section in FRAME ORDER
  (`commsRowPrecedes`, comms_types.h: Start Bit, then Bit Length, then name);
  "N available" count under the list; OK/Cancel.
- **CAN Communications Setup** (section editor; from New…/Edit…):
  - *Parameters*: Device (Off / Receive Message / Transmit Message),
    Alignment (Normal = big-endian, the default / Word Swap =
    little-endian), Receive Timeout ms + "Default value on timeout", Diagnostic
    Channel (Select/Clear); group *CAN Settings*: Address Format
    (Standard/Extended) + "CAN FD frame" checkbox (enabled only when the bus
    has an FD Data rate set), Base Address (hex,
    `0x%03X` when Standard / `0x%08X` when Extended), Message Length (plain
    text field, default 8; 0–8 classic or 0–8/12/16/20/24/32/48/64 with FD),
    Transmission (Cyclic/Triggered), Transmit Rate (Hz dropdown), and — shown
    only while **Triggered** is selected — **Transmit Condition** and a
    **Reset User Condition once Triggered** tickbox; *Gateway
    Routing*: bus checkboxes selectable only while "Route this message to"
    is checked. Load…/Save As… template buttons.

    **What Triggered means, and why the combo stores a channel name.** A
    Triggered message goes out only while its User Condition's output is true;
    the rate still caps how often, so the two settings are deliberately
    independent — the condition decides *whether*, the period decides *how
    often*. Transmit Condition is a combo listing the document's User
    Conditions rather than the channel picker, because the requirement is
    literally "only User Conditions": the picker offers the whole catalogue by
    design and has no filter, and adding one would put a **New Channel…**
    button in front of a choice where creating a channel means nothing. What
    it stores is the condition's **output channel**, not its row number,
    because a `ConditionRow` has no name and no stable id — an index would
    silently re-point at a different condition the moment a row above it was
    inserted, deleted or reordered. The output channel is the one handle a
    condition really has, it is unique (two conditions writing one channel is
    already a validation warning), and it comes free with the rename walk that
    repoints every other channel reference. `mapToDevice` resolves the name to
    the index the wire wants and `mapFromDevice` resolves it back.

    A condition the document no longer holds stays in the list marked
    **"(missing)"** rather than being dropped: losing it here would quietly
    rewrite the section to a different trigger the next time anyone opened the
    dialog, and a dangling reference is validation's to report. It reports it
    as an **Error**, both for a missing condition and for Triggered with none
    selected — mapping either to a message that transmits continuously is the
    one outcome the author certainly did not ask for. Leaving the two fields
    filled in on a *Cyclic* section is only an **Info**: the mapper ignores
    them, but they are still on screen reading as though they did something.
  - *Received (or Transmitted) Channels* — **grayed out while the Message
    Type is Off or Message Relay**, because neither is laid out into a frame:
    `mapToDevice` skips an Off section and `findLayoutClashes` returns nothing
    for it, and a relay forwards whole frames without reading them. Grayed and
    not hidden, unlike the CRC8 tab beside it, and the difference is the rows:
    the CRC8 recipe does not exist for another message type, while these rows
    do and are **kept**, so switching a configured message off and back on
    returns it intact. A relay is the one type whose rows are really dropped
    (`syncParametersFromUi`), because it has no frame of its own to hold them
    and they would otherwise surface in the channel usage report as phantoms.
    Contents: Message Type (Single/Compound);
    Single → checkbox list of channel rows + **Add… / Change… / Remove**;
    Compound → `Identifiers` table (Number | Offset | ID | ID Mask,
    Add/Change…/Clear/Remove; 16 slots to start, any number for a received
    message, up to `MAX_TX_MUX_IDS` for a transmitted one) and per-identifier
    channel list titled "Channels (ID n)". The ID and mask are written and
    shown byte by byte, byte 0 first ("Compound identifiers of 32 bits").
    Switching Single→Compound warns it clears the channel list (Yes/No).

    **FRAME ORDER, and it is the STORED order.** `sortSectionRows()` puts every
    row list the section owns through `commsRowPrecedes` (Start Bit, then Bit
    Length, then name, case-insensitively). Not a view over a differently-ordered
    model: the list index IS the row's index in the section, and is also the
    row's colour in the frame map and the row `Change…` / `Remove` act on, so a
    display order of its own would need every one of those sites to translate,
    and any that forgot would edit the wrong channel.

    Every list, not just the identifier on screen — otherwise a compound section
    would be saved with its variants ordered according to which ones the user
    happened to click on.

    **Called where the rows change** — the constructor and the three row
    handlers — and deliberately NOT from `rebuildChannelList()`, which looks
    like the tidier home for it. That function also runs from the
    `channelRenamed` handler, and that fires WHILE the row editor is open: its
    channel picker commits a rename to the document immediately, and a name is
    the third sort key. Sorting there would move rows out from under the index
    `onChangeRow` holds across the modal, and the edit would land on whichever
    row had slid into that slot, silently overwriting a channel the user never
    opened. The order is settled after each edit, never during one.

    `onAddRow` and `onChangeRow` re-find their row by sort key
    (`indexOfSortedRow`) rather than re-selecting an index, because the sort they
    just ran can have moved it: editing a Start Bit moves the row, and the frame
    map follows the highlight.

    The consequence to know about: opening a section stored in some other order
    and pressing OK rewrites that order, so the document is modified by a visit
    that changed nothing else. Once per section.
  - *Frame Layout* (`src/ui/bit_layout_table.*`), across the full width under
    both panes — a DBC-style bit map of the message: a row per byte, eight
    columns for the bits inside it, 7 (most significant) on the left to 0 on
    the right. **Every cell is labelled with its global bit index** (`byte × 8
    + bit`), which is exactly the number a channel's Start Bit field takes, so
    the map doubles as the index table you read a position off.

    It exists because a signal's bits are *not* a contiguous run of cells.
    Motorola (Normal) fields walk **backwards** a byte at a time, so "start bit
    8, 16 bits" covers byte 1 then byte 0 — a shape two numbers cannot convey.
    Occupied cells are filled with their channel's colour, **the channel list
    above carries the same colour on its rows** (via `ColorItemDelegate`, so it
    survives hover and selection), and clicking a channel redraws its bits in
    that hue at full strength, bold. Clicking a coloured cell selects the
    owning channel — the map drives the list as well as following it.

    Red is reserved: it means **two signals claim one bit**, the thing the map
    is best at revealing, and no channel is ever drawn red (the hue palette
    skips the red band entirely for that reason). A caption under the grid
    spells the selection out — "start bit 24, 12 bits: bits 24–35, byte 3 to
    byte 4" — and warns when a field runs off the frame or past the message
    length.

    **How long the map is.** A transmit message *is* the frame it composes, so
    its rows are its **Message Length**. A receive message takes whatever the
    sender puts on the wire, so it lays out the whole frame the bus can carry —
    **8 bytes classic, 64 CAN FD** — and greys the bytes past this section's
    own Message Length, which is the point beyond which `computeExtraction`
    refuses to read. A compound section shows **one identifier at a time** (the
    selected one, named in the group title): its identifiers are mutually
    exclusive frame variants that may reuse bits on purpose, so merging them
    would invent overlaps. The map follows Message Length as it is typed, and
    redraws on Alignment, CAN FD, and Receive/Transmit changes.

    The bit walk itself is `rowBitPositions()` in `device_mapper.cpp`, shared
    with validation's overlap check — what the user is shown and what they are
    warned about cannot drift apart. Covered by `testBitLayout` in
    test_roundtrip, which pins the Intel and Motorola traversals against
    `computeExtraction` and checks that adjacent-but-not-overlapping fields
    raise nothing.
- **Add Comms Channel** (row editor, DBC-style) — Channel + **Select…** (a
  Receive row *writes* its channel so it opens the **output** picker; a
  Transmit row *reads* one so it opens the **input** picker — see Select
  Channel below. A note line under the preview says one of two things, and is
  coloured accordingly: a transmit row whose channel has no generator *yet* is
  dimmed information (the frame carries the default value until something
  writes it — transmitting is a read, so any channel may be sent, from any
  number of messages), while a receive row naming a channel something else
  already writes is the warning colour. Neither blocks OK);
  Default Value (in the channel's units and **at the channel's own Decimal
  Places** — the same number Edit Custom Channel sets, so a 1-dp channel cannot
  be given a default of 12.345; it rounds to 12.3 on the spot. The decimals are
  shown at **fixed width**: a 2-dp channel reads `0.00`, a 3-dp one `1.500`.
  This is the one numeric field here that does *not* trim trailing zeros —
  `TrimmedDoubleSpinBox::setTrimTrailingZeros(false)` — because its decimal
  count states how precisely the channel holds the value, where Factor's and
  Offset's 8 places are only the widest input they accept. A row naming a
  channel outside the catalogue keeps the trimmed 8-place field: there is no
  precision to state, and narrowing it would round a stored default on nothing
  but a guess. One step is one count of the channel's Base Resolution, floored
  at the smallest digit displayed so an unstated or over-fine resolution can't
  step invisibly or by a whole unit. Disabled until
  a channel is selected); **Start Bit** (0–511), **Bit Length** (1–64), **DBC
  Type** (Unsigned / Signed / IEEE754 — IEEE754 forces a 32-bit length and
  disables the field), **Bit Resolution** and **Offset** (`physical = raw ×
  Resolution + Offset`, live preview — the same two numbers whichever way the
  message goes; the OFFSET is always ADDED, on receive in channel units after
  scaling and on transmit in raw counts after the resolution is divided out —
  the two directions are deliberately NOT inverses, so a CAN Triple pair with
  identical rows applies the offset twice), and on a TRANSMIT row **Clamp to Signal
  Limit** (ticked by default — unticked, the field carries the low `bitLength`
  bits and the count rolls over: 256 into 8 bits is 0, not 255).
  These map 1:1 onto the signal record,
  so Get Configuration reads them back exactly. Numeric fields are plain inputs
  without spin arrows. OK/Cancel.
- **Select Channel** — single searchable list of the document's channels
  (all channels are user-created; there is no predefined catalogue or
  Category tree). Search box with *any-order substring* matching — every typed
  word must appear somewhere in the name, so "temp eng oil" finds Engine Oil
  Temp and "set" finds CruiseSetSpeed (a word-prefix match could never find an
  inner word of a run-together name). Text containing regex metacharacters is
  used as a **regular expression** over the whole name instead (`^Cruise`,
  `Speed$`, `set|limit`); an invalid pattern falls back to substring matching so
  a half-typed `(` doesn't blank the list.

  **The picker has two roles, and every call site has to declare which** — but
  the roles describe what the site *does to* the channel, and only one of them
  carries a guard rail. **Referencing a channel is not editing it.** Reading a
  value — transmitting it, feeding it to a calculation, driving a table axis —
  leaves the value exactly as it was, so there is no such thing as too many
  readers and no combination of readers to protect the user from. The single
  real conflict is two things *writing* one channel, because the device has one
  slot per channel.
  - **Output** (a receive comms row, a math / condition / counter / timer /
    integrator / table output) — the site *writes* the channel, and this is
    **the creating side**: **New… / Edit…** are offered, because a channel
    defined at a site that writes it is filled the moment that site is saved.
    "(allocated)" marks channels a comms row already uses. A channel something else already writes is listed in the warning
    colour with the source named ("— already written by CAN 1 · Receive
    0x640"), and choosing it asks for confirmation: two writers overwrite each
    other and whichever runs last wins (Check Channels reports this as a
    Warning, never an Error, so it does not block Send). The confirmation says
    explicitly that *reading* the channel elsewhere is unaffected. Re-picking
    the value the site opened with is never a conflict — that writer *is* this
    site.
  - **Input** (a transmit comms row, math / condition inputs, counter and timer
    triggers, an integrator input, a table axis) — the site *reads* the
    channel. **The entire catalogue is listed, unfiltered**, however many other
    sites already read the same channel. **There is no New… on this side**:
    what a site reads has to be produced somewhere first — a receive message
    row, a calculation, a constant — and a channel invented at a picker that
    only reads has nothing writing it, so a transmit row would send its default
    value for ever and a math input would read that same default. The button is
    not built at all rather than built and disabled, for the reason the CRC8 tab
    is hidden rather than grayed. Nothing becomes unbuildable: **Tools —
    Channel Editor** creates a channel from anywhere and every Output picker
    still does, so building out of order means defining the channel at the thing
    that *generates* it and then reading it here — which is the order the
    device runs in anyway. `test_message_type_gating` drives `pickInput()`
    itself, so a new read site inherits the rule by calling it. A channel
    nothing
    writes yet is annotated "— no generator yet, reads its default value" in
    the *neutral* dim colour, not the warning colour, and is fully pickable;
    the note under the list says the same thing and adds that reading it
    changes nothing. Nothing here blocks OK.

  **The live view.** Every grid dialog edits a local copy and writes it back
  only on OK, so mid-session the document is stale in *both* directions: it
  lacks rows just added and still carries rows just deleted or re-pointed. Each
  dialog therefore hands the picker a `ConfigPatch` — a closure that re-states
  its own slice ("my math rows are really these", "this bus's sections are
  really these") — and `Configuration::buildLiveView()` applies it to a scratch
  copy of the document. Everything the picker judges against comes off that
  copy, never the document, so a channel created seconds ago is offered and one
  whose only generator was just deleted stops being flagged. The section editor
  composes: Communications Setup's patch re-states the working buses, and the
  section editor layers its own in-progress section over the top at its index.
  The picker rebuilds the view after **New… / Edit…** too, since a rename there
  rewrites every reference in the document. Document state — file path, dirty
  flag, title — is deliberately *not* copied, so a scratch view can never be
  mistaken for a document. Covered by `testLiveView` in test_roundtrip.
- **Edit Custom Channel** — Channel Name (capped at `MAX_CHANNEL_NAME_BYTES`
  = 31, the device label budget; the field stops typing there and the dialog
  re-checks the UTF-8 byte count, which a non-ASCII name can exceed within that
  character cap); *Channel Details* pane with Channel
  Type (quantity: Unitless, Temperature, Pressure, …), required Data Type
  (boolean / u8 / u16 / u32 / s8 / s16 / s32 / float — blank until chosen),
  Decimal Places (capped per type: boolean locked 0, u8/s8 ≤ 2, u16/s16 ≤ 4,
  u32/s32/float ≤ 8), and Display Units. Base Resolution (10^-decimals) and
  Range Minimum/Maximum (type range × resolution) are derived, read-only,
  shown at the Decimal Places precision.
- **Calculations → Integrators…** — up to `MAX_INTEGRATORS` (8) rate
  accumulators, each counting **up or down**. Every step moves the output
  channel by the input, `rateHz` times a second: `output += input`, or
  `-= input` in **Count down** mode. This is **raw accumulation, not
  `input × dt`** — the rate scales the result, which is what makes it worth
  setting (10 Hz moves ten times as fast as 1 Hz on the same input). To turn a
  rate channel into a true total, pre-scale it with a Math channel so one step
  moves the right slice.

  A **decrementor is a Count down row with a Starting value at its peak** and
  the Minimum as its floor — there is no separate feature, because the device
  runs both directions through one table and one evaluation pass. The Starting
  value is loaded when the *configuration* loads (power-up or Load from Flash),
  not on a reset edge, so a decrementor begins full. Start and Reset are
  separate fields: they usually match, but keeping them apart lets a row boot
  full and reset to a different mark.

  The input is a channel or a fixed value (a fixed value at N Hz is a
  configurable ramp); an optional Enable channel gates accumulation and
  **freezes** the step phase rather than dropping steps; an optional Reset
  channel reloads its value on a rising edge, even while disabled. Min/max clamp
  the value (max ≤ min turns clamping off).

  **Roll over at the limits** (v21) wraps instead of holding, the same option
  the counter and timer tables have always carried — an integrator holding at
  its ceiling is the wrong answer for a distance, a fuel total or a rolling
  angle. The wrapped value lands in `[min, max)`, so the maximum itself is never
  sent. It is **not** interchangeable with turning clamping off: the accumulator
  is a `float32`, so an unlimited total stops changing once it passes 2²⁴ and
  freezes at a garbage value — a worse failure than the clamp it replaced. The
  flag governs accumulation only; a reset still clamps its seed, for the reason
  the counter's reset branch gives.

  **Preserve value** retains the running total across power cycles, restoring it
  in place of the Starting value at the next boot. It shares the counters'
  20-entry ring, so validation counts the budget across *both* and errors when
  the combined total exceeds it. It works on **either** flash mode — the ring's
  geometry is derived from the DBANK bit at runtime (FIRMWARE-NOTES #18). The
  thing the UI does say out loud, because it is otherwise invisible: a running
  integrator changes constantly, so unlike an event-driven counter it writes on
  nearly every 60 s flush, making it the dominant consumer of both the ring's
  space and its erase budget — validation reports the resulting erase cadence.
  Without Preserve, validation warns about a row with no reset channel; *with*
  Preserve and no reset channel it warns harder, since nothing can ever clear
  it.
- **Calculations → Math Channels… / User Conditions… / Timers… / Up / Down
  Counters… / Constants…** — grid editors mapping 1:1 onto firmware
  `MathConfig` (op, A, B, C, dest), `ConditionConfig` (A op B → boolean output
  channel), `TimerConfig` (start/stop channel, count up/down, limit + rollover,
  start/stop set), `CounterConfig` (up/down/reset/enable or follow-changes
  input channels, min/max/reset/step, roll/preserve), and `ConstantConfig`
  (dest slot + fixed value, v6). The math op list runs from the original
  add / subtract / multiply / divide / scale / min / max / AND / OR through
  the advanced set: absolute value, negate, square root, floor, ceiling,
  round, modulo, bitwise XOR, logical AND / OR / NOT, the six comparisons
  (equality is an EXACT float compare), and the three-operand multiply-add,
  clamp, interpolate, select and wrap. An op reads one, two or all three of
  A/B/C — `mathOpArity()` in `wire_structs.h` is the one arity table — and
  the row editor, the grid, validation and the Config Summary all show and
  check only the operands the op actually uses. A **condition** is a
  pure boolean logic channel: its output is true (1) while its expression
  holds, false (0) otherwise (v5 — the earlier block/force-routing, set-value
  and mute-bus actions were removed).

  **They are called User Conditions in the interface.** The menu item, both
  dialog titles, every validation location ("User Condition 3") and the Config
  Summary heading all say so; the wire, the firmware and this document's
  structure names still say `conditions`, because the record and the table did
  not change. The menu mnemonic moved `o` → `C` with the rename — "Up / Down
  Counters" already owns U and "Constants" owns n, so C is the letter left.
  The device holds **250** of them (was 100).

  **Every User Condition output is forced to Boolean.**
  `Configuration::forceConditionOutputsBoolean()` rewrites dataType, minimum,
  maximum and decimal places *together* — a "boolean" still carrying a 0–100
  range is not one — and runs on file load, on close of the User Conditions
  editor (whether it was accepted or cancelled, since the picker's **Edit…**
  reaches the full Channel Editor from inside it), and at the end of a Get. It
  is idempotent and needs no schema version to key off; a document already
  holding boolean outputs loads bit-identical. It skips device channels, which
  are the firmware's definition rather than the document's and are the
  mapper's to refuse, not this function's to silently rewrite.

  The Get case is the one that is not cosmetic. `mapToDevice` now stamps a
  condition's destination slot with `typeOutputSignal(destIdx, "boolean", 0)`,
  which it never used to do — which is why a condition output came back from a
  device with no data type at all, or declared float while carrying nothing but
  0 and 1. Constants, lookup-table outputs and device channels each stamp their
  slot from the data type the document declares for them; a condition's type is
  **knowable without being declared anywhere**, and that is precisely the case
  that got missed. Stamping it is not enough on its own: on the wire Boolean
  **is** `SIGNAL_TYPE_UINT8`, the same eight bits as u8 and always was, so
  `inferDataType` reads every condition output back as "u8" however carefully
  it was written. The **condition table** is the one piece of unambiguous
  evidence — a channel a condition writes is a boolean because a condition
  writes it, whatever the signal record's type byte says — so the re-type runs
  from the table after the catalogue is installed. Without it, one Get would
  un-type every condition output in the document.

  **v14: a condition holds up to `COND_MAX_TERMS` (3) comparisons joined by
  AND/OR.** The editor has a *Number of comparisons* dropdown (1/2/3) that shows
  or hides the extra comparison groups and the AND/OR selector between each
  pair, plus a live "Evaluates as:" preview. On the wire, `ConditionConfig` (35
  B) is `ConditionTerm terms[3]` (10 B each: A index, op, B type/index/const)
  plus `dest_signal_idx`, `term_count`, `joiners` and `is_active`; `joiners`
  packs one bit per gap (0 = AND, 1 = OR). Commands 0x08/0x09 are **reused** —
  the record size changed 13 → 35, so a version mismatch fails the length check
  cleanly instead of being misread. The fold is **strictly left to right**,
  `((t0 J0 t1) J1 t2)` — deliberately NOT C's "&& binds tighter than ||" — and
  the editor, the Config Summary and the conditions list all print that exact
  bracketing (shared `joinConditionTerms()`), so `A OR B AND C` reads and
  evaluates as `(A OR B) AND C`. Every term is evaluated (no short-circuit), so
  a pass costs the same each time. A 1-comparison condition is byte-identical in
  behaviour to pre-v14, and pre-v14 `.ct3` files — which store the single
  comparison inline on the condition object — load as a 1-term condition.
  A **constant** is essentially a custom
  channel (Name + Data Type + Decimals, range derived from the type) with no
  Channel Type or Display Units, carrying a fixed Value the firmware writes to
  its generated channel every pass (before math, so math can read it); the
  dialog also registers a catalogue channel so the constant is referenceable.
  Counter and timer inputs are boolean
  channels (true = value > 0, rising-edge triggered); all of these outputs are
  ordinary generated channels, so a condition's output can drive a
  counter/timer, feed math, or be transmitted. A counter's **Preserve value**
  makes its output survive power cycles — the firmware retains up to 20 such
  values (shared with integrators since v17) in a small flash ring and restores
  them at boot. It works on either flash mode, and is reformatted on any config
  change so a value never reattaches to a different counter. See
  FIRMWARE-NOTES #18.
- **Online** — Send Configuration **F5** (clears, writes, verifies, and saves
  to flash in one step so it reloads at power-up), **Send Secure
  Configuration…** (sends a `.ct3s` straight to the device without opening it or
  showing any of it — see that section; it sits immediately under Send because
  the two are the same verb with different subjects, and adjacency is what makes
  the distinction findable), Get Configuration, Verify
  Configuration, Monitor Channels **F3** (live grid from value stream, with a
  Select Channels… picker — `MonitorChannelSelectDialog`, Available/Selected
  lists with >> / <<, Ctrl/Shift extended selection, a Find box, the Selected
  list drag-reordered — whose result is the rows shown AND their order: the
  grid is rebuilt with the chosen rows first in that order (`rebuildRows`) and
  the rest hidden, pinned overrides carried across the rebuild by signal index
  without a word to the device (a document change still releases them, as
  before); a pinned row is exempt from hiding; the selection is remembered in
  QSettings, and Save List… / Load List… in the picker keep it as a `.ct3l`
  channel list — `src/model/channel_list.*`, plain JSON of names, in
  `{app}\Channel Lists` beside the other two libraries with the same installer
  grant — a loaded name the document does not map reported as not found and
  left out; on
  firmware 1.0.12 an Override tick and a per-type editor per channel pin the
  signal on the device — `CMD_SET_OVERRIDE`/`OVERRIDE_LEASE`/`CLEAR_OVERRIDES`,
  `device_session::setChannelOverride` et al.; the engine puts the pinned
  values back at the end of every calculation pass and its receive decoder
  skips them, device channels are refused, and the device releases everything
  after `OVERRIDE_LEASE_MS` of silence, the dialog refreshing the lease each
  second and clearing on close),
  CAN Viewer (raw frame monitor + inject-frame form; six Show boxes, CAN 1 Rx
  to CAN 3 Tx, which decide what is listed AND captured — a frame of an
  unticked box never reaches the buffer, so neither the count nor Save to File
  has it, and a drop it reports is carried onto the next frame captured
  (Mitch, 2026-10-11) — and a display-only filter by arbitration ID — hex IDs,
  ranges and `!` exclusions typed into the ID filter field,
  `CanViewerDialog::parseIdFilter`, composed in `frameVisible()`, which hides
  rows and never touches capture, as it changes with every keystroke; buffers up to 10M frames
  and exports them via "Save to File…" as a Vector ASCII `.asc` log — classic
  frames as standard lines, CAN FD frames as Vector `CANFD` lines carrying
  real BRS and ESI — or, chosen by file type, a SocketCAN candump `.log` or a
  PEAK trace 3.0 `.trc`; `src/protocol/can_log_export.*` holds the two newer
  writers and the format choice, beside `asc_log.*`), Load Device Config from Flash, Clear Device Config, Device
  Status, **Get Device Info…**, **Set Access Passwords…** and **Firmware
  License Manager…**. All three of those connect before they open: the OTP
  record is read out of the unit in front of them, the access keys live in the
  device rather than in the document, and the licence being composed is for the
  unit on the bench. (The License Manager used to open offline — "composing a
  licence is desk work" — and its dialog still copes with a link that drops,
  Apply reconnecting as its first step; but a dialog that opened blank and said
  "Not connected" was a detour every time, so the Manager now connects first and
  the dialog opens showing the unit's current record.) Monitor Channels and the
  CAN Viewer connect before opening too, for the same reason: a window that
  opened empty and waited for a link read as a window that did not work.
  Send and Get each prove the matching access password first via
  `MainWindow::ensureDeviceAccess()`, which for Edit Protected Comms tries the
  key the session already holds — typed earlier, or carried inside a `.ct3s` —
  before asking, so a customer deploying a locked configuration is never prompted
  for a password they were never given.
- **Tools → Channel Editor…** — every channel in the document in one sortable
  table: Channel, Data Type, Dec, Resolution, Minimum, Maximum, Unit, Default on
  Timeout (shown only where a receive section actually enables it, i.e. the
  condition that makes the mapper emit a timeout), and Source. Same search box
  as Select Channel;
  **New… / Edit…** reuse Edit Custom Channel.

  **Source is read out of `analyzeChannelUsage()`**, not derived here. The
  column had its own walk of the document and disagreed with the model in five
  ways, each of them naming as a source something that produces no value: a
  TRANSMIT section (a transmit row *reads* the channel — the message is the
  destination, and this column does not report destinations), a relay's
  leftover rows, a zero-mask compound identifier, the output of an inactive
  calculation, and Off sections excluded by a second rule of its own. One
  lookup now, so the Channel Editor, Check Channels and the Config Summary give
  the same answer in the same words. A Transmit CRC8's publish channel stays a
  source — the device writes it on every compose. With no generator the column
  says **"not generated"**, which is distinct from **"unused"**: unused means
  neither generated nor used, and is precisely the set cleanup offers to
  delete, so a transmitted-but-ungenerated channel must not land in it.

  A channel whose data type cannot
  represent its own range is flagged in red with the type that would fit —
  an integer channel stores a scaled integer, so its reach is
  `rawRange × 10^-decimals`, and the device clamps to the channel's range.
- **Tools → Connection Settings…** — COM port list (ST-Link VCP highlighted),
  baud (default 7,372,800), Connect/Disconnect.

## 3. Channel & scaling model (mapped to firmware)

**Signal record.** `CanSignalConfig` is **64 bytes** and `MAX_SIGNALS` is
**1000**. The history is worth knowing, because the record has been both ways:
it was 72 B, and at 500 entries the signal table was 69% of the whole config
image — the only place meaningful capacity existed. v15 cut it to 48 B by
shrinking `label` 32 → 16 B (the firmware never reads it; it exists only so a
Get can rebuild channel names, so 44% of the record did no runtime work),
hand-bit-packing the eight small fields behind accessors on both sides of the
wire, and narrowing `mux_id`/`mux_mask` to 16 bits. The
bit-packing stays, and on the 1.x record so do the narrow mux fields (32-bit
identifiers came back another way: "Compound identifiers of 32 bits"). The label does not: the device's
storage grew, which bought the 16 bytes back and 232 signal slots with them, and
32 + 20 + 8 + 4 = **64** is a whole number of 8-byte units — the record wastes
nothing to padding, which is the arithmetic that made 32 the right label length
to go back to rather than 24 or 48.

Because the packing is duplicated in two headers, `test_firmware_link` packs
with the GUI's setters and reads back with the firmware's — the only place both
headers are visible — and pins every field offset to a literal, since sizeof
agreeing proves nothing about where `factor` starts. Two visible consequences:
channel names are capped at **31 bytes** (`MAX_CHANNEL_NAME_BYTES` =
`SIGNAL_LABEL_LEN - 1`, up from 15) — the name editors and DBC import enforce
that budget up front, and the mapper still clips + warns for documents saved
before the cap existed, since a silent truncation merges two channels on
read-back — and a compound multiplexor had to fit a **2-byte** selector window
(4 bytes since 2.0.6 / 1.0.16; the mapper still errors rather than truncating
a mask wider than its target compares, since a truncated mask would gate on
less than was asked). The name budget is a **byte** count, not a character count: the
dialogs stop typing at 31 characters, but one non-ASCII character is 2-4 UTF-8
bytes, so a legal-looking 31-character name can still overrun the label — which
is why the dialogs re-check the encoded length and the clip stops on a
codepoint boundary rather than leaving half of one behind.

`WRITE_CHUNK_SIGNALS` is 7 records per frame at the raised payload cap (it was
2 at 48 B and the 112-byte cap, and 1 before that), so a full Send spends
roughly a third of the round trips on signals that v15 needed. `READ_CHUNK_SIGNALS`
went the other way, 42 → **31**: the read cap did not move and the record grew.

A compound transmit identifier that the author configured but gave no channels
to still reaches the wire. The device has no stored identifier list — it infers a
compound message's variants by walking that message's SIGNALS
(`collectMuxIdentifiers`), which is why an empty identifier used to infer nothing
and never transmit. The mapper emits one **selector-only** signal per such
identifier (`SIG_FLAG_SELECTOR_ONLY`, msg_and_flags bit 12); `composeVariant`
skips it when packing, so the frame carries its selector over a zeroed payload.
Storing the list per message instead would have cost `MAX_MESSAGES ×
MAX_TX_MUX_IDS` records for something the signals already imply. On Get the flag
is what rebuilds the identifier without inventing a channel row for it — the
signal carries no label, and a blank label would otherwise reconstruct as a
phantom "Signal 12" channel.

Comms rows are **DBC-native**: `physical = raw × Bit Resolution + Offset`,
which is exactly what the device stores (`factor`/`offset` as two IEEE-754
binary32 values). The labels lost their `DBC` prefix in v18 — the number says
how much one raw count is worth and reads the same in both directions, which
"Factor" left ambiguous — but the model fields and the `.ct3` keys keep
`dbcFactor`/`dbcOffset`, because renaming a stored key would invalidate every
saved configuration to no purpose.

The row's `clampToRange` is the one field stored INVERTED: the wire bit is
`SIG_FLAG_TX_WRAP` (msg_and_flags bit 11), set to mean *wrap*, so that a record
written before the flag existed — all zeros there — means *clamp*, which is what
it did. `device_mapper` inverts once in each direction and nothing else in the
GUI knows about the polarity. Wrapping skips BOTH clamps in the firmware's
`inverseSignalScaling`, the channel-range one included, because that one runs
first and would otherwise settle the answer before the field width mattered.
Receive ignores the bit entirely.

The mapper writes `sig.factor = float(dbcFactor)`,
`sig.offset = float(dbcOffset)`, `decimal_places = 0`, and uses the channel's
range for min/max (the firmware **always clamps**; defaults would clip to
0…255). Because the row fields map 1:1 onto the signal record, Get
Configuration reconstructs each row verbatim — no scaling is approximated (the
only lossy step is the user's double being rounded to float32 on the first
Send, and that value then round-trips stably).

Because that channel range becomes the device's clamp, **a channel's storage
type is chosen from its physical range and decimals, never from the signal's
raw bit width** (`storageTypeForRange()` in `dbc_import.cpp`, used by both DBC
import and `mapFromDevice`'s read-back). An integer channel holds a scaled
integer, so its reach is `rawRange × 10^-decimals`: a 16-bit field at 0.036
km/h per bit spans 0…2359.26 and needs 3 dp, which `u16` can only carry to
65.535 — sizing it by width would clamp the channel at 65.535 km/h. The same
rule fixes signedness, which follows the *physical* range rather than the DBC
sign flag, so an unsigned field with offset −40 becomes a signed channel
instead of clipping to 0. A span no integer type can hold falls back to
`float`, and that channel's range is then left **intact** — the dialogs' ±1e9
float span is a display convention, not a storage limit (`min_val`/`max_val`
reach the device as float32), so trimming to it would clamp away most of a wide
signal: J1939 High Resolution Total Vehicle Distance (32-bit, 5 m/bit) really
does span 0…2.1e10. For the same reason **Edit Custom Channel preserves a range
wider than the type's displayed span** unless the user actually changes the type
or precision, so opening a channel to fix a typo cannot silently clamp it.
`dbcPhysicalRange()` derives the span from both raw endpoints through
factor/offset; it is meaningless for an IEEE754 signal (whose bits are the
value) and is bypassed for those.

Bit extraction: rows carry **Start Bit + Bit Length** directly, plus a **DBC
Type** (Unsigned → `UINT8/16/32`, Signed → `INT8/16/32` by width, IEEE754 →
`FLOAT`, 32-bit). The section's Alignment picks the byte order for the whole
message:
Bit numbering: the frame lays out as `7,6,5,4,3,2,1,0, 15,14,...,8, 23,22,...`
— bits count 0..7 right-to-left within a byte (bit 0 = LSB), bytes count
left-to-right from 0, and bit `S` sits at `byte S/8, bit S%8`. **The start bit
is the signal's LSB for both byte orders**; the walk ascends the bit within
the byte, then steps to the next byte (Word Swap → firmware Intel,
`byte_order 0`) or the previous byte (Normal → firmware Motorola,
`byte_order 1`) — the device's `dbc_decode`/`dbc_encode` convention.
- Word Swap 16-bit at start 0: `value = data[1]<<8 | data[0]`.
- Normal 16-bit across bytes 2 (MSB) and 3 (LSB): LSB = byte 3 bit 0 →
  `start_bit 24` (`value = data[2]<<8 | data[3]`); the top-of-frame field
  (`data[0]<<8 | data[1]`) is `start_bit 8`.
`computeExtraction` walks this exact traversal to validate the field fits, and
produces the wire fields for Send; on Get the row is rebuilt straight from
`start_bit` / `bit_length` / `value_type` / `factor` / `offset`.
- Compound messages are captured in the document model, but the firmware
  matches messages by CAN ID only — upload validation reports compound
  sections as requiring a firmware update.

**Message table (v3): one unified 500-entry table.** Direction is a per-message
flag (`MSGFLAG_TRANSMIT`), so receive and transmit messages draw from the same
500 — mixed freely across the three buses. **500, not 512, and that is a hard
ceiling rather than a round number:** a signal's parent message index is the
9-bit `SIG_MSG_IDX_MASK` field inside `msg_and_flags`, so 0..510 are addressable
and 511 is the `SIG_MSG_NONE` sentinel that marks a virtual signal. 500 leaves
11 spare; 512 would not fit, and the symptom would not be a rejected
configuration — message 511's signals would read back as virtual and quietly
detach from their message. Widening this axis again means widening the field
first. `MAX_MESSAGES` in `wire_structs.h` says so at the definition. A transmit message carries
`period_ms`; its channel rows are packed (physical → raw via the inverse of the
same scaling) and the frame is composed and sent on schedule. A transmit
signal's value slot is the channel's canonical slot, encoded in the signal's
`tx_source` field as "source index + 1" (0 = its own slot), so a channel received
in one message can be re-transmitted in another.

**Triggered transmit:** a transmit message carries `tx_trigger_cond` (the index
of the condition whose boolean output gates it; `TX_TRIGGER_COND_NONE` = 0xFFFF
when unset, so a Get cannot invent condition 0 out of an empty field) and
`tx_trigger_flags` (`TXTRIG_ENABLED` 0x01; bit 0x02 was `TXTRIG_RESET_ON_TX`,
retired before it ever shipped and removed rather than reserved). Both were
taken **in place** from three of the four bytes of the retired per-message key,
so triggered transmit itself cost **zero config flash**: at the time
`CanMessageConfig` stayed 14 bytes, no table offset moved and every chunk
constant stood. The record has grown since — store v18 appended the 18-byte
message label, so it is **32 bytes** today, already a whole number of 8-byte
units, and the message
table went 8,000 → 16,000 B with the script region paying for it.
`PROTOCOL_VERSION` still stays 1, but no longer for that reason: the record is
NOT the same size any more, and a host built against the 14-byte record fails the
length check outright rather than being misread — which is the store version's
job, not the protocol's. What triggered transmit relied on at the time was that
an older host's write still satisfied the length check and wrote zeros into the
trigger bytes, which decode to "cyclic", exactly the behaviour it intended. The flags need a byte of their own because
`CanMessageConfig.flags` has none free: 0x01–0x20 are the `MSGFLAG_*` set and
0x40/0x80 are the `MSGPROT_*` level, whose values are pinned.

`engine_service_transmit` reads the condition's **published value slot** at the
5 ms transmit slot rather than re-evaluating the expression. That is what makes
the 200 Hz claim true and cheap: `executeConditions` already runs on every
calculation tick *and* on every matching received frame, so a condition watching
bus data is fresher than 200 Hz already and one watching calculated data cannot
beat the 100 Hz that produced its inputs — re-running it here would cost a table
pass every 5 ms and could not change an answer. While the condition is false the
message's period accumulator is **parked at `period`**, so the first slot after
it goes true transmits immediately; each triggered transmission then **zeroes**
the accumulator instead of subtracting the period, so the run is phased from the
trigger rather than dragged back onto a free-running grid. A 1 Hz message whose
condition becomes true at 1.2 s sends at 1.2, 2.2, 3.2 — not at 2.0, 3.0.

Anything that is not plainly a satisfied, active, in-range condition — the unset
sentinel, an index past the used count, an inactive record, a destination slot
out of range — makes the message **silent, never cyclic**. Treating a broken
reference as "no gate" would put frames on a customer's wire precisely when the
configuration says it does not know whether they belong there; silence is the
recoverable failure.

Bit 0x02 was `TXTRIG_RESET_ON_TX`, which would have turned that into one frame per rising edge. It was **retired before it ever shipped** and removed rather than reserved, because nothing in the field had seen it: it needed per-condition runtime state in the engine, and the same behaviour falls out of a Set/Reset User Condition — set on Message Received, reset on Message Transmitted — which costs the engine nothing it did not already have.

**Receive timeout defaults (v4):** a receive message reuses its otherwise-unused
`period_ms` field as a receive timeout in milliseconds ("Receive Timeout" +
"Default value on timeout"); each signal carries a `default_value`. When a
message is not seen within its timeout, `engine_tick()` writes each of its
signals' `default_value` into their value slots before the calculation passes,
so derived channels follow. A fresh frame resets the window. `period_ms == 0`
disables the feature (the checkbox is unchecked). This grew `CanSignalConfig`
59 → 63 bytes and bumped the protocol and flash-image versions to 4.

**Counters & timers (v3):** counter/timer inputs resolve to boolean channel
slots (0xFFFF = unused); outputs are generated channels, pre-allocated
alongside math destinations so any calculation can reference any other's
output (one-pass latency). They evaluate in `engine_tick()` at 100 Hz.

**Integrators (v16; bidirectional + retained in v17):** an 8-entry
`IntegratorConfig` (30 bytes, cmds `0x23`/`0x24`) evaluated in `engine_tick()`
after the timers. Each moves its output slot by its input `rate_hz` times a
second — raw accumulation, so the rate is part of the answer. Several details
are worth knowing:

- **The step phase counts in Hz·ms, not milliseconds.** It gains
  `elapsed_ms × rate_hz` per tick and spends 1000 per step, so a rate that
  doesn't divide 1000 (3 Hz, 7 Hz) still averages *exactly* `rate_hz` steps per
  second. Storing a truncated integer period instead would over-fire: 7 Hz as
  142 ms drifts to 704 steps over 100 s instead of 700. `test_firmware_link`
  runs exactly that case for 100 simulated seconds.
- **The enable gate freezes the phase** rather than discarding steps, so gating
  costs no accumulation, and reset restarts the phase so the first step after a
  reset lands a full period later.
- **`INTEGFLAG_COUNT_DOWN` only flips the sign** of the per-step delta (v17). A
  decrementor is this same loop with `start_value` at the peak and `min_value`
  as the floor, which is why there is no second table — two passes differing by
  a sign would be two places for the same bug.
- **`start_value` is seeded at config load AND on record write.**
  `engine_seed_integrators()` runs inside `engine_load_config` (after
  `resetRuntime()` zeroes the slots), and `engine_table_write` seeds the records
  it just wrote. The second one matters because an upload begins with
  `CLEAR_CONFIG`: without it a freshly-sent decrementor would read 0 — parked on
  its floor, looking broken — until the device was rebooted. Boot order is
  load → seed start → `preserveRestoreAtBoot`, so a **retained value overrides
  the start value**. Reversing those two would make Preserve silently do
  nothing; `test_firmware_link` pins the ordering.
- **Preserve keys namespace both tables** (v17): counters keep
  `0..MAX_COUNTERS-1`, integrators start at `PRESERVE_KEY_INTEGRATOR_BASE`, and
  the boot restore loop walks `PRESERVE_KEY_COUNT`. Without the base, counter 0
  and integrator 0 would collide on key 0 and restore into each other's slots.
  `engine_preserve_enumerate` lists counters first, so if more than
  `PRESERVE_MAX` (20) slots are flagged the integrators are the ones dropped —
  a backstop only, since validation refuses that configuration.

The reset seed is only clamped when `max > min`, matching `clampRoll`'s
"`hi <= lo` means clamping is off" convention — this is deliberately unlike the
counter, which clamps its seed unconditionally and so pins an unclamped
counter's reset to `min`. The input side does **not** go through
`resolveBoolInput` — that helper degrades a bad lookup to "no channel", which is
right for a trigger and wrong for the value being accumulated — and
`INTEGFLAG_CONST_INPUT`, not a sentinel index, selects the fixed-value mode, so
a failed lookup can never masquerade as a constant.

**Constants (v6):** a dedicated 100-entry `ConstantConfig`
(`dest_signal_idx`, `value` float32, `is_active`, 7 bytes) table — separate
from the 100 math slots. Each active constant's output channel is
pre-allocated like any generated channel, and its value slot is stamped with
the constant's `value_type`/`bit_length`/`decimal_places` so Get can rebuild
the channel definition. `executeConstants()` writes the fixed value into the
slot at the start of each evaluation pass — in both `engine_process_can()` and
`engine_tick()`, before math — so downstream calculations and transmit signals
see it. Adding the table bumped the protocol and flash-image versions to 6.

**Flash-resident config (v7, firmware-internal):** the firmware runs its config
tables directly out of flash instead of a RAM copy, reclaiming ~40 KB of RAM
(use fell from ~62% to ~32%). The region holds a header, then fixed,
8-byte-padded record slots per table; each `WRITE_*` programs its
records in place, `SAVE` commits the header (per-table counts + bus setup + a
CRC over the header and every live record) which marks the image valid, and
boot validates it and sets the engine's iteration bounds. The engine reads
records through pointers into the memory-mapped image and iterates only the
written/validated prefix, so an un-programmed (0xFF) slot is never mistaken for
an active record; an interrupted upload leaves no valid header and boots to
defaults. Configuration is stored where programming it cannot stall running
code, and the cooperative main loop never reads the region mid-program. The flash header also carries a 32-byte **configuration title**
(`CMD_WRITE_CONFIG_NAME` / `CMD_READ_CONFIG_NAME`): the Send dialog requires a
non-empty title (≤32 bytes, defaulting to the document's Save/SaveAs base name),
stored on the document as `configTitle` and written to the header; Get reads it
back. The Send dialog also offers **Reset device after sending**, and Online →
Reset Device sends the same `CMD_RESET_DEVICE` on demand — the firmware ACKs
then reboots after a ~150 ms delay so the ACK flushes first (the config already
runs from flash, so the reboot just re-initializes cleanly from power-up state). One behavior change: `CLEAR_CONFIG` now erases
the single flash copy, so a clear also drops the persisted config (it is no
longer undone by Load-from-Flash, which existed for the old RAM+flash two-copy
model).

**Compound (multiplexed) messages + DBC import (v8):** `CanSignalConfig` gained
a per-signal mux selector — `mux_byte_offset` (u8), `mux_id` (u32), `mux_mask`
(u32). `mux_mask == 0` = always active; otherwise the engine extracts the signal
from a received frame only while `(selector & mux_mask) == (mux_id & mux_mask)`,
where `selector` is the up-to-4-byte little-endian window of the frame at
`data[mux_byte_offset..]`. A compound section carries channels **only inside
identifiers** — there is no shared always-present set (a signal present in every
frame is defined in each identifier). Each identifier's rows carry that
identifier's `byteOffset`/`id`/`idMask`. On receive, a channel repeated across
identifiers gets a distinct gated signal per identifier (each decodes under its
own selector; the first is the channel's canonical value slot). `mapFromDevice`
regroups signals by selector so Get rebuilds the compound section. (`mux_mask ==
0` still means "always active" and is used by ordinary single-message sections.) The struct grew 63 → 72 bytes (padded flash slot
64 → 72; worst-case image ~47 KB, still inside the 48 KB region; `READ_CHUNK_
SIGNALS` dropped 30 → 28 to stay under the response cap). RAM is unchanged — the
config is flash-resident.

**Compound transmit (v10):** a transmit message whose signals carry mux
selectors is composed one variant frame per identifier. The firmware detects
compound-ness from the presence of mux-gated signals; `MSGFLAG_TX_SEQUENTIAL`
picks the cadence — **Batch** (clear) sends every identifier's frame each
transmit period, **Sequential** (set) sends one per period, round-robin via a
per-message cursor. Each variant packs that identifier's signals (a channel
needed in every variant is defined in each identifier), then writes the
identifier's selector value into the frame so the receiver decodes the matching
variant. The GUI exposes this as a **Transmit Mode** dropdown
(`CommsSection::compoundTxMode`) on compound transmit sections. No wire struct sizes changed (just the new flag bit), so the
flash-image version stays at 9 and existing configs still load. **Import DBC…** (per-bus button in Communications
Setup) parses a `.dbc` file (`src/model/dbc_import.*`) into a checkable tree
(`ImportDbcDialog`); the load-bearing subtlety is that DBC stores a signal's
start bit as its LSB for Intel (`@1`, matches directly) but its MSB for Motorola
(`@0`), so `dbcStartBitToLsb()` walks the Motorola MSB down to the LSB the engine
expects. Multiplexed DBC messages become compound sections (multiplexor value →
identifier selector via `muxSelectorForValue()`); mixed-endianness or
byte-unmappable multiplexors are skipped with a warning.

**Import as Transmit Messages** (same `ImportDbcDialog`, an "Import as" combo):
each ticked signal becomes a row SENDING an existing catalogue channel — the
Send Channel column, prefilled by `ChannelCatalog::findByName()` on the spaced
name and otherwise picked through `SelectChannelDialog::pickInput()` on
double-click — and nothing is created; a ticked signal with no channel is
skipped with a note. `transmitRowFromDbcSignal()` NEGATES the DBC offset,
because a transmit row adds its Offset where a DBC subtracts (comms_types.h),
and `BA_ "GenMsgCycleTime"` (parsed, with the `BA_DEF_DEF_` default, into
`DbcMessage::cycleTimeMs`) becomes `transmitPeriodMs` through
`transmitTimingFromCycleTime()`; messages without one take the dialog's rate.
The tree is rebuilt on a mode switch and the ticks and chosen channels are
carried across (`rebuildKeepingState()`).

**Signal names import with underscores turned into spaces**
(`channelNameFromDbcSignal()`, simplified() so runs collapse and the ends are
trimmed): a DBC signal name must be a C identifier, so "Engine Speed" can only
be written `Engine_Speed`, and the underscore is the format's limitation rather
than the name. Applied where the signal becomes a CHANNEL — the dialog's
editable name column, so it is a default the user can override — and
deliberately NOT in the parser: the file refers to its own signals by the
underscored name, so a `SIG_VALTYPE_` line (which is what marks a signal as a
float) would match nothing and every float would decode as raw bits.

**Lookup tables (v12, 1-axis widened v13, 2-axis replaced by the 8x8):** a
**Tables** entry under Calculations backs the device's lookup tables — the
1-axis table (`x_count` active of **16** `x_sites` → `outputs`) and the 2-axis
**8x8** (`x_count`/`y_count` active of **8** sites each → a 64-cell grid,
`grid[y*8 + x]`); up to 8 of each. The 8x8 replaced `Table4x4Config`, which held
4 sites per axis and 16 cells; its commands 0x1D/0x1E are retired, and a saved
4x4 loads into the top-left of an 8x8 (see the `.ct3` schema note in §1).

Both are **split across multiple wire records**, for the same reason and by two
different splits:

- The 1-axis table is `Table2x16Def` (70 B — `x_signal_idx`, `dest_signal_idx`,
  `flags`, `x_count`, `x_sites[16]`, commands 0x1F/0x20) plus `Table2x16Out`
  (64 B — `outputs[16]`, commands 0x21/0x22), because a combined 16-site record
  is 134 bytes and the payload cap was 112 when it was designed. They are two
  parallel device tables **paired by index**: `Def[i]` describes the table whose
  values are `Out[i]`.
- The 8x8 is `Table8x8Def` (**73 B** — `x`/`y_signal_idx`, `dest_signal_idx`,
  `flags`, `x_count`, `y_count`, `x_sites[8]`, `y_sites[8]`, commands 0x34/0x35)
  plus **one `Table8x8Row` record per grid row** (**32 B** — eight floats,
  commands 0x36/0x37). A combined record would be 329 bytes: over the payload cap
  even at 496, and larger than the device will store as one record, so it could
  be neither sent nor stored. Table `t` owns Def index `t` and Row indices `t*8 .. t*8+7`,
  so the row table holds `MAX_TABLES_8X8 * TABLE_8X8_SITES` = **64** records.

  **The row split is chosen for one property, and it is the whole reason for
  this shape:** a 32-byte record is a whole number of 8-byte units, so a table's
  eight row slots end up adjacent on the device. The engine takes a single
  pointer at row `t*8` and indexes `grid[y*8 + x]`, exactly as the 4x4 indexed
  `outputs[y*4 + x]` — no reassembly buffer, no cross-record arithmetic, no RAM.
  Any other chunking loses that, and a row record that grew by one byte would
  pad to 40 and turn that pointer into a walk across the wrong memory.

Neither `Out`/`Row` record carries flags or a count of its own; `TABLEFLAG_ACTIVE`
lives on the `Def` alone. Two guards keep a torn upload harmless: the engine
evaluates the 2x16 at `t` only while `t < min(count[Def], count[Out])` and the
8x8 at `t` only while `count[Def] > t && count[Row] >= (t+1)*8` (a slot past the
written prefix reads erased flash, i.e. `0xFF` → NaN, and a NaN in an output
channel propagates through everything downstream of it), and the GUI writes
**values before definitions** so a table cannot go live before its cells are
resident. Note the 8x8's guard is **per table**, not a global `min()` of the two
counts: with one complete table and a second table's Def written, the first must
keep evaluating while the second must not.

Tables are **partial**: only the populated sites are used (the GUI starts a
table empty and requires an output for each filled site; the model stores
variable-length site/output lists, the grid row-major over its **own** X width).
That last detail is where the two strides differ — the document packs at
`xSites.size()`, the wire always at 8 — so the mapper re-lays a partial grid row
by row into the top-left of the fixed-width records rather than copying it, and
leaves the rest zero. The engine runs `executeTables2x16` / `executeTables8x8`
right after constants each pass: it reads the axis channel value(s), resolves
each axis independently via `axisResolve()` — Interpolated (linear) blends the
bracketing sites, Discrete (`TABLEFLAG_*_INTERP` clear) snaps to the nearest site
with the transition at the site midpoint — then a single bilinear form covers
every 8x8 axis-mode mix (a discrete axis collapses to weight 0). Inputs clamp to
the end **used** sites, bounded by `x_count`/`y_count` and not by the array
width. The output is a generated channel typed like a Constant
(`Table2x16Row`/`Table8x8Row` carry `outputChannel`/`dataType`/`decimalPlaces`,
edited in a grid in the Tables dialog); the mapper allocates + types its signal
slot the same way constants do, and axis inputs resolve like math inputs.

A naming note that will otherwise trip a reader: the firmware calls the 32-byte
grid-row record `Table8x8Row`, and the GUI cannot, because `ct::Table8x8Row` is
already the DOCUMENT row — one whole table, one line in the Tables dialog — and
`device_mapper.h` has both headers open at once. The GUI's mirror is
`Table8x8GridRow`. `test_firmware_link` asserts the pair byte for byte, which is
where the two names are reconciled.

`.ct3` files save the
1-axis table under a `tables2x16` key and still load the older `tables2x8` key,
and save the 2-axis table under `tables8x8` while still loading `tables4x4`.

**Message relay (v11):** a new **Message Type** in Communications Setup
(alongside Receive/Transmit Message) — a masked-ID gateway rule stored in its own
device table (`ENGINE_TABLE_RELAYS`, `RelayConfig` = **29 bytes**: address,
bitmask, flags, `src_bus`, `forward_bus_mask`, plus the rule's 18-byte name —
a relay is a section in the host's list like any other, so a Get returns its name
rather than inventing one; `MAX_RELAYS` 32; commands
`WRITE/READ_RELAY_CFG` 0x19/0x1A). Unlike a message, a relay carries no channels:
the firmware runs `engine_process_relays()` on **every** received frame,
independent of the message table, and forwards the whole frame to the rule's
target buses when `(can_id & bitmask) == (address & bitmask)`. A rule listens on
its `src_bus` only (the bus tab it was defined on), never forwards back onto the
source bus, matches only frames of its own extended-ness, and `RELAYFLAG_INVERT`
forwards the *non-matching* frames instead. The GUI models this as
`SectionDevice::MessageRelay` with `relayBitmask` + `relayInvert` fields (the
forward set reuses `routeBusMask`); the section editor shows a **Message Relay**
group (Message Bitmask in 0x%03X/0x%08X width matching the address, Invert Result,
and Forward-to checkboxes for the other two buses) and hides the message framing
controls. This grew the store version to 11, the relay table being new.

**Per-bus termination resistor (v9):** `ControlCanPayload` gained a `termination`
byte (10 → 11 bytes; flash-image version → 9). Each bus has a **Termination
Resistor** dropdown in Communications Setup (Mode / Rate / FD Data / Termination
Resistor), stored on `BusConfig::termination`, sent per bus via `CMD_CONTROL_CAN`
on Send, and persisted in the flash header so a terminated bus stays terminated
across power cycles. The firmware's `applyBusConfig` drives the board's
`setCAN_Termination(bus, on)` GPIO regardless of mode (a bus can be terminated
while Off). Like mode/baud, termination comes back on a Get only through
`CMD_READ_CAN_SETUP` — the signal and message tables carry nothing about a bus.

**Reading the bus setup back (`CMD_READ_CAN_SETUP`, 0x30):** answers
`ControlCanPayload[3]`, buses 1..3 in that order, with no request payload.

`CMD_CONTROL_CAN` had always been write-only, and that left a hole in Get
Configuration that nothing else could fill. A Get could recover every message,
every signal, every calculation — and then had to **guess** what the buses were
running, because no table on the wire records a mode or a bitrate. It assumed the
firmware's bring-up rates (CAN1 1M, CAN2 500k + FD 2M, CAN3 500k) and warned the
user to go and check. A configuration that comes back subtly different from the one
that went out is a bad answer to "what is on this device", and this guess was the
only part of a Get that was not simply true. Sending that document straight back
would then re-rate a running bus without anyone having asked for it.

Three details are decisions rather than mechanics:

- **It answers the LIVE setup**, not the stored image — what `CMD_CONTROL_CAN`
  last applied, which the firmware's glue owns because it owns the peripherals
  and `serial_proto.c` only serialises. After a boot the two are the same;
  mid-session, after a Send that has not been saved, they are not, and what the
  buses are actually running is the honest answer to "what is this device
  doing".
- **It is gated on `ACCESS_FN_GET`**, like every other read of configuration
  content. A bus map says as much about a proprietary setup as the message table
  does, so exempting it would have been a hole in the Get password.
- **`bus_idx` is stamped by the protocol layer, not trusted from the glue.** The
  reply is positional, so a host that cross-checks the index must not be able to
  be told something inconsistent with the slot it arrived in.

Host side the read is the last step of a Get and is **optional** in the same way
the relay and table reads are: firmware without the command NACKs
`ERR_INVALID_CMD`, `busSetup` comes back empty, and `mapFromDevice()` falls back to
the bring-up assumption plus its warning — the behaviour every Get had before.
Empty therefore means "unknown" and never "off"
(`ConfigTransfer`'s `busSetup`, `src/protocol/config_transfer.h`). One lossy edge
is documented rather than hidden: mode 2 (listen-only) reads back as *enabled*,
since the document models only enabled/disabled, and recording it as Off would let
a later Send silently stop a bus that is running. `mapFromDevice()` raises a note
whenever that conversion happens, so the difference between what was read and what
the document can express is on screen rather than left to be discovered on the
next Send.

## 4. Code layout

```
CANTripleDeviceManager/
  CMakeLists.txt              Qt 6.7 Widgets+SerialPort, MinGW kit
  src/protocol/               wire_structs.h (packed mirrors + static_asserts),
                              cobs, crc16, framer (packet build/split/demux),
                              device_link (QSerialPort, stop-and-wait, retries,
                              stream signals, transfer procedures),
                              device_session (identity, access keys, fleet
                              identity — short synchronous round trips; there
                              is deliberately no fleet-identity WRITE)
  src/model/                  channel catalog (user-created channels only,
                              any-order search), comms section/row document
                              model, configuration (load/save, dirty),
                              device_mapper (document ⇄ firmware tables,
                              index maps for live streams), validation,
                              access_keys (the three passwords: 4-byte device
                              keys + file verifiers; also FleetIdentity and
                              UploadPolicy, which are keyed material's near
                              neighbours), secure_file (the .ct3s
                              container), config_lock (the sealed-payload
                              primitives both of those build on)
  src/ui/                     main_window + the dialogs listed above,
                              bit_layout_table (the Frame Layout bit map)
  firmware/include/           the interface the app links against, and only
                              that: script_vm.h, script_exec.h, fw_image.h and a
                              protocol.h reduced to one struct, generated by
                              stripping the firmware's own headers. The firmware
                              is closed source; its wire, store and licence
                              design are not published. wire_structs.h is the
                              host's own copy of everything that crosses the
                              wire, and is the authority here.
```

Send Configuration: GET_STATUS → CLEAR_CONFIG → chunked writes (msg/sig/math/
cond/counter/timer) → read-back verify → SAVE_TO_FLASH (carrying the document's
Config Version as the command's optional 2-byte payload, so the stored
configuration and the number the uploader compares against land together) →
report, all in one transfer. Get Configuration: chunked reads → the
configuration name → `READ_CAN_SETUP` for the bus modes and rates →
reverse-map into a document (lossy: names come from signal labels).
Monitor/Viewer subscribe to DeviceLink stream signals; the mapper's
signal-index→channel map labels live values.
