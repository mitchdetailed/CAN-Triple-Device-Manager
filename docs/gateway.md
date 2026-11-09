# Gateway Functions

A **CAN Triple 2.0 with firmware 2.1.0 or later** does more with a message than receive it or send it on a rate. It can send a message when what it carries changes, when something happens, or as the answer to a frame it received; stamp an alive counter and a checksum of several kinds; receive a whole range of identifiers through one message; go quiet with the vehicle; and answer a scan tool as an ECU would. This page covers each of them.

Every one is a setting of a message in [Communications](communications.md), or of a bus. On a target that cannot run it, the control is greyed out and its tooltip says what the target lacks. A configuration that uses none of them is the configuration it always was, and runs on every firmware.

<a id="tx-modes"></a>

## When a transmit message is sent

A transmit message's **Parameters** tab chooses how it is sent. The first three are the long-standing ones; the next four are new with 2.1.0.

<table>
<tr><th>Choice</th><th>Sent</th><th>Its settings</th></tr>
<tr><td><b>Cyclic</b></td><td>On its Transmit Rate, always.</td><td>Transmit Rate</td></tr>
<tr><td><b>Triggered</b></td><td>On its Transmit Rate while a User Condition
holds — see <a href="communications.md#triggered">Triggered transmit</a>.</td>
<td>Transmit Rate, the condition</td></tr>
<tr><td><b>Device Script</b></td><td>Only when the device script sends it — see
<a href="communications.md#script-sent">Sent by the device script</a>.</td><td>—</td></tr>
<tr><td><b>On Change</b></td><td>When what its frames carry changes, no sooner
than its Least Gap after the last one; and on its rate as well, whatever they
carry, while <b>Heartbeat</b> is ticked.</td><td>Least Gap, Heartbeat (the
rate)</td></tr>
<tr><td><b>On Event</b></td><td>When a User Condition becomes true: its
<b>Frames</b> frames, a <b>Frame Gap</b> apart, and nothing more until the
condition has been false and becomes true again.</td><td>the condition, Frames,
Frame Gap</td></tr>
<tr><td><b>On Receipt</b></td><td>At once, each time a frame of the chosen
<b>Received Message</b> arrives: its bytes as received, with this message's own
channels packed over them, on this message's bus and identifier. A frame that
arrives within the Least Gap of the last one sent is not passed on.
<b>Keep its length</b> sends the received frame's length rather than this
message's.</td><td>Received Message, Least Gap, Keep its length</td></tr>
<tr><td><b>On Request</b></td><td>As an ECU's answer to a diagnostic request,
and never otherwise — see <a href="#answers">Answering diagnostic
requests</a>.</td><td>the Diagnostic Answer group</td></tr>
</table>

**On Change** is what a dashboard wants from a slow-moving value: nothing on the bus while the value stands still, a frame as soon as it moves, and (with Heartbeat) a frame every so often anyway, so that a receiver which times a message out still hears it. **On Receipt** is the gateway's rewrite: a frame comes in on one bus and goes out, at once, on another — with some of its bytes changed, under a different identifier, or both.

<a id="period"></a>

### Any transmit period

The **Transmit Rate** box takes a rate or a period, typed or chosen: `50 Hz`, `12.5 Hz`, `40 ms`, anywhere from 5 ms to 65,535 ms. The unit runs its transmit slots every 5 ms, so a period that is not a multiple of 5 ms is kept on average. This works on a CAN Triple too.

<a id="counter"></a>

## Alive counters

A transmit message's **Alive Counter** tab gives every frame a rolling counter, which a receiver checks to know each frame is a new one: tick **An alive counter in every frame**, and set
- **Start Bit** and **Length** — where it is, numbered as a channel's start bit is, in the message's byte order; 1 to 16 bits;
- **Minimum**, **Maximum** and **Step** — it counts from the minimum to the maximum by the step, then starts again. A maximum below the minimum means the field's whole range;
- a channel, optionally, told each value as it is sent.

The counter is written after the channels and before the checksum, so a [checksum](#checksum) covers it. A frame that replaces one still waiting to go keeps that frame's count, so a receiver never sees a number skipped.

<a id="id-mask"></a>

## Receiving a range of identifiers

A receive message's **Identifier Mask** takes in every frame whose identifier matches its Base Address in the bits where the mask has a 1 — wherever no receive message has that identifier exactly. The identifier's other bits, gathered from low to high, can be told to a channel (the **matched identifier**) before the frame's channels are worked out.

The usual use is J1939: mask `0x03FFFF00` receives a parameter group from any source address, and the channel says which source sent it.

<a id="checksum"></a>

## Checksums

A [Transmit CRC8](communications.md#crc8) message's checksum is no longer only a CRC-8. Its **Checksum** group chooses the **Algorithm**:
- **CRC**, 8 or 16 bits wide: the polynomial, Initial Value, Final XOR and reflections as before, each up to 16 bits;
- **Sum** or **XOR** of the elements' bytes, 4 to 16 bits wide, of whole bytes or of their **Nibbles**, and optionally **Negate**d (two's complement), as many manufacturers' simple checks are.

The checksum can sit anywhere: its **Byte** and the **Bit** of that byte its least significant bit is in, in the message's byte order, so a 4-bit checksum can share a byte with a 4-bit counter. Two more elements join the list: the frame's **Length**, and a **Data ID** — one of the sixteen **Data IDs** chosen by the frame's 4-bit counter, as AUTOSAR's E2E profile 2 has it.

<a id="sleep"></a>

## Vehicle sleep

A parked vehicle's network goes quiet, and a unit that keeps sending its own frames keeps it awake and flattens the battery. Each bus's options in Communications have **Vehicle Sleep**: *Not watched*, or how many seconds of quiet mean the vehicle is asleep. A bus that has received nothing for that long is quiet — and one that has never received anything counts as quiet. While every watched bus is quiet the unit is **asleep**:
- it sends none of its *own* traffic — no cyclic, triggered, On Change or On Event messages, no UDS requests;
- what it passes on carries on: relays, routing, On Receipt and the device script's sends, because those happen only when something arrives.

The first frame on a watched bus wakes it. The channels **Device Asleep** (1 while asleep) and **Device CAN1/2/3 Idle Time** (seconds since the bus last received) show it working, and the [event log](online.md#event-log) records each sleep and wake.

<a id="fd-classic"></a>

## CAN FD frames and classic buses

A frame of more than eight bytes can only travel on a bus running CAN FD. One that would leave on a classic bus — a relay, a route or a forward from an FD bus is how one gets there — is **dropped and counted** in that bus's **Device CAN*n* Tx Dropped**, rather than sent as a classic frame of its first eight bytes, which no classic node would read correctly. Check Channels warns of every relay, route or forward that can do it.

<a id="answers"></a>

## Answering diagnostic requests

A transmit message set to **On Request** is an ECU's answer. Its **Diagnostic Answer** group says what it answers:
- **Request ID** — the address the request arrives on, the ECU's own (physical) one: 0x7E0 for an engine, or 0x18DA10F1 in 29 bits;
- **Functional ID** — ticked, the address every ECU listens on is answered too: 0x7DF, or 0x18DB33F1;
- **Request** — what a request must be, exactly, in hex, the service first: `01 0C` asks for engine speed, `22 F1 90` reads a data identifier. One to seven bytes, a single frame;
- **Answer Begins** — the answer's fixed bytes, before its channels: `41 0C` for `01 0C`. **Usual** fills in the usual positive answer, the service plus 0x40 then the rest of the request;
- **Padding** — the byte each frame is padded to eight with, or none;
- **Answers Channel** — optional, counted up by one at every answer.

The message's **Answer ID** (where its Base Address usually is) is the identifier it answers on — 0x7E8 for a request on 0x7E0 — and its **Channel Bytes** the bytes of channels after the fixed ones, packed as any transmit message's are. An answer of up to seven bytes goes in one frame; a longer one, a VIN for instance, goes in consecutive frames under the tester's flow control, one long answer at a time on each bus.

<a id="obd"></a>

### OBD-II

**OBD-II…**, beside Import DBC… in Communications, builds the answers a scan tool, a phone app or an OBD gauge asks for, as if the unit were the vehicle's engine ECU:
- the **Mode 01 PIDs** you give a channel — engine speed (0C), coolant temperature (05), vehicle speed (0D) and others, each scaled as the standard says, from a channel in the unit the table shows;
- the "PIDs supported" answers, worked out from the PIDs given;
- optionally **Monitor status** (01 01) with no warning lamp and no codes; **No trouble codes** (03, 07) and clearing them (04); the **VIN** (09 02); and an **ECU name** (09 0A).

Choose the bus, 11- or 29-bit identifiers and which ECU the unit is (0, the engine, answers on 0x7E8). The answers arrive in the bus's list as ordinary On Request messages named *OBD …*, to edit or remove like any other. Check Channels warns when the "PIDs supported" answers no longer match the PIDs that are answered.

<a id="uds-channels"></a>

## Live data in UDS requests

A [UDS request](communications.md#uds)'s **Request Channels** are packed over the request's bytes each time it goes, laid out as a transmit message's channels are over its frame: the value a `2E` writes, or a key a `27` sends, comes from a channel rather than being fixed in the request. Add… picks a channel and where it goes.

## Maths with a memory

Five [Math Channel](math-channels.md) operations remember their last value: **Rate of change**, **Slew limit**, **Hold**, **Peak hold** and **Trough hold**. See [Operations with a memory](math-channels.md#memory).

## Closed loops, tables and the script

The same firmware runs [PID controllers](pid.md) — **Calculations → PID Controllers…**, a loop holding a measured channel at its setpoint every 10 ms, with anti-windup, a smoothed derivative, a feed-forward, an enable that does not jump the output, and gains that can come from a table. A [device script](device-scripts.md#tables) can read any lookup table at inputs of its own with `table()`, and the device channel **Device Script Running** tells a User Condition when a script has stopped, so the outputs it drives can go to safe values. The Tables dialog's [Invert…](tables.md#invert) makes the table that reads another the other way round.

## Room

The options each message uses, the counters' and the rates' memories, each PID controller's state, and each bus's buffer for long diagnostic answers come out of the unit's memory beside everything else; [How much it holds](can-triple-2.md#room) and Check Channels count them.

## See also
- [Communications: Messages &amp; Sections](communications.md)
- [The CAN Triple 2.0](can-triple-2.md)
- [The event log](online.md#event-log)
- [Exporting a DBC](dbc-import.md#export)
