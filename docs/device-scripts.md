# Device Scripts

A **device script** is a small program that runs *on the CAN Triple*, 100 times a second, alongside everything else the configuration does. It reads channels, does arithmetic, remembers values between ticks, and writes channels back. Where a [math channel](math-channels.md) is one expression and a [User Condition](conditions.md) is one comparison, a script is the place for logic that needs several steps and a memory — a state machine, a hysteresis band, a debounce, a staged fan curve.

> **Note:** A device script is **not** the [Lua Console](scripting.md). The console runs on your PC and edits the document in front of you; nothing it does reaches a unit. A device script is part of the configuration and runs on the hardware. They share a language and nothing else.

## Writing one

Choose **Calculations → Device Script…**. The left half is the editor; the right half is the simulator. Press **Compile** (or Ctrl+Enter) to check the script, then **Step** or **Run** to watch it work.
```
-- Persistent values, declared at file scope. They survive across ticks.
local hold = state(0)

function on_tick()
    local temp = sig("Coolant Temp")

    -- Turn the fan on at 96, off at 90 — a 6-degree band, so it does not
    -- chatter around a single threshold.
    if temp > 96 then
        hold = 1
    elseif temp < 90 then
        hold = 0
    end

    setSig("Fan Request", hold)
end
```
`sig("name")` reads a channel and `setSig("name", value)` writes one. Channels are addressed by **name**, exactly as they appear everywhere else in the program — naming a channel that does not exist is a compile error, not a silent read of nothing. `on_tick()` is the hook the device calls; a script without one is refused, since it could never run.

One exception: in a configuration made for the CAN Triple (1.x), `sig()` of a device channel only the CAN Triple 2.0 publishes, such as **Device Script Running**, reads 0, which is what that unit would give, and the editor warns that it does. `setSig()` of one is refused.

## The simulator

The panel on the right is not a model of the device — it *is* the device's script engine, the same code compiled into this program. A tick here and a tick on the unit run the same instructions over the same numbers, so a script that behaves correctly in the simulator behaves correctly on the hardware.
- **Channels** — type a number into any channel to feed it to the script. Channels the script *writes* are highlighted after a tick, so cause and effect are visible at a glance.
- **Persistent state** — the values declared with `state()`, as they stand after the last tick.
- **Step** runs one tick. **Run** runs the number of ticks in the box beside it — 100 ticks is one second of device time — and reports the peak cost and any fault.
- **Reset** puts it back to a fresh power-on: state cleared, initialisers re-run.

## The budget

The device gives every tick a fixed **budget**, and each instruction costs against it — more for the expensive operations (division, square root, `%`, `floor`, `clamp` and `wrap`). A script that exceeds its budget in a single tick is **suspended**: it stops running and does not run again until the configuration is reloaded, the rest of the configuration carries on untouched, and its persistent `state()` values are restored to what they were at the start of the tick. Channels the script had already written that tick keep the values it wrote — treat a suspended script's outputs as stale. The engine and the CAN buses never stall waiting for a script.

That is a safety net, not a design target. After **Run**, the figure under the state table shows the highest cost any of those ticks reached. After **Compile** it shows the straight-line cost with every loop taken zero times — a floor, not a bound. **Step** does not update it. A script sitting near the limit is one input change away from being suspended. If the simulator reports a fault, look for a loop whose end condition depends on something that can grow without bound.

For scale, measured on a device: the fan example above costs **23 of 2000 units — 37 microseconds, or 0.4% of a tick**. A script deliberately written to run away and be killed is stopped inside about a millisecond — a tenth of a tick — either by exhausting the budget or by hitting the device's cycle ceiling, whichever comes first. Ordinary logic does not come close to the limit; if yours does, it is looping.

Not every instruction costs the same, because on the CAN Triple's processor floating-point work is done in software. A divide costs about three times an add, and `sqrt`, `floor`, `ceil`, `round`, `%`, `clamp` and `wrap` cost more still — so the budget charges them more. That is why replacing a divide with a multiply, or hoisting a `sqrt` out of a loop, buys more than it looks like it should.

A **CAN Triple 2.0** does floating-point work in hardware and charges its own, finer-grained costs: a load, a move or a jump costs 1, arithmetic, comparisons and reading or writing a channel 2, `sqrt`, `floor`, `ceil`, `round` and the bitwise operations 3, `wrap` 4 and `%` 5, against a budget of 2000. Its units are about half the size of the CAN Triple's, so the same script costs more of them for about the same time. The unit tells the Device Manager its costs, so when the document's target is a CAN Triple 2.0, the figures under the editor, the disassembly and the simulator all use them, and a script the simulator runs inside the budget runs inside it on the unit.

## The two ways a script can be stopped

There are two limits, and they answer different questions. The simulator can show you the first; only a device can hit the second.

<table>
<tr><th>Reported as</th><th>What it means</th><th>What to do</th></tr>
<tr>
<td><b>Budget</b></td>
<td>The script did too much <em>work</em> in one tick. This is the limit the
simulator enforces too, so a script that trips it on the device trips it on your
desk as well.</td>
<td>Look for a loop whose end condition can grow without bound.</td>
</tr>
<tr>
<td><b>Overrun</b></td>
<td>The script took too long in real <em>time</em>, whatever the budget thought
it was spending. In practice this means <code>wrap</code>, <code>clamp</code> or
<code>%</code> applied across a very wide range of magnitudes — those are far
slower when the two numbers differ by many powers of ten.</td>
<td>Bring the operands closer in magnitude, or do the range reduction with
arithmetic you control.</td>
</tr>
</table>

> **Note:** The simulator cannot reproduce an **Overrun**, and that is the one place its answer is not the device's. It runs on a PC, where the same instructions take a different amount of time — so it tells you exactly what your script will *compute*, and the device tells you what it costs. Every value the simulator shows is the value the unit produces, bit for bit; only the timing is the device's business.

Either way the outcome is the same and nothing else is affected: the script stops and stays stopped until the configuration is reloaded, its `state()` values are put back, any channels it wrote that tick keep what it wrote, the rest of the configuration keeps running, and the reason is readable from the device. On a CAN Triple 2.0 from firmware 2.1.0 the device channel **Device Script Running** goes to 0, so the configuration can act on it — see [Knowing the script is running](#running). A closed loop that must never stop belongs in a [PID controller](pid.md), which the unit runs without a budget.

## What the language has

Device scripts are a **subset of Lua**. The syntax is Lua's, checked by a real Lua parser, so an ordinary typo produces an ordinary Lua error message with a line number.

<table>
<tr><th>Available</th><th>Notes</th></tr>
<tr><td>Local variables, assignment</td><td><code>local x = 1</code></td></tr>
<tr><td>Arithmetic <code>+ - * / // %</code></td><td>All values are numbers; <code>//</code> divides and rounds down</td></tr>
<tr><td>Bitwise <code>&amp; | ~ &lt;&lt; &gt;&gt;</code></td><td>Whole numbers; a shift is by a constant from 0 to 31 — see <a href="#bitwise">Bitwise operators</a></td></tr>
<tr><td>Comparison <code>&lt; &lt;= &gt; &gt;= == ~=</code></td><td>Yield 1 or 0</td></tr>
<tr><td><code>and</code> <code>or</code> <code>not</code></td><td>Yield 1 or 0; they do <em>not</em> short-circuit, unless the right side calls one of your functions</td></tr>
<tr><td>Functions of your own</td><td><code>local function name(a, b) … end</code>, at the top level, above the code that calls them — see <a href="#functions">Functions</a></td></tr>
<tr><td><code>if</code> / <code>elseif</code> / <code>else</code></td><td></td></tr>
<tr><td><code>while</code>, numeric <code>for</code>, <code>break</code></td><td>A <code>for</code> step must be constant</td></tr>
<tr><td><code>abs min max floor ceil round sqrt</code></td><td></td></tr>
<tr><td><code>clamp(x,lo,hi)</code> <code>lerp(a,b,t)</code></td><td></td></tr>
<tr><td><code>select(c,a,b)</code> <code>wrap(x,lo,hi)</code></td><td><code>select</code> returns <code>a</code> when <code>c</code> is greater than zero — not merely non-zero</td></tr>
<tr><td><code>sig(name)</code> <code>setSig(name, v)</code></td><td>Channel read and write</td></tr>
<tr><td><code>state(initial)</code></td><td>File scope only; a value that survives ticks</td></tr>
<tr><td><code>buffer(name)</code> <code>message(name)</code> and the frame
functions</td><td>File scope only; whole CAN frames, on a CAN Triple 2.0 — see
<a href="#frames">Reading and sending CAN frames</a></td></tr>
<tr><td><code>table(name, x[, y[, z]])</code></td><td>A lookup table read at inputs
of your own, on a CAN Triple 2.0 from firmware 2.1.0 — see
<a href="#tables">Reading a lookup table</a></td></tr>
</table>

Truth is numeric, and the two forms test it differently: `and`, `or` and `not` treat a value as true only when it is greater than zero, while `if` and `while` take any non-zero value as true. For `x = -1`, `if x then` takes the branch but `x and 1` yields 0.

Arithmetic never faults; an out-of-domain case produces a defined value instead: `a / 0`, `a // 0` and `a % 0` yield 0, `sqrt` of a negative yields 0, `clamp(x, lo, hi)` returns `x` unchanged when `hi <= lo`, and `wrap(x, lo, hi)` returns a value in `[lo, hi)` — the high bound itself is never produced.

One operator differs from Lua's: `%` keeps the sign of the number being divided, so `-1 % 3` is −1 here where Lua gives 2. With operands that are not negative the two agree.

The language also accepts `neg(x)` (unary minus as a function), a bare `return`, `do`…`end` blocks, the literals `true`, `false` and `nil`, hexadecimal number literals, and a negative `for` step.

<a id="bitwise"></a>

### Bitwise operators

`&` (and), `|` (or), `~` between two values (exclusive or) and `~` before one (not) work on whole numbers held in 32 bits: `0xF0 | 0x0F` is 255 and `~0` is −1. A fraction is cut off first (`5.9 & 3` is 1), and a number beyond ±2,147,483,647 is held at that limit.

`<<` and `>>` shift by a whole number from 0 to 31 written in the script — `x << 8`, not `x << n`. `x << n` is `x` times 2^n, and `x >> n` is `x` divided by 2^n and rounded down, so `0x1234 >> 8` is 0x12. A negative number keeps its sign: `-8 >> 1` is −4.

They bind as they do in Lua, which is not how they bind in C: tightest `* / // %`, then `+ -`, then the shifts, then `&`, `~` and `|`, and only then the comparisons, `and` and `or`. So `x & 0x80 ~= 0` means `(x & 0x80) ~= 0`, and `hi << 8 | lo` packs two bytes without parentheses.

<a id="functions"></a>

### Functions

A script can define functions of its own at the top level, beside `on_tick`, and call them from it or from each other:
```
local function scaled(x, k)
    return x * k + 40
end

function on_tick()
    setSig("Oil Temp Out", scaled(sig("Oil Temp Raw"), 0.5))
end
```
`local function` and `function` mean the same here. A function takes the arguments it names — exactly that many — and returns one value, or 0 when it returns nothing. It sees its parameters, its own locals, and the `state()` values, buffers, messages and functions declared *above* it, but never the locals of the code that calls it. Assigning to a parameter changes only the function's copy.

The device has no call instruction, so a function is compiled into every place it is called. That makes a call free at run time — no jump, no stack — and brings three rules: a function must be defined above the code that calls it; it cannot call itself, directly or not (use a loop); and each call adds a copy of the function to the script, which counts against its 1024 instructions. A function nothing calls is still checked, and named in a warning.

Because a function can set a channel, update a `state()` value or send a frame, `and` and `or` behave as Lua's do when their right side calls one: `a and f()` calls `f` only when `a` holds, and `a or f()` only when it does not.

Fixed limits: at most **64** local variables, at most **64** `state()` values, and a compiled script of at most **1024 instructions** (8 KB of bytecode). Exceeding any of them is a compile error that names the limit.

Deliberately absent: Lua's own tables (`{}`; a lookup table of the configuration is read with [`table()`](#tables)), strings as values, closures, recursion, functions as values, varargs, `goto`, `repeat`, `#`, string concatenation, and the trigonometric and exponential functions (`sin`, `cos`, `exp`, `log`, `^`). Most produce a compile error that names the exclusion and says why; a few — Lua's tables, `goto` and `repeat` — are simply not part of the grammar, so the message is a plain parse error such as "expected a value" or "'repeat' is not declared".

> **Note:** The trigonometric functions are excluded for a specific reason. The IEEE-754 standard does not require them to be rounded identically on every machine, so the same script could differ by the smallest representable amount between your PC and the device — and a comparison sitting on that difference would branch the other way. Leaving them out is what lets the simulator's answer be trusted as the device's answer rather than an approximation of it.

<a id="frames"></a>

## Reading and sending CAN frames

On a **CAN Triple 2.0 with firmware 2.0.12 or later**, a script can work with whole CAN frames as well as channels: read every frame of a receive message byte by byte, and fill in and send a transmit message. Both are messages you have defined in [Communications](communications.md), named as they are there.
```
-- A buffer linked to a receive message: up to 8 of its frames, held for the script.
local keypad = buffer("Keypad Status", 8)
-- A transmit message the script fills in and sends.
local reply = message("Keypad Reply")

function on_tick()
    while count(keypad) > 0 do         -- frames waiting
        local cmd  = byte(keypad, 0)       -- the oldest frame's byte 0
        local node = bits(keypad, 8, 7)    -- its bits 8 to 14
        if cmd == 0x40 then
            setByte(reply, 0, 0x43)
            setByte(reply, 1, byte(keypad, 1))
            setSig("Reply Node", node)     -- a channel the reply carries
            send(reply)
        end
        pop(keypad)                        -- the next frame becomes the oldest
    end
end
```
### Buffers

`local keypad = buffer("message")`, at file scope, links a **receive** message. Every frame of it is caught the moment it arrives and held, oldest first, until the script pops it. The script itself still runs 100 times a second; the buffer is what lets it see every frame, however quickly they come. A buffer holds **8** frames unless you give a number, up to **32**: `buffer("Keypad Status", 16)`. When it is full, the oldest frame is dropped to make room for the newest, and counted.

<table>
<tr><th>Function</th><th>Value</th></tr>
<tr><td><code>count(b)</code></td><td>Frames waiting</td></tr>
<tr><td><code>byte(b, i)</code></td><td>Byte <code>i</code> of the oldest frame,
0 to 255 — 0 past its end, or with no frame waiting</td></tr>
<tr><td><code>bits(b, start, length)</code></td><td>A field of the oldest frame,
Intel byte order</td></tr>
<tr><td><code>bitsm(b, start, length)</code></td><td>The same, Motorola byte
order</td></tr>
<tr><td><code>sbits</code>, <code>sbitsm</code></td><td>The same, read as signed
(two's complement)</td></tr>
<tr><td><code>id(b)</code></td><td>The oldest frame's identifier</td></tr>
<tr><td><code>length(b)</code></td><td>The oldest frame's length in bytes</td></tr>
<tr><td><code>lost(b)</code></td><td>Frames dropped because the buffer was full,
since the configuration loaded</td></tr>
<tr><td><code>pop(b)</code></td><td>A statement: drops the oldest frame, so the
next one is read</td></tr>
</table>

Fields are numbered as [Communications](communications.md) numbers them: the start bit is the field's **least significant** bit, and bit *S* is bit *S* mod 8 of byte *S* ÷ 8 (the DBC convention). From there an Intel field climbs into the next byte and a Motorola field into the previous one. The start and the length (1 to 32 bits) must be numbers written in the script, and the field must lie inside the message's bytes; otherwise the compile fails and says where it falls.

### Sending

`local reply = message("message")`, at file scope, links a **transmit** message the script fills in and sends.

<table>
<tr><th>Statement</th><th>What it does</th></tr>
<tr><td><code>setByte(m, i, v)</code></td><td>Sets byte <code>i</code></td></tr>
<tr><td><code>setBits(m, start, length, v)</code></td><td>Sets a field, Intel
byte order</td></tr>
<tr><td><code>setBitsm(m, start, length, v)</code></td><td>Sets a field, Motorola
byte order</td></tr>
<tr><td><code>clear(m)</code></td><td>Sets every byte back to 0</td></tr>
<tr><td><code>send(m)</code></td><td>Sends the message now. As a value it is 1
when the message was queued and 0 when not</td></tr>
</table>

The bytes you set **stay set** from one tick to the next until you change them or `clear()` them, so constant bytes need setting only once. `send()` builds the frame exactly as the device always builds that message — its own channels packed in, its compound identifiers and its CRC8 as well — but over the bytes the script set instead of zeros. Where one of the message's channels and a byte you set overlap, **the channel wins**; so a value can go out either way, as a channel the message carries (with `setSig`) or as raw bytes. The frame is queued on its bus at once.

A value written is rounded to the nearest whole number and its low bits are used, in two's complement, as C does it: `setByte(reply, 0, 300)` writes 44, and `setByte(reply, 0, -1)` writes 255 (0xFF). Use `clamp()` first when a value should stop at the edge of its field instead.

A message the script sends usually wants **Transmission: Device Script** in Communications, so that it goes out *only* when sent — see [Sent by the device script](communications.md#script-sent). A message on its own schedule can be sent by the script too, in between.

### Limits and costs
- At most **16** linked messages, buffers of 1 to 32 frames, and **8 KB** of buffer memory in all. That memory comes out of the configuration's working memory and is counted there, with everything else.
- A tick's sends may queue at most **8** frames. A compound message's send queues one frame per identifier. Past that, `send()` returns 0 and sends nothing; the next tick may send again.
- The frame functions cost 2 or 3 budget units each, and `send()` 32, which pays for building the frame.
- Where two buses each have a message of the name, give the bus first: `buffer(2, "Keypad Status")`, `message(1, "Reply")`.
- A UDS request's messages cannot be linked: their frames belong to the request's transport.

> **Note:** A script that uses frames is compiled to **bytecode version 2**, which only a CAN Triple 2.0 from firmware 2.0.12 runs; on any other target `buffer()` and `message()` are a compile error that says so. A script that does not use them compiles exactly as it always did and runs on every unit. If a script is suspended part-way through a tick, the frames it had popped stay popped, the bytes it had set stay set, the frames it had sent have gone, and its buffers stop filling.

### In the simulator

A script that links messages gets a **Frames** panel under the state table, with a row for each buffer. Type the bytes of a frame into its row in hex (`40 05 00`) and press **Add Frame** to put it in once, as if it had just arrived, or tick **Each tick** to feed it before every tick — which is how a message arriving at 100 Hz is simulated. **Held** and **Lost** show the buffer after each tick. **Sent** lists every `send()` with the bytes the script had set and, after a **+**, the values the message's own channels held at that moment (`+ Reply Node = 5`): on the unit those channels are packed over the bytes, with the message's compound identifiers and CRC8, as the frame is built. The simulator lists the values rather than packing them. The Disassembly tab lists the links as L0, L1… and the frame instructions by the functions they came from.

<a id="tables"></a>

## Reading a lookup table

A script can read any of the configuration's [lookup tables](tables.md) at inputs of its own choosing, where the table itself reads its axis channels — a correction looked up at a value the script worked out, a torque map read at a requested torque's pedal, or searched for the input that gives a wanted output:
```
function on_tick()
    local rpm = sig("Engine RPM")
    -- a 1-axis table: one input
    local limit = table("Torque Limit", rpm)
    -- a 2-axis table at a pedal of the script's own
    local want = table("Torque Request", rpm, sig("Cruise Pedal"))
    setSig("Torque Out", min(want, limit))
end
```
A table is named by its **output channel**, as the Tables dialog lists it (capitals do not matter), and takes one input for each axis: X, then Y, then Z. The answer is the one the table itself would give for those inputs — the same arithmetic, to the bit, in the simulator and on the unit — and the table's own output channel is left alone. A table that is switched off is not there to read: the name is a compile error, as is the wrong number of inputs.
- `table()` costs **8** budget units.
- A script that reads a table is compiled to **bytecode version 3**, which a CAN Triple 2.0 from firmware 2.1.0 runs; on any other target `table()` is a compile error that says so. A script that does not use it compiles as it always did.
- The simulator reads the tables as the unit holds them, so a reading in the simulator is the unit's.

<a id="running"></a>

## Knowing the script is running

The device channel **Device Script Running** (a CAN Triple 2.0 from firmware 2.1.0) is 1 while a script is loaded and running, and 0 when there is none or once a budget or overrun fault has stopped it. A [User Condition](conditions.md) on it can put whatever the script drives to safe values — a condition that is true while the channel is 0, and a [SELECT](math-channels.md) or a transmit that switches to a fixed value on it — so a stopped script never leaves an output at whatever it last wrote. The CAN Triple (1.x) does not publish it, so a configuration made for that unit does not offer it: there it would read 0 all the time.

## How a script is stored and sent

The script is part of the configuration. A script you wrote saves in the `.ct3` file as **source** and is compiled to bytecode when you send it; a script [read back off a device](#retrieved) has no source, so the file carries the compiled image instead. A document describes its script one way or the other, never both.
- **Send Configuration** compiles the script and writes it with everything else. A script that does not compile blocks the send, with the reason — the device is never left running an old script against new tables. A retained compiled image is sent exactly as it came back, and is refused before anything is erased if it has been damaged since.
- **Get Configuration** reads the device's stored script back like any other table.
- Sending a configuration with *no* script **removes** any script already on the device.

<a id="retrieved"></a>

## Reading a script back off a device

**Get Configuration** brings the script back with everything else — as **compiled bytecode**, which is what the device stores. Sending that document back puts the same script on a unit **byte for byte**. Nothing is re-compiled, re-numbered or re-encoded on the way through, so a script survives being read out of one unit and written into another unchanged.

What a Get cannot bring back is the **Lua**. Bytecode does not turn back into source — the names, the structure and the comments were gone the moment it was compiled. So a document read off a device holds a working script and no text for it, and the Script Editor says so rather than opening on an empty box:
- A banner at the top states what the document is carrying and that there is no source for it.
- The **Disassembly** tab lists the script as instructions — index, operation, operands, and the budget cost of each — with the instruction count measured against the device's ceiling of 1024. The line `on_tick` starts at is marked. It is a *view*: there is no way to edit it, and no assembler behind it.
- The editor itself is read-only, and **Compile**, **Load Script…** and **Save Script…** are off, because there is no source for any of them to work on.
- To write Lua instead, press **Replace With a Lua Script…**. It asks first, and it is the only thing in the dialog that discards the compiled image. Pressing OK on a document you have not deliberately taken over changes nothing.

> **Warning:** **Keep your source anyway.** A retrieved script can be sent back, listed and copied to another unit, but it can never be read as Lua or edited a line at a time — *only replaced whole*. The `.ct3` it was written in, or a `.lua` saved with **Save Script…**, is still the only copy you can change.

> **Note:** If a device answers with something that is not a valid script image — a mangled transfer, a truncated file — nothing is kept, and the Get says which check failed. That is deliberate: an unusable image stored in the document would be refused at the next Send, which happens *after* the device has been erased.

## Keeping scripts as files

The script lives in the configuration, but two buttons at the right of the editor's control row move it to and from a plain `.lua` file:
- **Save Script…** writes what is in the editor to a file. Use it to keep a library of scripts, to share one, or simply to have a copy that does not depend on the `.ct3`.
- **Load Script…** replaces what is in the editor with a file's contents, and compiles it straight away so any error shows up now rather than at Send. It asks first if that would discard unsaved changes.

Loading a script does *not* tie the document to that file — the script is copied in, and from then on it belongs to the configuration like any other setting. Saving again after editing is up to you.

## The worked examples

The program installs twelve complete, working scripts in the **examples** folder beside it. Open any of them with **Load Script…**. Each one starts with a comment block saying what it does, which channels it expects, and which constants are meant to be tuned; the channel names are ordinary ones like "Coolant Temp", so adapt them to whatever your configuration actually calls things.

<table>
<tr><th>File</th><th>What it shows</th></tr>
<tr><td><code>fan-hysteresis.lua</code></td><td>A two-stage fan with separate on
and off thresholds, so a temperature sitting between them cannot chatter the
relay.</td></tr>
<tr><td><code>rolling-counter.lua</code></td><td>An alive counter that wraps
0-15, plus detecting a <em>received</em> counter that has stopped
changing.</td></tr>
<tr><td><code>crc8-bitwise.lua</code></td><td>A CRC8 over an eight-byte message
with the bitwise operators and a function of the script's own: the textbook
loop, the whole message in one tick.</td></tr>
<tr><td><code>crc8-can-message.lua</code></td><td>The same CRC8 written before
scripts had bitwise operators — worth reading for how it splits the work across
two ticks and latches the message so the checksum describes one moment.</td></tr>
<tr><td><code>gear-from-ratio.lua</code></td><td>Gear from engine speed over road
speed, including guarding the division at a standstill.</td></tr>
<tr><td><code>smoothing-filter.lua</code></td><td>An exponential moving average
for a noisy sensor, seeded from the first reading so it does not ramp up from
zero at power-on.</td></tr>
<tr><td><code>slew-rate-limiter.lua</code></td><td>Limiting how fast a commanded
output may change, in units per second.</td></tr>
<tr><td><code>debounce-input.lua</code></td><td>Ignoring a switch until it has
held the same value for several ticks.</td></tr>
<tr><td><code>peak-hold-decay.lua</code></td><td>A peak that jumps instantly and
decays slowly, alongside a session peak that never decays.</td></tr>
<tr><td><code>latching-fault.lua</code></td><td>A warning that latches after a
condition persists, and clears only on a deliberate reset.</td></tr>
<tr><td><code>run-timer.lua</code></td><td>Accumulating running hours, and why
the total lives only in <code>state()</code>.</td></tr>
<tr><td><code>keypad-reply.lua</code></td><td>Answering every frame of a request
message with a reply the script builds and sends — <a href="#frames">frame
buffers</a>, so a CAN Triple 2.0 on firmware 2.0.12 or later.</td></tr>
</table>

All twelve compile and run inside the tick budget of both units — that is checked automatically whenever the program is built, against the same compiler and the same virtual machine the device uses, with each unit's own costs.

## See also
- [Math Channels](math-channels.md) — for a single expression
- [User Conditions](conditions.md) — for a single comparison
- [Tables](tables.md) — for a curve or a map
- [Lua Console](scripting.md) — scripting the *document*, on your PC
