# Lookup Tables

A lookup table maps one, two or three input channels onto an output channel through a set of calibration points ("sites"). Each input is an **axis**, and the output's values are what the table holds:

<table>
<tr><th>Table</th><th>Inputs</th><th>Values</th><th>Typical use</th></tr>
<tr><td>1 axis</td><td>X</td><td>an output value at each X site</td>
<td>Sensor linearisation, a 1-D calibration curve.</td></tr>
<tr><td>2 axis</td><td>X and Y</td><td>a grid of output values, one where each
X site meets each Y site</td><td>A 2-D map: an output as a function of two
channels.</td></tr>
<tr><td>3 axis</td><td>X, Y and Z</td><td>a grid of output values at each Z
site, every grid over the same X and Y sites</td><td>A family of maps, one
for each Z: a boost target by RPM and throttle for each gear, say.</td></tr>
</table>

Each axis keeps its sites in a **data type** with **decimal places** of its own. Left on **Default**, an axis uses its input channel's own data type and decimal places, and follows the channel if that changes. The output's values are kept in the output channel's own data type and decimal places, which are set in [Edit Custom Channel](channels.md) as any custom channel's are. So a table of RPM against a u16 manifold pressure of one decimal place, writing an s16 ignition angle of one decimal place, keeps every number in two bytes, exactly as the channels count them.

How large a table may be depends on the unit the configuration is for (its target, **File → Target Firmware…**):

<table>
<tr><th>Target</th><th>Sites per axis</th><th>Tables</th><th>Numbers kept as</th></tr>
<tr><td>CAN Triple 2.0, firmware 2.0.12 or later</td><td>up to 64, on any of
the three shapes</td><td>as many as its memory holds (the status bar's Flash
and RAM figures count them)</td><td>each axis's type and the output's</td></tr>
<tr><td>CAN Triple, or a CAN Triple 2.0 before 2.0.12</td><td>up to 16 on a
1-axis table, up to 8 × 8 on a 2-axis one, and no 3-axis tables</td><td>8 of
each shape</td><td>floats, whatever the types say</td></tr>
</table>

Tables are evaluated right after [constants](constants.md) in every pass, before [math](math-channels.md) and [User Conditions](conditions.md), so a table output can feed a math channel or a condition in the same pass. The output is a custom channel of the document, so it can be picked anywhere a channel can.

## The Tables dialog

To add a table, choose **Calculations → Tables…**. The dialog lists every table with the columns **#**, **Table** (1-axis, 2-axis or 3-axis), **Size** (its sites: "12", "16 × 10" or "8 × 5 × 6"), **Output**, **Axes** and **Active**, with **New Table…**, **Change…**, **Invert…** ([below](#invert)), **↑ Move Up** / **↓ Move Down** and **Remove** buttons at the right. **New Table…** opens the editor on a new table, whose shape — 1, 2 or 3 axes — is chosen there. Double-clicking a row opens it for change. OK commits the changes; Cancel discards them, an output channel's type set through **Edit Channel…** included. A new table's output channel is pre-named "Table N", the first such name not in use. Adding beyond what the target holds says so, with the number it holds.

Tables run in list order, so a table whose axis is another table's output belongs below it. (A target before CAN Triple 2.0 firmware 2.0.12 runs all of its 1-axis tables before its 2-axis ones, whatever the list order.)

## Editing a table

The **Lookup Table** editor has two tabs: **Inputs and Output**, where the table's inputs, their sites and its output channel are set, and **Table**, the table itself, where only its output values are typed.

### Inputs and Output

From the top:
- **Table:** — **1 axis: X**, **2 axis: X, Y** or **3 axis: X, Y, Z**. A shape the target does not run is greyed, and says why. A table can change shape in place, keeping its sites and values: a 1-axis table given a Y axis starts every row of its grid as the values it had, and a 2-axis table given a Z axis starts every Z site's grid as the grid it had, with the new axis's sites to fill in. A table losing an axis keeps the grid on show (the Z element picked; down to one axis, the first row).
- **X Axis**, and with more axes **Y Axis** and **Z Axis** — each with:
    - **Input:** plus **Select…** — the channel the axis reads. The group's title then names it ("X Axis — Engine Speed rpm"), so which axis is which reads at a glance.
    - **Data Type:** — **Default (u16, 0 dp)**, which names the input channel's own type, or one of u8, u16, u32, s8, s16, s32 and float, to keep the sites in another. Choose another when the sites need more range or more decimal places than the channel has.
    - **Decimal Places:** — the axis's, when it is not on Default (on Default it shows the channel's and cannot be changed).
    - **Elements:** — how many sites the axis has, from 1 up to what the target runs. Raising it adds sites past the last, each one more step of the last interval, and their values repeat their neighbours'; lowering it drops the sites past the new count, with their values.
    - **Interpolated** / **Discrete (centered)** — how values between sites are resolved (see below).
    - **Edit Axis…** — sets the axis's sites in a window of their own (see below).
    - Beneath them, the axis's **sites**: a row of cells, one for each element, numbered 1 up. Type the sites here, paste a row from a spreadsheet, or build them with **Edit Axis…**.
- **Output Channel** — **Channel Name:** (up to 31 bytes, 32 on a CAN Triple 2.0) and **Edit Channel…**, which opens [Edit Custom Channel](channels.md) for the output: its data type, decimal places, units and value names. The values are kept in that channel's type, and the line under the name says which ("The values are kept as u16, 1 dp, the output channel's own type"). A new table's output starts as a float until Edit Channel… gives it a type. What Edit Channel… sets is the table's, stored with it when the Tables dialog is closed with OK.

Every site takes only what its axis's data type and decimal places hold. Editing a site re-sorts its axis ascending automatically, carrying each site's values with it (an X site its column, a Y site its row, a Z site its whole grid), so calibration points can be typed in any order. Typing a site that is already on the axis clears the cell: duplicate sites are not allowed. Delete or Backspace clears the selected cells.

### Table

The table, its sites as the headers of its rows and columns — they are set on the other tab, so only the output values are cells here:
- **1 axis** — one row, **Output**, under the X sites: each X site's output value beneath it.
- **2 axis** — the X sites across the top, the Y sites down the left, and each output value where its X and Y meet.
- **3 axis** — the same X and Y grid, and beneath it a row of **Z** elements, one for each Z site. Each Z element has a grid of output values of its own; pick a Z element (click it) and the grid above shows its values, the element in bold and named under the row ("Above: the grid of Z element 3 of 6, at Z = 3"). The X and Y sites are the same for every Z element.

Every value takes only what the output channel's type holds. Change a type or its decimal places — an axis's, or the output's through Edit Channel… — and every number already typed is brought into it, in every grid, clamped to its range and rounded to its decimal places.

OK checks that each axis's input is selected, that every site is filled in and each axis strictly ascends (showing the Inputs and Output tab), and that every value of every grid is filled in (showing the Table tab and the grid with the gap).

The columns are a fixed width and scroll rather than stretching, on both tabs, and the Inputs and Output tab scrolls as a whole, so the OK and Cancel buttons stay reachable on a small or scaled display, even for a table of 64 × 64.

## Defining an axis in the Axis Setup window

Each axis group has an **Edit Axis…** button that opens a dedicated **Axis Setup** window for building that axis's sites — handier than typing them into the axis's row when there are many. It holds the axis's **Input** channel (with **Select…**), its **Axis Behaviour** (Continuous, i.e. interpolated, or Discrete, i.e. centered), and a row of value cells with the channel's unit and the most sites the axis may have shown above them. Four tools build the sites quickly:
- **Insert** — add one site after the last, spaced by the gap between the previous two.
- **Delete** — remove the selected sites.
- **Linearise** — space every site evenly between the current first and last, keeping the ends fixed.
- **Generate…** — fill the axis with a chosen count of evenly spaced values between a **From** and a **To**.

Sites ascend left to right — they auto-sort, and a duplicate is dropped. The cells take what the axis's data type holds. **OK** writes the sites back into the axis's row and sets its **Elements** to the number of sites, the values following by position; **Cancel** leaves the axis untouched.

## Copying and pasting cells

The Table tab's values, each axis's row of sites and the Axis Setup value row support spreadsheet-style clipboard editing over a cell or a block of cells:
- **Ctrl+C** copies the selection, **Ctrl+X** cuts it, **Ctrl+V** pastes at the top-left of the selection (or the current cell).
- The exchange format is tab-between-columns, newline-between-rows text — the same shape Excel and Google Sheets use — so a block of values round-trips to and from a spreadsheet. On a 3-axis table a paste goes into the grid on show.
- A single copied value pasted onto a multi-cell selection fills the whole selection.
- Pasted values are clamped to each destination cell's range and decimals. **Delete** or **Backspace** clears the selection.

## Interpolated vs. Discrete (centered)

Each axis resolves the live input independently, in one of two modes:
- **Interpolated** — linear interpolation between the two sites that bracket the input. Use this for continuous calibrations (sensor curves, compensation maps).
- **Discrete (centered)** — the output snaps to the *nearest* site, with the transition at the midpoint between adjacent sites. Use this to map an input onto a set of steps — a rotary switch position, a gear number.

The axes of one table may mix modes freely: the output blends linearly along each interpolated axis, and a discrete axis contributes its nearest site's column, row or grid. A 3-axis table with an interpolated Z blends the grids of the two Z sites around the input; with a discrete Z (a gear, say) it reads the nearest Z site's grid alone. On every axis the input is **clamped to the end sites**: below the first site the first applies, above the last site the last — a table never extrapolates.

<a id="invert"></a>

## Inverting a table

**Invert…** makes a new table that reads the selected one the other way round: from what the table outputs, the input that gives it — the throttle a torque map needs for a wanted torque, the duty a flow table needs for a wanted flow. The new table joins the end of the list, and from then on it is a table like any other: **Change…** opens it, and it can be edited, retyped or removed.

<table>
<tr><th>Control</th><th>Meaning</th></tr>
<tr><td>Read back :</td><td>The input to solve for: X, Y or Z. It becomes an axis
of output values, read from the new table's input; any other axes stay as they
were, so a torque map over RPM and pedal read back along pedal gives pedal
from RPM and torque.</td></tr>
<tr><td>New table's input :</td><td>What the new axis reads: the table's own
output by default, or a channel holding the same quantity — a torque request,
say.</td></tr>
<tr><td>New table's output :</td><td>The new table's output channel, the input
read back. It is pre-named "<i>input</i> from <i>output</i>", and must be a name
no channel and no table has.</td></tr>
<tr><td>New axis's sites :</td><td><b>At this table's values</b> (a 1-axis table
only): the new axis's sites are the table's own values, which makes the inverse
<b>exact</b> — read through each other, the two tables give back what went in,
everywhere between their sites. <b>Evenly spaced</b>: as many sites as you
choose, from and to the values you give (the table's whole range by default);
between them the inverse is a straight line between two exact points.</td></tr>
</table>

Each line of the table along the input solved for — one for each combination of the other axes' sites — must only rise or only fall, or one output would come from two inputs; the dialog says where it turns, and makes nothing. A flat stretch is allowed: for its output the inverse gives its first site, or its last when the line starts with it — the site next to the rest of the line — and the dialog says which. One in the middle of a line leaves the inverse exact on one side of it only. Past the outputs a line reaches, the inverse holds that line's end site, and the dialog says which lines that is. Every such note is shown as the choices change, before **OK**.

> **Note:** A [device script](device-scripts.md) can read a table at inputs of its own with `table()` as well — for a single inverse reading, a script can also search the forward table itself.

## On the unit

A CAN Triple 2.0 from firmware 2.0.12 keeps each table as you see it: every site in its axis's type and every value in the output's. The input is taken into its axis's decimal places to find its sites, and the result out of the output's, so the output reads in the output channel's own units.

Two things can stop a table going to it, and [Check Channels](validation-report.md) says which before a Send:
- **A site its axis's type does not hold** (an error) — for example a site of 300 on an axis kept as a u8, or 12.25 on an axis of one decimal place. Change the site, or the axis's data type or decimal places.
- **A value the output's type does not hold** (a warning) — the table then keeps all its values as floats, so nothing you typed is changed, at four bytes a value. Giving the output channel a type that holds the values (through **Edit Channel…**) saves the room.

A 3-axis table's grids add up quickly — 16 × 16 at 8 Z sites is 2,048 values — and the status bar's Flash figure shows what they take.

Any other unit — a CAN Triple, or a CAN Triple 2.0 before 2.0.12 — runs a 1-axis table of up to 16 sites and a 2-axis table of up to 8 × 8, keeps every number as a float, and runs no 3-axis table. A configuration whose target is one of those units is held to that. One made for a CAN Triple 2.0 on 2.0.12 can still be sent to an older one: each table that fits goes as before, and a larger one, or a 3-axis one, is refused by name before anything is sent.

A **Get** brings the tables back as they were sent. An axis comes back on Default where the unit keeps its input channel's type and it is the axis's own — a channel some calculation or received message writes; an axis whose channel nothing writes comes back in its own type, spelled out, with the same sites.

> **Note:** Configurations saved before tables came in one kind open normally: each **2x16** table becomes a 1-axis table and each **8x8** (or the older **4x4**) a 2-axis one, with their sites, values and interpolation modes intact. Their axes go on **Default** where every site fits the input channel's own type; an axis with a site its channel cannot hold (a quarter of an RPM, say) keeps its sites as floats instead, so no number changes. Nothing needs re-entering, and the next Save writes the file in the current form.

## Output channel name rules
- The name must not be empty and must fit what the target unit keeps of a name: 31 bytes on a CAN Triple, 32 on a CAN Triple 2.0.
- "The output channel must differ from the axis inputs." — a table cannot write a channel it reads.
- No two tables may output to the same channel: "A table already outputs to "X"."
- The name may not collide with an unrelated existing channel, or one of the unit's own: "A channel named "X" already exists. Choose a different name."

> **Note:** Renaming a table's output channel — in **Channel Name:**, or in Edit Custom Channel through **Edit Channel…** — carries references along: anything reading the old name is rewritten when the Tables dialog is closed with OK. A table axis may even be another table's output; the one-pass evaluation rule from [Math Channels](math-channels.md) applies to such chains.

## See also

[Math Channels](math-channels.md) · [User Conditions](conditions.md) · [Constants](constants.md) · [Channels](channels.md) · [Monitoring Live Values](monitor.md) · [CAN Triple 2.0](can-triple-2.md)
