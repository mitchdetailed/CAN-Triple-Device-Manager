# Configuration Files (.ct3)

One document — one configuration file. The document holds everything: buses, messages, channels and calculations. There are three on-disk formats: two binary, and one you can read.

<table>
<tr><th>Format</th><th>Written by</th><th>What it is</th></tr>
<tr><td><b>.ct3</b></td><td>File → Save / Save As…</td>
<td>A short readable header — the format, the schema and the version that wrote
it — followed by the document compressed and encrypted.</td></tr>
<tr><td><b>.ct3s</b></td><td>File → Secure Configuration Builder…</td>
<td>The same container with no readable header, plus the two things a .ct3 does
not have: concealment that survives the file, and an install policy naming the
devices it may be sent to.</td></tr>
<tr><td><b>.json</b></td><td>File → Save As… → <b>JSON</b></td>
<td>The whole configuration as indented, readable JSON. Never a default — you
have to pick it — see <a href="#json">Saving as JSON</a>.</td></tr>
</table>

**Older .ct3 files still open normally**: the indented JSON written by early versions, and the encrypted but uncompressed files written by versions up to 1.2.7. There is nothing to convert and nothing to do. The first time you save one it is written in the current format, compressed and then encrypted, which makes it about a twentieth of the size. Going back is not offered; to keep a readable copy, use Save As… and pick JSON.

<a id="whatbinary"></a>

## What "binary" does and does not mean

It means the obvious, ordinary thing: your CAN IDs, bit layouts, scaling factors and channel names are no longer sitting in a file that any text editor opens and any drive-wide text search finds. That was the old behaviour and it surprised people.

> **Warning:** It is **not** a protection feature, and it should never be described to a customer as one. The key that unscrambles a .ct3 travels inside the .ct3, so it defeats Notepad, a text search and any tool that does not implement the format — and it does not defeat somebody determined to pull the format apart. If a configuration genuinely must not be read, use the **Secure Configuration Builder**: a package it writes is sealed for the device, which decrypts it itself, and the Manager cannot read it at all — unless the Builder was told to include an editable copy, which then opens only with the package password.

> **Warning:** A .ct3 still confers no concealment. Marking a message **Read Only**, **Hidden** or **Protect Communication** stops *this application* from displaying or editing it, and opening a .ct3 gives all of it back to whoever opened the file. None of the three survives a different serial tool talking to the device either, because the device enforces none of them. A .ct3s is what carries the marking across to somebody else's machine. See [Marking a message](communications.md#marking).

## Opening files

**File → Open…** offers both formats in one filter ("CAN Triple Configurations (\*.ct3 \*.ct3s)"). The program decides which reader to use from the first bytes of the file, not from its extension, so a renamed file still opens correctly, an older JSON .ct3 is recognised for what it is, and a .ct3s is never fed to the wrong reader.

Two kinds of file ask for a password before they open:
- A **.ct3s built with an editable copy** prompts for its package password — the one chosen in the Secure Configuration Builder. An **install-only** package, which is what the Builder writes by default, is refused by name: there is nothing in it to open, and the message points at Online → Send Secure Configuration….
- A **plain .ct3 written by an old version** of the program under the retired Configuration Password prompts for that password, and the prompt names it as such.

In both cases the prompt appears *before* the current document is touched — cancelling leaves whatever you had open exactly as it was.

> **Note:** Files saved by earlier versions open normally. Where a feature has changed shape the file is migrated as it loads: a **2x16**, **8x8** or **4x4 lookup table** from an older configuration becomes a 1-axis or 2-axis [lookup table](tables.md) with its sites, values and interpolation modes intact, each axis on its channel's own type where every site fits it, and a **User Condition** written before conditions had modes becomes a [Set/Reset](conditions.md#migration) whose Reset expression is generated as the logical inverse of its Set — which behaves identically to the plain level it replaces, though it does mean opening one and finding a Reset expression you did not write. Nothing needs re-entering, and the next Save writes the file in the current form. The reverse does not hold — a file saved by a *newer* version of the program is refused rather than half-read, because a field this build does not know about is one it would silently drop.

**File → Recent Files** keeps the last 8 files you opened or saved, most recent first, with the full path shown as a tooltip. Opening one behaves exactly like Open…, including the password handling. The submenu is disabled while the list is empty.

## Saving
- **Save** writes back to the file's own path *in the format the file already has* — all three of them. A secure .ct3s is never silently downgraded to a .ct3 just because Save was the quick path, and a .json you are keeping in version control is never silently turned into a binary .ct3. Either change would alter who can read the file while it kept its name and its place on disk. An older JSON **.ct3** is the one thing Save does change: it comes back as a current sealed .ct3. (To keep it readable, use Save As… and pick JSON.)
- **Save As…** offers all three formats in one dropdown, **.ct3** first so it is what you get without touching it. A name typed without an extension takes the format the dropdown is showing; an extension you type yourself wins over the dropdown, so typing "setup.json" saves JSON however the list is set.
- The **Secure Configuration Builder** always writes a .ct3s (its file dialog offers only "CAN Triple Secure Configurations (\*.ct3s)"), and appends ".ct3s" to an extensionless name.

Closing the program, File → New and File → Open… all ask about unsaved changes first ("The configuration has unsaved changes. Do you want to save them?" — Save / Discard / Cancel).

<a id="json"></a>

## Saving as JSON

Choose **File → Save As…** and pick **JSON — readable, not encrypted (\*.json)**. What you get is the entire configuration as indented JSON: openable in any editor, greppable, and diffable line by line in version control. It is the same shape .ct3 files had before they became binary, so the program opens one straight back with no conversion step.

> **Warning:** This is the one format that is *meant* to be readable, so be deliberate about it. Every CAN identifier, byte order, start bit, bit length, scaling factor and offset is in the file in plain text, along with every channel name — findable by a text search of a whole drive, and quotable into an email by anyone you send it to. Messages marked **Hidden** or **Protect Communication** are written out with everything else: the marking travels, so this program still padlocks them when the file is reopened and still asks for the password, but the protocol those markings were protecting is in the file for anything that is not this program. If you are sending a configuration to a customer, .ct3 or .ct3s is what you want.

Nothing becomes JSON by accident. It is never the default in Save As…, a new document is never JSON, and **Save** on a .ct3 or a .ct3s never turns into it — you get JSON only by choosing it, and then only that document keeps using it.

Good reasons to choose it anyway: keeping a configuration in git where the history is worth reading, feeding one to a script or a spreadsheet, sending a support ticket somebody can inspect without this program, or simply wanting a copy that outlives the software.

## What a secure package protects

A package built by the Secure Configuration Builder is sealed under keys derived from the Firmware Key, and the key does not travel in the file: the device derives the same keys from its licence and decrypts the install itself, frame by frame, while the Manager only relays. The package carries a proof the installer can check a unit against, an **install policy** — the manufacturer, model, version and hardware it demands, and which passwords it sets — and, only if the Builder was asked, an editable copy wrapped under a package password.

> **Warning:** Be clear about the limits. Whoever holds the Firmware Key passphrase can decrypt anything built under it. A device holds the key in its flash, so an ST-Link with readout protection off recovers both — which is why a licensed unit sets that protection itself from firmware 1.0.9. And a package built by an older Manager (format 2) still opens and installs the way it always did — its key rides inside the file — until it is rebuilt.

The policy stops a package being *used* where it should not be; the seal stops it being *read*. They are different guarantees and the file now offers both. See [Firmware Licensing &amp; Access Keys](licensing.md).

## Version compatibility

Every .ct3 records the schema version it was written at (currently **25**). Older files keep loading — fields a newer schema added simply take their defaults. A file whose version is *ahead* of the program is refused rather than half-read, with a message saying it was saved by a newer version of CAN Triple Device Manager; update the program to open it.

The same goes for the file format itself. A .ct3 saved by version 1.2.8 or later is compressed, and versions before 1.2.8 refuse it with that same message; update them to open it. Version 1.2.8 and later open every older .ct3.

Refusing is deliberate, and the reason is worth knowing: a setting an older program does not recognise is not always a setting it can safely ignore. A message set to transmit only on a [User Condition](communications.md#triggered) looks like an ordinary message to a program written before that existed, and sending it from there would put a continuously transmitting message on the bus. A [User Condition](conditions.md#modes) with a mode is the same hazard in its sharpest form: a program written before the modes finds none of the keys it expects, reads every condition as a single empty comparison — because a missing key has always been a legal way to say "default" — and would send a configuration whose logic is simply absent. Refusing the file names the real remedy instead.

> **Note:** The file schema version is independent of the firmware protocol version. Updating firmware never invalidates your .ct3 files — but it can invalidate the configuration stored *in the device's flash*, in which case the device comes up empty and the configuration has to be sent again. See [Troubleshooting](troubleshooting.md).

<a id="target"></a>

## Target firmware

How many messages, channels, conditions, tables, CRC8 rules and so on a configuration may hold is decided by the **firmware** it will run on, and from device firmware 1.0.10 the firmware says so itself: it reports a capacity for each of its tables, and every firmware image file (`.ctf`) carries the same report. From firmware 1.0.11, CAN Triple firmware is built in **variants** sized differently — more CRC8 rules for one customer, more lookup tables for another — and this is how the program knows which one a document is for. A variant is the same firmware version with a different layout, so a unit keeps a stored configuration only for the variant that wrote it: moving a unit between variants clears its configuration like a format change does, and the Update Firmware dialog says so beforehand.

<a id="product"></a>

### A CAN Triple or a CAN Triple 2.0

Every configuration is made for one product. **File → New** has one item for each, **CAN Triple 2.0 Configuration** and **CAN Triple Configuration**, and so does the start page. The new document's target is the firmware installed with this Device Manager for that board; each item names it. **Ctrl+N** makes the kind of unit on the cable, or with none connected the kind made last. The status bar shows the target at a glance, for instance *CAN Triple 2.0 · firmware 2.0.11*; click it to open Target Firmware.

The CAN Triple 2.0 runs features the original CAN Triple does not, and the editors offer them only on a target that has them: UDS requests, CRC8 over the whole identifier or over a run of data bytes, CRC8 rules of more than 15 elements or over the bytes of a CAN FD frame past the eighth, CAN FD data at 4, 5 or 8 Mbit/s, CAN FD frames sent without the bit rate switch, keeping any channel's value across power cycles, and compound identifiers of 4 bytes. Elsewhere they are greyed, and hovering over one says what it needs: a CAN Triple 2.0, or newer CAN Triple 2.0 firmware with the version that brought it. Check Channels and Send Configuration still check everything.

**File → Target Firmware…** shows what the open document is sized against, table by table, beside what it currently uses, and lets you take the numbers from:
- **a product** — **CAN Triple 2.0** or **CAN Triple**, as the firmware installed with this Device Manager, the same as File → New uses;
- **the connected device** — what the unit on the cable reports;
- **a firmware image** — the `.ctf` you are about to install, so a configuration can be built for a firmware before any unit runs it;
- **the built-in numbers** — this program's defaults, which are exactly what every firmware before 1.0.10 holds, and what a document that never chose a target uses.

The target is saved with the document and restored when it is opened. It sets the limit each editing dialog enforces, the "n of m" figures in the Config Summary, and which items the Calculations menu offers — a target with no integrators, say, disables Integrators… rather than opening a dialog that refuses every row. **Get Configuration** sets the target to the unit it read from, so a document read back from a larger variant can carry everything that unit held.

A **CAN Triple 2.0** sizes each configuration's tables to what it uses (see [How much it holds](can-triple-2.md#room)). For one, the dialog shows each table as *up to* the most it can take, then three more rows for the rooms everything shares: configuration storage, working memory and names, each in bytes beside what the document takes of it, in red when it does not fit. The figures leave out the device script, which the Send adds.

> **Note:** A target smaller than the document is allowed — it is how a configuration is brought down to a smaller firmware, or from a CAN Triple 2.0 to the original — but it is never silent: before changing, the dialog lists what the document uses that the new target cannot run or fit, and asks. What you keep stays in the configuration, and Check Channels names it. And a target is a sizing assumption, not a lock: before **Send Configuration** the program reads what the connected unit actually holds and refuses, by table, a configuration it cannot take — with the unit untouched — whatever the document's target says. A secure package records the table sizes it writes for the same check at install time.

When the connected unit is not the document's target, Send Configuration checks the configuration again with the unit as its target. What the unit cannot run stops the send, listed, with nothing sent; what comes out differently on it (a CAN Triple keeps 31 bytes of a channel's name and 17 of a message's where a CAN Triple 2.0 keeps 32, for instance) is listed in the confirmation, where you can still cancel. The configuration goes to the unit in the form that unit takes it.

<a id="notes"></a>

## Config notes

**File → Config Notes…** holds notes about the configuration, up to 16 KB of text: what it is for, who asked for it, what changed. They are saved in the file and printed by Config Summary. A CAN Triple 2.0 with firmware 2.0.3 or later keeps them with its configuration: **Send Configuration** writes them and **Get Configuration** reads them back, so a unit carries its own notes. Other units keep no notes; they stay in the file. A secure package carries none.

## What the file carries besides the configuration
- The **target firmware** — the capacities the document is sized against and where they came from — once one has been chosen (see above). A document sized against the built-in numbers records nothing, and opens in an older version of the program exactly as it always did.
- For a `.ct3s`, the **install policy** — which devices the package may be sent to and which passwords it sets when it arrives. A plain `.ct3` carries none. See [Firmware Licensing &amp; Access Keys](licensing.md).
- An **access verifier** for the Protected Comms password, so the program can check a typed password offline. It cannot be turned back into the key that opens hardware, so a file lying around leaks nothing usable.
- The configuration's four **Message Passwords** — as derived keys, never as the passwords themselves. They guard the [message markings](communications.md#marking), and a [communications template](communications.md#templates) (.ct3t) carries them the same way.
- In a .ct3s only: the embedded comms key that lets a customer's copy satisfy a device's protected-comms gate without them ever typing the password, and — in a package built by the current Builder — the sealed install stream and a proof of the fleet key in place of the key itself. The fleet key is kept out of every file on purpose: a .ct3 is the file that gets mailed around without much thought, and a .ct3s is the file that is handed to people who must not be able to read it.

To install a .ct3s on a device without ever displaying its contents, use **Online → Send Secure Configuration…** — see [Online: Send, Get &amp; Flash](online.md).
