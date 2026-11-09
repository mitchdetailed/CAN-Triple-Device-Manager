# PID Controllers

A PID controller is a closed loop the unit runs itself: it drives an output channel so that a *measured* channel follows a *setpoint* — a wastegate duty that holds boost at its target, an idle valve that holds idle speed, a fan duty that holds a temperature. Each one is worked out on every 10 ms pass of the calculation, after the [math channels](math-channels.md), by the unit's own engine: it is never charged against the device script's budget and never stopped, as a [device script](device-scripts.md) can be.
```
  e      = setpoint − measured            (0 while |e| ≤ the deadband)
  output = feed-forward + Kp·e + I + Kd·d   held to the output limits
  I     += Ki·e·dt                           held to the integral limits
  d      = the rate of change of the measured channel, negated
           (or of e), smoothed
```
*dt* is each pass's own elapsed time, in seconds, so a pass that runs late adds what its time is worth. PID controllers need a **CAN Triple 2.0 on firmware 2.1.0** or later; on any other target the menu item says so.

To edit them, choose **Calculations → PID Controllers…**. The dialog lists every controller with columns **#**, **Active**, **Output**, **Measured**, **Setpoint**, **Kp**, **Ki**, **Kd** and **Output limits**. Use **Add…**, **Change…** (or double-click a row), **↑ Move Up** / **↓ Move Down** and **Remove**. Changes are written into the configuration only when you close the dialog with **OK**; **Cancel** discards them.

## To add a PID controller
1. Choose **Calculations → PID Controllers…** and click **Add…**. The **PID Controller** editor opens.
2. Under **Loop**, select the **Measured channel :** — what the output moves, read back from the vehicle — and give the **Setpoint :** as a value or a channel.
3. Under **Gains**, set **Kp**, **Ki** and **Kd**. The line under the setpoint spells the loop out with your channels and numbers in it.
4. Under **Limits**, set the output's minimum and maximum to what the actuator can do.
5. Under **Output**, select or create the **Output Channel :**, tick **Active** and click **OK**.

## PID controller settings

<table>
<tr><th>Group</th><th>Control</th><th>Meaning</th></tr>
<tr><td>Loop</td><td>Measured channel :</td><td>The process value the loop
closes on. It cannot be the output channel: measure what the output moves.</td></tr>
<tr><td>Loop</td><td>Setpoint : (Value / Channel)</td><td>Where the measured
channel is to be: a fixed value, or a channel — a table's output, a math
channel, a value a script works out.</td></tr>
<tr><td>Gains</td><td>Kp :</td><td>Proportional gain: output units for each
unit of error.</td></tr>
<tr><td>Gains</td><td>Ki :</td><td>Integral gain: output units each second for
each unit of error. It removes the error the proportional part leaves.</td></tr>
<tr><td>Gains</td><td>Kd :</td><td>Derivative gain: output units for each unit
of error per second of change. It damps an overshoot.</td></tr>
<tr><td>Gains</td><td>Value / Channel</td><td>Each gain is a fixed value or a
channel — <em>gain scheduling</em>: a 1-axis <a href="tables.md">table</a>
over RPM gives a gain for each speed, and the controller reads it every pass.
Negative gains make a <em>reverse-acting</em> loop (more output, lower
measurement, as a fan cools); give all three the same sign.</td></tr>
<tr><td>Limits</td><td>Output minimum : / Output maximum :</td><td>The output is
held to these. A maximum that does not exceed the minimum does not
limit.</td></tr>
<tr><td>Limits</td><td>Integral minimum : / Integral maximum :</td><td>Limits of
the integral's own, in output units, on top of the anti-windup below. The same
rule: a maximum that does not exceed the minimum does not limit.</td></tr>
<tr><td>Derivative</td><td>Smoothing :</td><td>The derivative is smoothed as an
exponential moving average with this time constant, in seconds; 0 smooths
nothing. Noise on the measured channel reaches the output multiplied by Kd, so a
few passes (0.02–0.05 s) usually helps.</td></tr>
<tr><td>Derivative</td><td>Rate of change : (Of the measured channel / Of the
error)</td><td>Of the measured channel (the default), a change of setpoint
does not kick the output; of the error, it does.</td></tr>
<tr><td>Derivative</td><td>Deadband :</td><td>An error no larger than this counts
as none, so the output stops chasing noise around the setpoint. Outside it the
whole error counts.</td></tr>
<tr><td>Control</td><td>Feed-forward channel :</td><td>Added to the output —
what the output should be at this operating point, usually from a table, so the
loop only corrects what the table misses. Empty: none.</td></tr>
<tr><td>Control</td><td>Enable while channel :</td><td>The loop runs while this
channel is above 0 (a <a href="conditions.md">User Condition</a>, say).
Empty: always.</td></tr>
<tr><td>Control</td><td>While disabled, output :</td><td>What the output follows
while the loop is disabled, held to the output limits. Empty: the
feed-forward (or 0 without one).</td></tr>
<tr><td>Control</td><td>Integral 0 while channel :</td><td>While this channel
is above 0 the integral is held at 0. Empty: never.</td></tr>
<tr><td>Output</td><td>Output Channel :</td><td>The generated channel the
controller writes — transmit it, or read it in a calculation.</td></tr>
<tr><td></td><td>Active</td><td>Only active controllers run on the device.</td></tr>
</table>

## How it behaves

<table>
<tr><th>When</th><th>What the controller does</th></tr>
<tr><td>Anti-windup</td><td>The integral takes the output as far as a limit and
no further: a step that would carry the output past a limit is cut to reach it,
and while the output is held at a limit the integral does not grow further into
it, whichever way the gains point. So a setpoint out of reach — 30 psi
asked of a turbo that makes 25 — does not wind the integral up, and the output
comes off the limit on the first pass the error turns rather than seconds
later.</td></tr>
<tr><td>Enabling again</td><td>While disabled, the output follows its track
channel (or the feed-forward) and the integral is worked back from it, so when
the enable channel comes back the loop carries on from that output rather than
jumping to where it was before.</td></tr>
<tr><td>Starting</td><td>Every controller starts again when a configuration is
sent or the unit starts: the integral at 0, and the first pass takes the
measured channel as its previous one, so the derivative does not kick.</td></tr>
<tr><td>Not a number</td><td>A pass whose setpoint, measured channel, gain or
feed-forward is not a number leaves the output and the controller as they
were. A measured value so large that the derivative or the integral would pass
the largest number the unit holds — a float signal read in the wrong byte order,
say — leaves them at their last values, so the loop carries on as soon as the
value comes back.</td></tr>
<tr><td>Timing</td><td>Controllers run in list order, on every 10 ms pass
and never on a received frame's: their arithmetic is about time. They run after
the math channels, so a setpoint, a gain or a feed-forward a math channel or a
table works out is this pass's; the counters, User Conditions and the device
script see the output on the same pass, a math channel reading it on the
next.</td></tr>
</table>

## Tuning
1. Set the output limits to the actuator's range first.
2. With Ki and Kd at 0, raise Kp until the measured channel answers a setpoint change briskly, then back it off where it starts to oscillate.
3. Raise Ki until the error left by Kp goes away in the time you want. Too much overshoots and rings.
4. Add Kd, with smoothing, only if the overshoot needs damping.
5. A feed-forward table over the operating point takes most of the work from the loop: with it the gains can be gentler and the loop steadier.

> **Note:** [Monitor Channels](monitor.md) and its **Plot…** show the setpoint, the measured channel and the output together while you tune. A User Condition on the enable channel — the engine running, the clutch in — keeps the loop out of conditions it was not tuned for.

[Check Channels](validation-report.md) refuses a controller without a measured or output channel, one whose setpoint or gain is set to a channel that names none, and one for a target that does not run them. It warns when a controller measures its own output, when every gain is 0, when the gains have opposite signs, when an integral has neither output nor integral limits, and when a channel is written by a controller and by something else; and it notes an unsmoothed derivative and a track channel no enable channel ever uses.

## See also

[Math Channels](math-channels.md) · [Tables](tables.md) · [User Conditions](conditions.md) · [Integrators](integrators.md) · [Device Scripts](device-scripts.md) · [How the Unit Calculates](engine.md) · [Gateway Functions](gateway.md) · [Validation &amp; the Config Summary](validation-report.md)
