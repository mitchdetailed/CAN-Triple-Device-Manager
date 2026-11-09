# Order &amp; Timing of Operations

Everything the device computes runs from one loop, on two clocks: an **evaluation pass** every 10 ms (100 Hz), and **frame arrival**, which triggers extra work the moment a configured message is received. This page discloses the exact order of both, and how often everything else on the unit runs — so when one channel reads another you can say precisely how old the value is, and when a message transmits you can say precisely when.

Nothing here is configurable; it is how the firmware is built. The order and the timing apply to the whole configuration regardless of size. From firmware 1.0.13 the device does not literally re-run a row whose result cannot have changed — see [what the device skips](#skips) — but every value is exactly what running every row, in the order below, would have produced.

## The evaluation pass — every 10 ms

Each pass executes these stages, always in this order:

<table>
<tr><th>#</th><th>Stage</th><th>What happens</th></tr>
<tr><td>1</td><td>Device channels</td><td>Device OnTime, the per-bus
<a href="channels.md">CAN diagnostics</a>, Bus Load, the MCU health block and
the load block are written first, so everything downstream reads this pass's
values.</td></tr>
<tr><td>2</td><td>Receive timeouts</td><td>Any receive message past its timeout
has its channels set to their default values (where the section asks for
it).</td></tr>
<tr><td>3</td><td><a href="constants.md">Constants</a></td><td>Fixed values
are written to their channels.</td></tr>
<tr><td>4</td><td><a href="tables.md">Lookup tables</a></td><td>In list order
on a CAN Triple 2.0 from firmware 2.0.12; on any other unit the 1-axis tables,
then the 2-axis ones.</td></tr>
<tr><td>5</td><td><a href="math-channels.md">Math channels</a></td><td>All
rows, in row order — <b>Move Up</b> / <b>Move Down</b> in each Calculations
dialog set the order of that dialog's rows.</td></tr>
<tr><td>6</td><td><a href="pid.md">PID controllers</a></td><td>A CAN Triple
2.0 from firmware 2.1.0: every controller, in list order, over the real elapsed
time — on the pass only, never on a received frame's chain.</td></tr>
<tr><td>7</td><td><a href="counters.md">Up/Down counters</a></td><td>Edge
detection and rate steps.</td></tr>
<tr><td>8</td><td><a href="timers.md">Timers</a></td><td>Advance by the real
elapsed time.</td></tr>
<tr><td>9</td><td><a href="integrators.md">Integrators</a></td><td>Accumulate
by the real elapsed time.</td></tr>
<tr><td>10</td><td><a href="conditions.md">User Conditions</a></td><td>All
comparisons, in row order — after everything above, so a condition on a math or
table result sees the value computed this pass. Each condition's
<a href="conditions.md#modes">mode</a> is applied here too: a Set/Reset latch
is set, reset or held, and a Momentary's hold is spent against the elapsed
time.</td></tr>
<tr><td>11</td><td><a href="device-scripts.md">Device script</a></td><td>The
script's <code>on_tick</code> runs last of the calculation stages, within its
per-pass budget, so it sees everything the pass produced and its outputs still
reach the transmit stage below.</td></tr>
<tr><td>12</td><td>Transmit</td><td>Every transmit message whose period has
elapsed is composed from the channel values as they stand now — the freshest
the pass can offer — and queued to its bus. Composition packs every transmitted
channel (and a compound message's identifier selector) into the frame first;
for a <a href="communications.md#crc8">Transmit CRC8</a> message the checksum
is then computed over its configured elements, stamped into its byte last —
after every other byte of the frame is final — and published to its CRC
channel.</td></tr>
</table>

> **Note:** **The condition stage is the one calculation stage whose output does not follow from this pass's channel values alone.** A [User Condition](conditions.md) carries memory: its latched output, the previous pass's Set expression for edge detection, and a Momentary's remaining hold. It used to be pure — same inputs, same output, every pass — and that purity is what let it run from the receive path as freely as from the tick. It still runs from both, but the receive path is told that no time has passed, so a frame can move a latch and cannot shorten a hold. None of that state is persisted: a power cycle, and a configuration being sent, re-arm every condition.

Around the pass, on the same 100 Hz beat: the CAN error state of all three buses is sampled just *before* it (feeding the diagnostics the pass publishes in stage 1), and after it the [Monitor Channels](monitor.md) value stream sends its slice of the channel table (see the rate table below).

## When a frame arrives

Received frames are not held for the next pass — each one is processed on arrival, in this order:
1. **[Message relays](relays.md)** — every relay rule is checked against every received frame, matched or not, and forwards immediately.
2. **Message match** — the first active receive message on that bus with that CAN ID (and matching standard/extended type) wins; the message's timeout window restarts.
3. **Channel decode** — the matched section's channels are extracted and scaled into their values.
4. **Recalculation** — constants, lookup tables, math, counters' edge detection and User Conditions re-run (stages 3–5, 7 and 10 above, in the same order), so anything derived from the received channels updates immediately rather than up to 10 ms later. On a CAN Triple 2.0 from firmware 2.0.3, the timers whose Start or Stop is a **Message Received** or **Message Transmitted** comparison run here too, between the counters and the User Conditions (stage 8). A **was received** comparison naming this message is true on exactly this evaluation, which is why no received frame can be missed however fast they arrive.
5. **Routing** — if the section routes to other buses, the frame is forwarded last, after the recalculation.

> **Note:** **What the device skips (firmware 1.0.13).** A constant, a table, a math row, a counter or a User Condition is re-run when something it reads — a received channel, or the output of another row — actually took a new value; when it reads a message event; or when time itself moves it: a Rate counter, a Rate of change and a Slew limit always, an Exponential moving average once it has started, and a User Condition for as long as it has a Momentary hold to spend or a "for" duration still running. A row that is none of those is left alone, by a received frame and by the 10 ms pass alike, because running it would change nothing. Timers, integrators, PID controllers and the device script are not skipped: they run on every pass. The results are identical to re-running every row every time, which is what earlier firmware did. That is tested rather than assumed: the same random configurations and traffic are run both ways and every channel compared after every frame and every pass. As a backstop the pass also re-runs a rotating slice of rows, so every row is re-run at least twice a second whatever happens. The difference is only in how much a large configuration costs: a frame whose payload repeats the last one, and a pass in which nothing moved, cost almost nothing.

A counter's *edge detection* runs here, told that no time has passed: a frame can step a counter on an edge, and cannot advance a rate-based one. Timers, integrators and PID controllers advance on the 10 ms clock only, because they measure time. Integrators and PID controllers do *not* run here at all. A timer runs here only on a CAN Triple 2.0 from firmware 2.0.3, and only when its Start or Stop is a **Message Received** or **Message Transmitted** comparison; it is told that no time has passed, so the frame can start or stop it but cannot advance it. Any other unit reads such a trigger on the pass alone, after the frame has used its event, so a **Message Received** one never fires there (see [Timers](timers.md#messages-1x)). A Momentary condition's hold measures time in the same way and is likewise spent on the pass alone: the recalculation above is told that no time has passed, so a burst of frames cannot cut a pulse short. The device script's `on_tick` does not run here either: it is a per-pass hook with a per-pass budget, not a per-frame one. All of them pick up the received values on the next pass, at most 10 ms later.

## Reading across the order: the one-pass lag

Within a pass, a reference to something computed at an *earlier* stage (or an earlier row of the same stage) reads the value from *this* pass. A reference to something computed *later* reads the value from the *previous* pass — 10 ms old. The order above is what "earlier" and "later" mean. The cases that matter in practice:

<table>
<tr><th>Reference</th><th>What it reads</th></tr>
<tr><td>Math ← constant, table</td><td>This pass</td></tr>
<tr><td>User Condition ← math, table, counter, timer, integrator</td>
<td>This pass</td></tr>
<tr><td>Table axis ← math channel</td><td>Previous pass (tables run before
math)</td></tr>
<tr><td>Math ← User Condition</td><td>Previous pass</td></tr>
<tr><td>Counter / timer / integrator input ← User Condition</td>
<td>Previous pass</td></tr>
<tr><td>Anything ← script-written channel</td><td>Previous pass (except the
transmit stage, which runs after the script)</td></tr>
<tr><td>Transmit message ← anything</td><td>This pass</td></tr>
</table>

> **Note:** A chain that spans several "backwards" references accumulates one pass of lag per hop. A condition gating a counter whose output feeds a math row read by a table is correct — it just settles over a few passes rather than one. At 100 Hz that is tens of milliseconds, which rarely matters; it only surprises when you expect a multi-stage chain to react within a single pass.

## Transmit timing

Each transmit message runs on its own period — the section's Transmit Rate, 1 to 200 Hz, so periods from 1000 ms down to 5 ms. The transmit scheduler runs on its own 5 ms slots, twice as fast as the evaluation pass, and that is the scheduling resolution: a period is always a whole number of slots. Transmit CRC8 messages schedule identically — the checksum is computed for every frame, whatever the rate.

> **Note:** What a 5 ms message carries: **received** channels are updated the moment their frame arrives, so a fast gateway message forwards fresh data on every transmission. **Calculated** channels (math, counters, timers, tables, scripts) update on the 10 ms evaluation pass, so a 200 Hz message repeats each calculated value at most once — the calculation chain deliberately does not speed up with the scheduler.
- **Messages are phase-spread per bus.** When a configuration is loaded, the transmit messages of each bus are offset within their periods so they come due spread across the period rather than all on the same pass. Ten 10 Hz messages on one bus transmit one per 10 ms across their 100 ms period, not ten back-to-back every 100 ms.
- **Section order is the tie-break.** Messages sharing a bus and a rate are offset in list order, so they go out in the order the [Communications](communications.md) list shows — list order = transmit order.
- **An oversubscribed bus degrades fairly.** If more comes due than the bus can carry, the scan resumes each pass where the queue filled, so the shortfall is shared across the whole table instead of silencing the messages at the end of the list.
- **A missed cycle is dropped, not banked.** When a transmission cannot be sent (bus off, queue full), the message does not accumulate a backlog; the next cycle sends the current channel values. Cyclic data carries the freshest value or nothing.
- **A transmission is recorded for the next pass.** The 5 ms scheduler does not evaluate conditions, so a **was transmitted** comparison sees the frame on the following calculation pass — up to 10 ms later — and any transmissions of one message inside that window collapse into a single event. A 5 ms message manages two per window, and a Batch compound message emits every identifier in one service. Receive is not like this: a **was received** comparison is evaluated by the frame's own pass and sees every frame. See [the message operators](conditions.md#messages).
- **A Triggered message keeps its own phase.** Its [User Condition](conditions.md) is tested in the 5 ms slot whatever the message's rate is, so the trigger is acted on within 5 ms — and the period is then counted from the moment the condition became true rather than from the phase the message was given at load. See [Triggered transmit](communications.md#triggered).

## How often everything runs

<table>
<tr><th>Operation</th><th>Rate / latency</th></tr>
<tr><td>Evaluation pass (stages above)</td><td>Every 10 ms
(100 Hz)</td></tr>
<tr><td>Constants, tables, math, User Conditions</td><td>Every pass,
<em>plus</em> immediately on every matched received frame — from firmware
1.0.13, in both cases only the rows with something to do (see
<a href="#skips">what the device skips</a>)</td></tr>
<tr><td>Counters</td><td>Every pass; edge detection also on every matched
received frame — likewise only the rows with something to do; a Rate counter
runs on every pass</td></tr>
<tr><td>Timers</td><td>Every pass. On a CAN Triple 2.0 from firmware 2.0.3, a
timer whose Start or Stop is a <b>Message Received</b> or <b>Message
Transmitted</b> comparison is also run on every matched received frame, so a
received message starts or stops it on the frame itself; its time still
advances only on the pass</td></tr>
<tr><td>Integrators, PID controllers</td><td>Every pass only</td></tr>
<tr><td>A Momentary condition's hold</td><td>Spent every pass only — a received
frame does not advance it</td></tr>
<tr><td>Message events for a condition's <b>was received</b> /
<b>was transmitted</b></td><td>A receive is seen by the evaluation the frame
itself triggers; a transmit by the next pass, at most 10 ms later</td></tr>
<tr><td>Device script <code>on_tick</code></td><td>Every pass, budgeted (see
<a href="device-scripts.md">Device Scripts</a>)</td></tr>
<tr><td>Message relays, routing</td><td>Immediately, per received
frame</td></tr>
<tr><td>Transmit scheduling</td><td>Checked every 5 ms (its own
200 Hz clock); each message at its configured 1–200 Hz</td></tr>
<tr><td>Transmit CRC8 stamp &amp; publish</td><td>With every transmission of
its message, during composition — channels packed first, checksum stamped
last</td></tr>
<tr><td>Receive timeout check</td><td>Every pass</td></tr>
<tr><td>Device channels (OnTime, diagnostics, MCU health, load)</td><td>Republished
every pass</td></tr>
<tr><td>CPU Load, Loop Time</td><td>Measured over a 1 s window; each pass
republishes the last window</td></tr>
<tr><td>CAN error-state sampling</td><td>Every pass, just before it</td></tr>
<tr><td>Bus Load</td><td>Recomputed over a 1 s window</td></tr>
<tr><td>MCU health sampling (temperature, VDDA)</td><td>Sampled at
10 Hz; each pass republishes the latest sample</td></tr>
<tr><td>Reset reason</td><td>Read once at boot and latched</td></tr>
<tr><td>Bus-off recovery</td><td>Bus stopped on bus-off, restart attempted
every 1 s until it stays up</td></tr>
<tr><td>Monitor Channels (value stream)</td><td>Up to 160 channels per pass,
round-robin — a full refresh of every channel takes one pass for up to 160
channels, and at most 70 ms at the device's 1000-channel limit</td></tr>
<tr><td>CAN Viewer (monitor stream)</td><td>Per frame, as sent or
received</td></tr>
<tr><td>Preserved values written to flash</td><td>Once a minute, only when
changed (see <a href="integrators.md">Integrators</a>)</td></tr>
</table>

> **Note:** The pass is driven by real elapsed time, not by counting visits. If something stalls the loop — a flash erase during Save to Flash is the realistic case — the next pass is told how much time actually passed: timers and integrators advance by the true amount, and transmit periods stretch rather than burst-transmitting a backlog afterwards.

## When there is more traffic than the device can process

Received frames wait in a buffer per bus — about 315 classic frames, which is 50 ms of a saturated 1 Mbit/s bus — until the loop takes them. From firmware 1.0.13 the loop takes at most **16 frames per turn**, one bus after another in rotation, and then services everything else — transmit, the host link, the evaluation pass — before taking more. It also stops early the moment a transmit slot or a pass comes due. So overload has one consequence and only one: **frames are dropped**, from the bus that is sending more than its share, and everything the device does on a clock keeps its timing. Earlier firmware kept taking frames for as long as they kept arriving, and a bus busy enough could starve the rest of the loop entirely.
- **Dropped frames are counted.** [Device CAN*n* Rx Dropped](channels.md) says how many, and **Device CPU Load** and **Device Loop Time** say how close the unit is to dropping any.
- **A configuration being sent does not run until it is saved.** Sending clears the device and writes the new tables one block at a time; from firmware 1.0.13 the engine stays idle from the clear until **Save to Flash** commits the whole configuration, and only then starts. Nothing half-written ever processes a frame — which matters when the buses are live while you send.
- **A watchdog restarts a unit that stops.** If the loop ever fails to come round for 8 seconds the hardware resets the processor, the stored configuration loads, and [Device Last Reset Reason](channels.md) reads *Independent Watchdog*. Nothing in normal operation takes anywhere near that long; it exists so that a fault nobody predicted costs eight seconds rather than a visit to the vehicle.
- **The monitor streams start when this application connects.** A unit with nothing listening on USB spends no time producing Monitor Channels or CAN Viewer data; both start at the first command from a host.

## See also

[Math Channels](math-channels.md) · [User Conditions](conditions.md) · [Messages &amp; Sections](communications.md) · [Message Relays](relays.md) · [Device Scripts](device-scripts.md) · [Monitoring Live Values](monitor.md) · [Channels](channels.md)
