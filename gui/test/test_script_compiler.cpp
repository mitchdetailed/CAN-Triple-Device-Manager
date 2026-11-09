// The Lua-subset compiler, end to end.
//
// The valuable tests here are the ROUND TRIPS: compile Lua, hand the bytecode
// to the DEVICE's verifier, run it on the DEVICE's interpreter, and check the
// signal values. That exercises the whole chain in one assertion — compiler,
// contract and VM — and it is the only way to catch a compiler that emits
// something plausible-but-wrong, because the bytecode itself is unreadable by
// inspection.
//
// The rejection tests matter nearly as much. The subset's whole promise is that
// unsupported constructs are COMPILE errors rather than runtime surprises, so
// each one that must be refused has a case, and the message is checked for the
// substring that makes it actionable.

#include <QString>
#include <QVector>

#include <cstdio>
#include <cstring>
#include <initializer_list>

#include "../src/scripting/script_compiler.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
#include "script_exec.h"
#include "script_vm.h"
}

static int fails = 0;

#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);              \
            ++fails;                                                                 \
        }                                                                            \
    } while (0)

namespace {

constexpr int kSignals = 1000;
float g_sig[kSignals];

float hostRead(uint16_t i) { return i < kSignals ? g_sig[i] : 0.0f; }
void hostWrite(uint16_t i, float v) { if (i < kSignals) g_sig[i] = v; }

ct::ScriptSymbols symbols()
{
    ct::ScriptSymbols s;
    s.signalIndex.insert(QStringLiteral("Engine RPM"), 10);
    s.signalIndex.insert(QStringLiteral("Coolant Temp"), 11);
    s.signalIndex.insert(QStringLiteral("Fan Request"), 12);
    s.signalIndex.insert(QStringLiteral("Out A"), 13);
    s.signalIndex.insert(QStringLiteral("Out B"), 14);
    return s;
}

ct::ScriptCompiler::Result compile(const char *src)
{
    return ct::ScriptCompiler::compile(QString::fromUtf8(src), symbols());
}

// The image the VM is running. script_exec_load keeps POINTERS into the image
// and never copies it (a unit runs its script straight out of flash), so the
// bytes have to outlive every tick run on them, and every load in this file
// goes through here. A Result local to a helper is freed when the helper
// returns: a tick after that runs freed memory, and whatever the heap hands
// that block to next writes over the bytecode under the VM. That is how the
// flood check in testFramesFields came to fail now and then (2026-11-04): the
// send stub's own allocations landed on the freed image during the tick, and
// the hook stopped before it wrote its count. Whether they land there depends
// on the heap's layout, which moves with the environment, so reruns passed.
QByteArray g_image;

uint8_t loadImage(const QByteArray &image)
{
    script_exec_clear(); // the VM lets go of the last image before it is freed
    g_image = image;
    return script_exec_load(g_image.constData(), uint32_t(g_image.size()), kSignals);
}

// Compile, verify, load, and run `ticks` ticks. Returns false (and reports) if
// any stage refuses.
bool runScript(const char *src, int ticks = 1)
{
    const auto r = compile(src);
    if (!r.ok) {
        std::printf("FAIL  compile: line %d: %s\n", r.errorLine,
                    r.error.toUtf8().constData());
        ++fails;
        return false;
    }
    // The compiler already ran the verifier internally; run it again here so a
    // regression that removed that self-check still gets caught.
    const uint8_t v = script_verify(r.image.constData(), uint32_t(r.image.size()),
                                    kSignals);
    if (v != SCRIPT_OK) {
        std::printf("FAIL  verifier rejected compiler output: code %u\n", v);
        ++fails;
        return false;
    }
    if (loadImage(r.image) != SCRIPT_OK) {
        std::printf("FAIL  script_exec_load refused the image\n");
        ++fails;
        return false;
    }
    for (int i = 0; i < ticks; ++i) {
        script_exec_begin_tick();
        const uint8_t fault = script_exec_on_tick();
        if (fault != SCRIPT_FAULT_NONE) {
            std::printf("FAIL  fault %u on tick %d\n", fault, i);
            ++fails;
            return false;
        }
    }
    return true;
}

// A compile must fail, and its message must contain `fragment` — so a test
// cannot pass because compilation failed for an unrelated reason.
void expectReject(const char *src, const char *fragment, const char *label)
{
    const auto r = compile(src);
    if (r.ok) {
        std::printf("FAIL  %s: compiled, but should have been rejected\n", label);
        ++fails;
        return;
    }
    if (!r.error.contains(QString::fromUtf8(fragment), Qt::CaseInsensitive)) {
        std::printf("FAIL  %s: message was \"%s\"\n  wanted it to mention: %s\n",
                    label, r.error.toUtf8().constData(), fragment);
        ++fails;
    }
}

// ------------------------------------------------------------------ tests

void testArithmeticRoundTrip()
{
    std::memset(g_sig, 0, sizeof(g_sig));
    g_sig[10] = 3000.0f;   // Engine RPM
    g_sig[11] = 90.0f;     // Coolant Temp

    CHECK(runScript(R"(
        function on_tick()
            local rpm = sig("Engine RPM")
            local t   = sig("Coolant Temp")
            setSig("Out A", rpm / 1000 + t * 2)
            setSig("Out B", (rpm - 1000) * 0.5)
        end
    )"));
    CHECK(g_sig[13] == 3.0f + 180.0f);
    CHECK(g_sig[14] == 1000.0f);

    // Precedence must match Lua's: 2 + 3 * 4 = 14, not 20.
    std::memset(g_sig, 0, sizeof(g_sig));
    CHECK(runScript(R"(
        function on_tick()
            setSig("Out A", 2 + 3 * 4)
            setSig("Out B", (2 + 3) * 4)
        end
    )"));
    CHECK(g_sig[13] == 14.0f);
    CHECK(g_sig[14] == 20.0f);

    // Unary minus, parentheses, modulo, and the intrinsics.
    std::memset(g_sig, 0, sizeof(g_sig));
    CHECK(runScript(R"(
        function on_tick()
            setSig("Out A", abs(-7) + min(3, 9) + max(3, 9) + floor(2.7))
            setSig("Out B", clamp(150, 0, 100) + sqrt(16) % 3)
        end
    )"));
    CHECK(g_sig[13] == 7.0f + 3.0f + 9.0f + 2.0f);
    CHECK(g_sig[14] == 100.0f + 1.0f);
}

void testComparisonsAndLogic()
{
    std::memset(g_sig, 0, sizeof(g_sig));
    g_sig[10] = 7000.0f;

    CHECK(runScript(R"(
        function on_tick()
            local rpm = sig("Engine RPM")
            setSig("Out A", rpm > 6000)
            setSig("Out B", rpm > 6000 and rpm < 8000)
        end
    )"));
    CHECK(g_sig[13] == 1.0f);
    CHECK(g_sig[14] == 1.0f);

    g_sig[10] = 3000.0f;
    script_exec_begin_tick();
    script_exec_on_tick();
    CHECK(g_sig[13] == 0.0f);
    CHECK(g_sig[14] == 0.0f);

    // not / or
    std::memset(g_sig, 0, sizeof(g_sig));
    CHECK(runScript(R"(
        function on_tick()
            setSig("Out A", not (1 > 2))
            setSig("Out B", (1 > 2) or (3 > 2))
        end
    )"));
    CHECK(g_sig[13] == 1.0f);
    CHECK(g_sig[14] == 1.0f);
}

void testBranching()
{
    std::memset(g_sig, 0, sizeof(g_sig));

    const char *src = R"(
        function on_tick()
            local t = sig("Coolant Temp")
            if t > 100 then
                setSig("Fan Request", 2)
            elseif t > 85 then
                setSig("Fan Request", 1)
            else
                setSig("Fan Request", 0)
            end
        end
    )";

    const struct { float temp; float want; } cases[] = {
        { 120, 2 }, { 90, 1 }, { 60, 0 }, { 100, 1 }, { 85, 0 },
    };
    for (const auto &c : cases) {
        g_sig[11] = c.temp;
        if (!runScript(src)) {
            return;
        }
        if (g_sig[12] != c.want) {
            std::printf("FAIL  temp %g -> fan %g, want %g\n", c.temp, g_sig[12], c.want);
            ++fails;
        }
    }
}

// The phase-2 headline: a state machine that remembers across ticks.
void testStateMachine()
{
    std::memset(g_sig, 0, sizeof(g_sig));

    // A counter that counts 0,1,2,0,1,2... and an edge-triggered latch.
    const char *src = R"(
        local count = state(0)

        function on_tick()
            count = count + 1
            if count >= 3 then
                count = 0
            end
            setSig("Out A", count)
        end
    )";
    const auto r = compile(src);
    CHECK(r.ok);
    CHECK(r.stateUsed >= 1);
    if (!r.ok) {
        std::printf("  compile error: %s\n", r.error.toUtf8().constData());
        return;
    }
    CHECK(loadImage(r.image) == SCRIPT_OK);

    const float expected[] = { 1, 2, 0, 1, 2, 0, 1, 2 };
    for (int i = 0; i < 8; ++i) {
        script_exec_begin_tick();
        CHECK(script_exec_on_tick() == SCRIPT_FAULT_NONE);
        if (g_sig[13] != expected[i]) {
            std::printf("FAIL  tick %d -> %g, want %g\n", i, g_sig[13], expected[i]);
            ++fails;
        }
    }
}

// state(N) initialisers must actually take effect, once, on the first tick.
void testStateInitialiser()
{
    std::memset(g_sig, 0, sizeof(g_sig));

    CHECK(runScript(R"(
        local level = state(100)

        function on_tick()
            setSig("Out A", level)
            level = level - 10
        end
    )", 1));
    CHECK(g_sig[13] == 100.0f);   // the initialiser, not 0

    script_exec_begin_tick();
    script_exec_on_tick();
    CHECK(g_sig[13] == 90.0f);    // and it decremented, not re-initialised
    script_exec_begin_tick();
    script_exec_on_tick();
    CHECK(g_sig[13] == 80.0f);
}

void testLoops()
{
    std::memset(g_sig, 0, sizeof(g_sig));

    // Numeric for, summing 1..10 = 55.
    CHECK(runScript(R"(
        function on_tick()
            local total = 0
            for i = 1, 10 do
                total = total + i
            end
            setSig("Out A", total)
        end
    )"));
    CHECK(g_sig[13] == 55.0f);

    // Descending, with a constant negative step.
    std::memset(g_sig, 0, sizeof(g_sig));
    CHECK(runScript(R"(
        function on_tick()
            local n = 0
            for i = 10, 1, -2 do
                n = n + 1
            end
            setSig("Out A", n)
        end
    )"));
    CHECK(g_sig[13] == 5.0f);   // 10,8,6,4,2

    // while + break
    std::memset(g_sig, 0, sizeof(g_sig));
    CHECK(runScript(R"(
        function on_tick()
            local n = 0
            while true do
                n = n + 1
                if n >= 7 then
                    break
                end
            end
            setSig("Out A", n)
        end
    )"));
    CHECK(g_sig[13] == 7.0f);

    const auto r = compile("function on_tick() local n = 0 while n < 3 do n = n + 1 end end");
    CHECK(r.ok);
    CHECK(r.loopsPresent);   // reported, so the UI can warn about cost
}

// A runaway loop compiles fine — the language allows it — and the BUDGET is
// what stops it. This is the compiler-side half of the liveness story.
void testRunawayLoopIsBudgetKilled()
{
    std::memset(g_sig, 0, sizeof(g_sig));
    const auto r = compile(R"(
        function on_tick()
            local n = 0
            while true do
                n = n + 1
            end
        end
    )");
    CHECK(r.ok);           // legal Lua, legal bytecode
    CHECK(r.loopsPresent);
    if (!r.ok) {
        return;
    }
    CHECK(loadImage(r.image) == SCRIPT_OK);
    script_exec_begin_tick();
    CHECK(script_exec_on_tick() == SCRIPT_FAULT_BUDGET);
    CHECK(!script_exec_running());
}

void testRejections()
{
    // Syntax comes from Lua itself, with its line number.
    {
        const auto r = compile("function on_tick()\n  local x = \nend");
        CHECK(!r.ok);
        CHECK(r.errorLine >= 2);
    }

    expectReject("function on_tick() setSig(\"No Such Channel\", 1) end",
                 "no channel named", "unknown channel");
    expectReject("function on_tick() setSig(\"Out A\", sin(1)) end",
                 "correctly rounded", "sin rejected with the determinism reason");
    expectReject("function on_tick() setSig(\"Out A\", 2 ^ 8) end",
                 "correctly rounded", "power operator rejected");
    expectReject("function on_tick() local t = {} end",
                 "expected a value", "table constructor");
    expectReject("function on_tick() setSig(\"Out A\", \"hi\") end",
                 "channel name", "string value");
    expectReject("function on_tick() print(1) end",
                 "setSig", "print suggests setSig");
    expectReject("function on_tick() setSig(\"Out A\", x) end",
                 "not declared", "undeclared variable");
    expectReject("function on_rx() end\nfunction on_tick() end",
                 "phase-3", "on_rx named as a future hook");
    expectReject("function on_nope() end",
                 "only hook", "an on_ name that is not a hook");
    expectReject("function nope() end",
                 "on_tick", "a function of the script's, but no hook");
    expectReject("local x = 5\nfunction on_tick() end",
                 "state(0)", "top-level local must be state");
    expectReject("function on_tick() local x = state(0) end",
                 "persist across ticks", "state inside the hook");
    expectReject("function on_tick() for i = 1, 10, x do end end",
                 "constant", "non-constant for step");
    expectReject("function on_tick() for i = 1, 10, 0 do end end",
                 "never finish", "zero for step");
    // `break` outside a loop is a Lua SYNTAX error, so the pre-check catches it
    // and reports Lua's own wording ("break outside loop at line 1") before the
    // subset compiler is reached. That is the two-layer design working, so the
    // fragment matches Lua's message rather than the one in parseStatement —
    // which stays as the backstop for any path Lua would accept.
    expectReject("function on_tick() break end",
                 "outside loop", "break outside a loop (caught by Lua)");
    expectReject("local c = state(0)\nfunction on_tick() setSig(\"Out A\", 1) end\n"
                 "function on_tick() end",
                 "more than once", "duplicate on_tick");
    expectReject("setSig(\"Out A\", 1)",
                 "top level", "statement at file scope");
    expectReject("local c = state(0)",
                 "on_tick", "no hook defined");
    expectReject("function on_tick() setSig(\"Out A\", 1 .. 2) end",
                 "concatenation", "string concat");
}

// Registers are finite and there is nothing to spill to, so exhausting them
// must be a clear compile error rather than silent corruption.
void testRegisterExhaustion()
{
    QString src = QStringLiteral("function on_tick()\n");
    for (int i = 0; i < 80; ++i) {
        src += QStringLiteral("  local v%1 = %1\n").arg(i);
    }
    src += QStringLiteral("  setSig(\"Out A\", v0)\nend\n");
    const auto r = ct::ScriptCompiler::compile(src, symbols());
    CHECK(!r.ok);
    CHECK(r.error.contains(QStringLiteral("too many local"), Qt::CaseInsensitive));
}

// A realistic script: a fan controller with hysteresis and a minimum run timer.
// The kind of thing phase 2 exists for.
void testRealisticFanController()
{
    std::memset(g_sig, 0, sizeof(g_sig));

    const char *src = R"(
        -- Fan with hysteresis: on at 95, off at 88, and once on it stays on
        -- for at least 5 ticks.
        local fanOn   = state(0)
        local holdFor = state(0)

        function on_tick()
            local t = sig("Coolant Temp")

            if holdFor > 0 then
                holdFor = holdFor - 1
            end

            if fanOn > 0 then
                if t < 88 and holdFor <= 0 then
                    fanOn = 0
                end
            else
                if t > 95 then
                    fanOn = 1
                    holdFor = 5
                end
            end

            setSig("Fan Request", fanOn)
        end
    )";

    const auto r = compile(src);
    CHECK(r.ok);
    if (!r.ok) {
        std::printf("  compile error line %d: %s\n", r.errorLine,
                    r.error.toUtf8().constData());
        return;
    }
    std::printf("  info: fan controller = %d instructions, %d state, %d regs, "
                "straight-line cost %u\n",
                r.instructionCount, r.stateUsed, r.registersUsed,
                r.straightLineCost);
    CHECK(loadImage(r.image) == SCRIPT_OK);

    auto tick = [](float temp) {
        g_sig[11] = temp;
        script_exec_begin_tick();
        script_exec_on_tick();
        return g_sig[12];
    };

    // The hold counter is decremented at the TOP of the hook and tested later in
    // the same pass, so the tick that takes it 1 -> 0 is also the tick that
    // releases the fan. Four ticks of hold, not five — worth spelling out,
    // because the off-by-one here is in the script's logic, not the compiler's,
    // and it is exactly the kind of thing the simulator exists to reveal.
    CHECK(tick(80) == 0.0f);    // cold: off
    CHECK(tick(96) == 1.0f);    // over 95: on, holdFor = 5
    CHECK(tick(80) == 1.0f);    // 5 -> 4, still held
    CHECK(tick(80) == 1.0f);    // 4 -> 3
    CHECK(tick(80) == 1.0f);    // 3 -> 2
    CHECK(tick(80) == 1.0f);    // 2 -> 1
    CHECK(tick(80) == 0.0f);    // 1 -> 0, and 0 <= 0 releases it this same tick
    CHECK(tick(90) == 0.0f);    // between thresholds: stays off (hysteresis)
    CHECK(tick(96) == 1.0f);    // back over the upper threshold: on again
}

// ------------------------------------------------------------- FRAMES

// Messages a script may link, as symbolsFromMapping makes them: rows 0..5.
ct::ScriptSymbols frameSymbols()
{
    ct::ScriptSymbols s = symbols();
    s.signalIndex.insert(QStringLiteral("Reply Node"), 15);
    auto message = [&](const char *name, int bus, bool tx, quint32 id, int bytes = 8) {
        ct::ScriptMessage m;
        m.name = QString::fromUtf8(name);
        m.bus = bus;
        m.index = int(s.messages.size());
        m.transmit = tx;
        m.canId = id;
        m.bytes = bytes;
        m.fd = bytes > 8;
        s.messages.append(m);
        return int(s.messages.size()) - 1;
    };
    message("Keypad Status", 1, false, 0x123);       // 0
    message("Keypad Reply", 2, true, 0x456);         // 1
    message("Status", 1, false, 0x200);              // 2
    message("Status", 2, false, 0x201);              // 3
    const int uds = message("Engine UDS", 1, false, 0x7E8);
    s.messages[uds].uds = true;                      // 4
    message("FD In", 3, false, 0x300, 64);           // 5
    const int off = message("Off Bus", 3, true, 0x301);
    s.messages[off].active = false;                  // 6
    s.framesRefusal.clear();
    s.maxLinks = 16;
    s.maxDepth = 32;
    s.framePool = 8192;
    return s;
}

ct::ScriptCompiler::Result compileFrames(const char *src)
{
    return ct::ScriptCompiler::compile(QString::fromUtf8(src), frameSymbols());
}

void expectFramesReject(const char *src, const char *fragment, const char *label)
{
    const auto r = compileFrames(src);
    if (r.ok) {
        std::printf("FAIL  %s: compiled, but should have been rejected\n", label);
        ++fails;
        return;
    }
    if (!r.error.contains(QString::fromUtf8(fragment), Qt::CaseInsensitive)) {
        std::printf("FAIL  %s: message was \"%s\"\n  wanted it to mention: %s\n", label,
                    r.error.toUtf8().constData(), fragment);
        ++fails;
    }
}

// The sends a test's ticks made: the message row and the bytes the script set.
struct Sent {
    uint16_t msg;
    QByteArray data;
};
QVector<Sent> g_sends;
uint8_t g_sendFrames = 1; // what a send of any message queues

uint8_t recordSend(uint16_t msg, const uint8_t *data, uint8_t bytes, uint8_t allowed)
{
    if (g_sendFrames > allowed)
        return 0;
    g_sends.append(Sent{msg, QByteArray(reinterpret_cast<const char *>(data), bytes)});
    return g_sendFrames;
}

uint32_t g_pool[2048];

// Compile with the frame symbols and load over a pool of what the image needs.
bool loadFrames(const char *src, ct::ScriptCompiler::Result *out = nullptr)
{
    const auto r = compileFrames(src);
    if (out)
        *out = r;
    if (!r.ok) {
        std::printf("FAIL  compile: line %d: %s\n", r.errorLine, r.error.toUtf8().constData());
        ++fails;
        return false;
    }
    const uint32_t need = script_frame_pool_bytes(r.image.constData(), uint32_t(r.image.size()));
    CHECK(int(need) == r.framePoolBytes);
    std::memset(g_pool, 0, sizeof(g_pool));
    script_exec_set_pool(g_pool, need);
    g_sends.clear();
    if (loadImage(r.image) != SCRIPT_OK) {
        std::printf("FAIL  script_exec_load refused the frames image\n");
        ++fails;
        return false;
    }
    return true;
}

void tickOnce()
{
    script_exec_begin_tick();
    CHECK(script_exec_on_tick() == SCRIPT_FAULT_NONE);
}

void frameIn(uint16_t msg, uint32_t id, std::initializer_list<int> bytes)
{
    uint8_t d[64] = {};
    int n = 0;
    for (int b : bytes)
        d[n++] = uint8_t(b);
    script_exec_capture(msg, id, 0, d, uint8_t(n));
}

// The approved shape, end to end: a buffer drained in a loop, a reply composed
// from its bytes and a field, sent; the encoding is version 2 with its links.
void testFramesRoundTrip()
{
    std::memset(g_sig, 0, sizeof(g_sig));
    const char *src = R"(
        local keypad = buffer("Keypad Status", 8)
        local reply = message("Keypad Reply")

        function on_tick()
            while count(keypad) > 0 do
                local cmd = byte(keypad, 0)
                local node = bits(keypad, 8, 7)
                if cmd == 0x40 then
                    setByte(reply, 0, 0x43)
                    setByte(reply, 1, byte(keypad, 1))
                    setSig("Reply Node", node)
                    send(reply)
                end
                pop(keypad)
            end
            setSig("Out A", lost(keypad))
        end
    )";
    ct::ScriptCompiler::Result r;
    if (!loadFrames(src, &r))
        return;
    ScriptHeader h{};
    std::memcpy(&h, r.image.constData(), sizeof(h));
    CHECK(h.version == 2 && h.links == 2);
    const ScriptLink *links = script_links(r.image.constData());
    CHECK(links[0].msg == 0 && links[0].kind == SCRIPT_LINK_RX && links[0].depth == 8
          && links[0].bytes == 8);
    CHECK(links[1].msg == 1 && links[1].kind == SCRIPT_LINK_TX && links[1].depth == 0
          && links[1].bytes == 8);
    CHECK(r.links.size() == 2 && r.links[0].local == QLatin1String("keypad")
          && r.links[1].message.name == QLatin1String("Keypad Reply"));
    CHECK(r.framePoolBytes == 8 + 8 * 16 + 8);

    frameIn(0, 0x123, {0x40, 0x85, 0, 0, 0, 0, 0, 0});
    frameIn(0, 0x123, {0x41, 0x11});
    frameIn(0, 0x123, {0x40, 0x07});
    frameIn(1, 0x456, {0x40}); // the transmit message's row: no buffer of it
    tickOnce();
    CHECK(g_sends.size() == 2);
    if (g_sends.size() == 2) {
        CHECK(g_sends[0].msg == 1 && quint8(g_sends[0].data[0]) == 0x43
              && quint8(g_sends[0].data[1]) == 0x85 && g_sends[0].data.size() == 8);
        CHECK(quint8(g_sends[1].data[1]) == 0x07);
    }
    CHECK(g_sig[15] == 7.0f); // the last reply's node: bits 8..14 of 0x07
    CHECK(script_exec_frames_held(0) == 0);
    CHECK(g_sig[13] == 0.0f);
    // Nine into eight: one pushed out, counted.
    for (int i = 0; i < 9; ++i)
        frameIn(0, 0x123, {0x41, i});
    CHECK(script_exec_frames_lost(0) == 1);
    tickOnce();
    CHECK(g_sig[13] == 1.0f);

    // A script that links nothing is version 1, as every script always was.
    const auto plain = compileFrames("function on_tick() setSig(\"Out A\", 1) end");
    CHECK(plain.ok);
    if (plain.ok) {
        std::memcpy(&h, plain.image.constData(), sizeof(h));
        CHECK(h.version == 1 && h.links == 0 && plain.links.isEmpty());
    }
}

// Every read and write, against values worked out by hand.
void testFramesFields()
{
    std::memset(g_sig, 0, sizeof(g_sig));
    const char *src = R"(
        local inp = buffer("Keypad Status", 2)
        local out = message("Keypad Reply")
        function on_tick()
            setSig("Engine RPM", bits(inp, 8, 7))
            setSig("Coolant Temp", sbits(inp, 16, 4))
            setSig("Fan Request", bitsm(inp, 32, 16))
            setSig("Out A", sbitsm(inp, 32, 16))
            setSig("Out B", id(inp) + length(inp) * 100000)
            setSig("Reply Node", count(inp) + byte(inp, 9) + byte(inp, -1))
            clear(out)
            setByte(out, 0, 300)
            setByte(out, 1, -1)
            setByte(out, 2, 99.6)
            setBits(out, 28, 8, 0xAB)
            setBitsm(out, 48, 16, 0x1234)
            setByte(out, 64, 9)
            local ok = send(out)
            setSig("Out A", ok)
        end
    )";
    if (!loadFrames(src))
        return;
    frameIn(0, 0x123, {0x40, 0x85, 0x0E, 0xFF, 0xFE, 0x0C, 0, 0});
    tickOnce();
    CHECK(g_sig[10] == 5.0f);                // 0x85 & 0x7F
    CHECK(g_sig[11] == -2.0f);               // 0xE as 4 signed bits
    CHECK(g_sig[12] == float(0xFFFE));       // Motorola, LSB at byte 4: FF FE
    CHECK(g_sig[13] == 1.0f);                // overwritten by send's result
    CHECK(g_sig[14] == float(0x123 + 8 * 100000));
    CHECK(g_sig[15] == 1.0f);                // one frame; byte 9 and byte -1 read 0
    CHECK(g_sends.size() == 1);
    if (g_sends.size() == 1) {
        const QByteArray d = g_sends[0].data;
        CHECK(quint8(d[0]) == 44 && quint8(d[1]) == 0xFF && quint8(d[2]) == 100);
        // bits 28..35: byte 3's top nibble B, byte 4's low nibble A
        CHECK((quint8(d[3]) & 0xF0) == 0xB0 && (quint8(d[4]) & 0x0F) == 0x0A);
        CHECK(quint8(d[5]) == 0x12 && quint8(d[6]) == 0x34); // Motorola: 12 at byte 5
        CHECK(quint8(d[7]) == 0);
    }
    // A send queuing more frames than are left in the tick is refused, and
    // the cap starts again the next tick.
    const char *flood = R"(
        local out = message("Keypad Reply")
        function on_tick()
            local n = 0
            for i = 1, 10 do n = n + send(out) end
            setSig("Out B", n)
        end
    )";
    if (!loadFrames(flood))
        return;
    g_sendFrames = 3;
    tickOnce();
    CHECK(g_sig[14] == 2.0f && g_sends.size() == 2); // 3 + 3, and 2 left: no third
    tickOnce();
    CHECK(g_sig[14] == 2.0f && g_sends.size() == 4);
    g_sendFrames = 1;
    tickOnce();
    CHECK(g_sig[14] == float(SCRIPT_MAX_SENDS));
}

void testFramesRejections()
{
    expectFramesReject("local k = buffer(\"Nope\")\nfunction on_tick() end", "no message named",
                       "unknown message");
    expectFramesReject("local k = buffer(\"Keypad Reply\")\nfunction on_tick() end",
                       "is a transmit message", "buffer of a transmit message");
    expectFramesReject("local k = message(\"Keypad Status\")\nfunction on_tick() end",
                       "is a receive message", "message of a receive message");
    expectFramesReject("local k = buffer(\"Status\")\nfunction on_tick() end", "name its bus",
                       "ambiguous name");
    CHECK(compileFrames("local k = buffer(2, \"Status\")\nfunction on_tick() end").ok);
    expectFramesReject("local k = buffer(3, \"Status\")\nfunction on_tick() end",
                       "no message named 'Status' on CAN 3", "the wrong bus");
    expectFramesReject("local k = buffer(4, \"Status\")\nfunction on_tick() end", "the bus",
                       "no bus 4");
    expectFramesReject("local k = buffer(\"Engine UDS\")\nfunction on_tick() end", "UDS",
                       "a UDS request's message");
    expectFramesReject("local k = buffer(\"Keypad Status\", 33)\nfunction on_tick() end",
                       "1 to 32", "too deep");
    expectFramesReject("local k = buffer(\"Keypad Status\", 0)\nfunction on_tick() end",
                       "1 to 32", "no depth");
    expectFramesReject("local k = buffer(\"Keypad Status\")\nfunction on_tick()\n"
                       "local x = bits(k, 60, 8)\nend",
                       "leaves the 8 bytes", "a field past the frame");
    expectFramesReject("local k = buffer(\"Keypad Status\")\nfunction on_tick()\n"
                       "local x = bitsm(k, 0, 16)\nend",
                       "leaves the 8 bytes", "a Motorola field before byte 0");
    CHECK(compileFrames("local k = buffer(\"FD In\")\nfunction on_tick()\n"
                        "local x = bits(k, 480, 32)\nend")
              .ok); // inside 64 bytes
    expectFramesReject("local k = buffer(\"Keypad Status\")\nfunction on_tick()\n"
                       "local s = 8\nlocal x = bits(k, s, 8)\nend",
                       "whole number written in the script", "a field start from a variable");
    expectFramesReject("local k = buffer(\"Keypad Status\")\nfunction on_tick()\n"
                       "local x = bits(k, 0, 33)\nend",
                       "the length", "a field of 33 bits");
    expectFramesReject("local k = buffer(\"Keypad Status\")\nfunction on_tick()\n"
                       "local x = k + 1\nend",
                       "is a buffer of frames, not a value", "a buffer as a value");
    expectFramesReject("local k = buffer(\"Keypad Status\")\nfunction on_tick()\nk = 1\nend",
                       "cannot be assigned", "assigning a buffer");
    expectFramesReject("local m = message(\"Keypad Reply\")\nfunction on_tick()\n"
                       "local x = count(m)\nend",
                       "is a message to send", "count of a message");
    expectFramesReject("local k = buffer(\"Keypad Status\")\nfunction on_tick()\nsend(k)\nend",
                       "is a buffer of received frames", "sending a buffer");
    expectFramesReject("local k = buffer(\"Keypad Status\")\nfunction on_tick()\n"
                       "local x = pop(k)\nend",
                       "is a statement", "pop as a value");
    expectFramesReject("local k = buffer(\"Keypad Status\")\nfunction on_tick()\ncount(k)\nend",
                       "does nothing on its own", "count as a statement");
    expectFramesReject("function on_tick()\nlocal k = buffer(\"Keypad Status\")\nend",
                       "top-level declaration", "a buffer inside the hook");
    expectFramesReject("function on_tick()\nlocal x = count(z)\nend", "not a buffer",
                       "count of nothing declared");
    expectFramesReject("local m = message(\"Keypad Reply\")\nfunction on_tick()\n"
                       "setBits(m, 0, 8, 1, 2)\nend",
                       "')'", "setBits with too many arguments");
    // More than the target allows.
    {
        ct::ScriptSymbols s = frameSymbols();
        s.maxLinks = 2;
        const auto r = ct::ScriptCompiler::compile(
            QStringLiteral("local a = buffer(\"Keypad Status\")\nlocal b = buffer(2, \"Status\")\n"
                           "local c = buffer(\"FD In\")\nfunction on_tick() end"),
            s);
        CHECK(!r.ok && r.error.contains(QLatin1String("at most 2")));
        s.maxLinks = 16;
        s.framePool = 500; // eight frames of 64 bytes take 8 + 8 x 72 = 584
        const auto p = ct::ScriptCompiler::compile(
            QStringLiteral("local c = buffer(\"FD In\", 8)\nfunction on_tick() end"), s);
        CHECK(!p.ok && p.error.contains(QLatin1String("hold fewer frames")));
    }
    // A target without frame buffers refuses them by name.
    {
        ct::ScriptSymbols s = frameSymbols();
        s.framesRefusal = QStringLiteral("frame buffers need a CAN Triple 2.0");
        const auto r = ct::ScriptCompiler::compile(
            QStringLiteral("local a = buffer(\"Keypad Status\")\nfunction on_tick() end"), s);
        CHECK(!r.ok && r.error.contains(QLatin1String("buffer() is not available"))
              && r.error.contains(QLatin1String("CAN Triple 2.0")));
    }
    // A message on a bus that is Off links with a warning.
    {
        const auto r = compileFrames("local m = message(\"Off Bus\")\nfunction on_tick() send(m) end");
        CHECK(r.ok && !r.warnings.isEmpty() && r.warnings.first().contains(QLatin1String("Off")));
    }
    // A user local may still be called "count" or "length".
    CHECK(compileFrames("function on_tick()\nlocal count = 2\nlocal length = count + 1\n"
                        "setSig(\"Out A\", length)\nend")
              .ok);
}

// ------------------------------------------------- bitwise operators, functions

// The same script run by real Lua 5.4, with sig() reading `inputs` and
// setSig() recording what it is given (true and false as 1 and 0, nil as 0):
// the reference for a script whose every operation means the same in both.
// False, reported, when Lua refuses it.
bool runInLua(const char *src, int ticks, const QHash<QString, double> &inputs,
              QHash<QString, double> *outputs)
{
    lua_State *L = luaL_newstate();
    lua_newtable(L);
    for (auto it = inputs.cbegin(); it != inputs.cend(); ++it) {
        lua_pushnumber(L, it.value());
        lua_setfield(L, -2, it.key().toUtf8().constData());
    }
    lua_setglobal(L, "__in");
    lua_newtable(L);
    lua_setglobal(L, "__out");
    static const char *const kPrelude =
        "function state(v) return v end\n"
        "function sig(n) return __in[n] or 0 end\n"
        "function setSig(n, v)\n"
        "  if v == true then v = 1 elseif v == false or v == nil then v = 0 end\n"
        "  __out[n] = v\n"
        "end\n";
    bool ok = luaL_dostring(L, kPrelude) == LUA_OK && luaL_dostring(L, src) == LUA_OK;
    for (int i = 0; ok && i < ticks; ++i) {
        lua_getglobal(L, "on_tick");
        ok = lua_pcall(L, 0, 0, 0) == LUA_OK;
    }
    if (!ok) {
        std::printf("FAIL  Lua refused the script: %s\n", lua_tostring(L, -1));
        ++fails;
        lua_close(L);
        return false;
    }
    lua_getglobal(L, "__out");
    lua_pushnil(L);
    while (lua_next(L, -2) != 0) {
        outputs->insert(QString::fromUtf8(lua_tostring(L, -2)), lua_tonumber(L, -1));
        lua_pop(L, 1);
    }
    lua_close(L);
    return true;
}

// `src` on the device's VM and in Lua, for `ticks` ticks with these inputs:
// every channel Lua wrote must hold the same value on the device.
void expectSameAsLua(const char *label, const char *src, int ticks = 1, float rpm = 0x1234,
                     float coolant = 97)
{
    std::memset(g_sig, 0, sizeof(g_sig));
    g_sig[10] = rpm;
    g_sig[11] = coolant;
    if (!runScript(src, ticks)) {
        std::printf("  (%s)\n", label);
        return;
    }
    QHash<QString, double> out;
    if (!runInLua(src, ticks,
                  { { QStringLiteral("Engine RPM"), rpm },
                    { QStringLiteral("Coolant Temp"), coolant } },
                  &out)) {
        std::printf("  (%s)\n", label);
        return;
    }
    static const struct {
        const char *name;
        int slot;
    } kOut[] = { { "Fan Request", 12 }, { "Out A", 13 }, { "Out B", 14 } };
    int compared = 0;
    for (const auto &o : kOut) {
        const QString name = QString::fromUtf8(o.name);
        if (!out.contains(name))
            continue;
        ++compared;
        if (float(out.value(name)) != g_sig[o.slot]) {
            std::printf("FAIL  %s: %s is %.9g on the device, %.9g in Lua\n", label, o.name,
                        double(g_sig[o.slot]), out.value(name));
            ++fails;
        }
    }
    if (compared == 0) {
        std::printf("FAIL  %s: Lua wrote no channel\n", label);
        ++fails;
    }
}

// One expression's value on the device: what setSig("Out A", expr) writes.
float deviceValue(const char *expr)
{
    const QByteArray src =
        QStringLiteral("function on_tick() setSig(\"Out A\", %1) end").arg(QLatin1String(expr)).toUtf8();
    std::memset(g_sig, 0, sizeof(g_sig));
    g_sig[10] = 0x1234;
    if (!runScript(src.constData()))
        std::printf("  (%s)\n", expr);
    return g_sig[13];
}

// The bitwise operators, `//` and the shifts, each against Lua 5.4 where the
// two agree (whole numbers in 32 bits), and their precedence, which is
// Lua's: easy to get wrong because it is not C's.
void testBitwiseOperators()
{
    static const char *const kLikeLua[] = {
        "0xF0 | 0x0F", "0xFF & 0x3C", "5 ~ 3", "~5", "~0", "~0x0F & 0xFF",
        "1 << 8", "1 << 0", "1 << 31", "0xABCD >> 8", "0xABCD >> 0", "-2 << 1",
        "7 // 2", "-7 // 2", "7.5 // 2", "-7.5 // 2", "100 // 7 * 7 + 100 % 7",
        // Precedence: | < ~ < & < shifts < + - < * / // %, comparisons below all.
        "6 & 3 ~ 1 | 8", "1 | 2 == 3", "5 & 3 == 1", "2 + 3 & 1", "1 + 2 << 3",
        "3 * 4 // 5", "0x12 << 4 | 0x3", "0x1234 >> 4 & 0xF", "1 | 6 ~ 3 & 5",
        "1 + 2 & 3 + 4", "6 & 3 + 1", "1 | 2 << 3", "3 & 1 << 1", "1 ~ 2 << 2",
        "sig(\"Engine RPM\") & 0xFF", "sig(\"Engine RPM\") >> 8",
        "(sig(\"Engine RPM\") >> 4) ~ sig(\"Engine RPM\")",
    };
    for (const char *expr : kLikeLua) {
        const QByteArray src =
            QStringLiteral("function on_tick() setSig(\"Out A\", %1) end").arg(QLatin1String(expr)).toUtf8();
        expectSameAsLua(expr, src.constData());
    }

    // Where they differ, by design and as documented: a negative number
    // shifts right keeping its sign (Lua's shift is logical, on 64 bits); a
    // division by zero is 0, as `/` gives it; a fraction is cut off (Lua
    // refuses one); beyond 32 bits the operand saturates.
    CHECK(deviceValue("-8 >> 1") == -4.0f);
    CHECK(deviceValue("-1 >> 4") == -1.0f);
    CHECK(deviceValue("7 // 0") == 0.0f);
    CHECK(deviceValue("5.9 & 3") == 1.0f);
    CHECK(deviceValue("-5.9 | 0") == -5.0f);
    CHECK(deviceValue("3000000000 & 0xFF") == 255.0f);
    // A shift by a constant is exact far past 32 bits: it is a multiply.
    CHECK(deviceValue("0xFFFF0000 >> 16") == 65535.0f);

    // A script with no function of its own compiles `and` as it always has:
    // two loads, LAND, the write and the HALT.
    const auto plain = compile("function on_tick() setSig(\"Out A\", 1 and 2) end");
    CHECK(plain.ok && plain.instructionCount == 5);

    expectReject("function on_tick() local x = 1 setSig(\"Out A\", 1 << x) end",
                 "whole number from 0 to 31", "a shift by a variable");
    expectReject("function on_tick() setSig(\"Out A\", 1 << 32) end",
                 "0 to 31", "a shift past 31");
    expectReject("function on_tick() setSig(\"Out A\", 1 >> 1.5) end",
                 "whole number", "a shift by a fraction");
    expectReject("function on_tick() setSig(\"Out A\", 1 << 2 + 1) end",
                 "one number", "a shift count that is part of a sum");
}

// The script's own functions: compiled at every call, checked against Lua.
void testFunctions()
{
    expectSameAsLua("bytes packed by functions", R"(
        local count = state(0)
        local function clampByte(x)
            if x < 0 then return 0 end
            if x > 255 then return 255 end
            return x
        end
        local function pack(hi, lo)
            return (clampByte(hi) << 8) | clampByte(lo)
        end
        function on_tick()
            count = count + 1
            local rpm = sig("Engine RPM")
            setSig("Out A", pack(rpm >> 8, rpm & 0xFF))
            setSig("Out B", pack(count, 300) ~ 0x00FF)
        end
    )", 3);

    expectSameAsLua("loops, break and returns inside functions", R"(
        local function firstOver(lim)
            local i = 0
            while true do
                i = i + 1
                if i > lim then break end
            end
            return i
        end
        local function sgn(x)
            if x > 0 then return 1 elseif x < 0 then return -1 end
            return 0
        end
        function bump(x)
            x = x + 1
            return x
        end
        function on_tick()
            local s = 0
            for k = 1, 4 do
                s = s + firstOver(k)
                if s > 100 then break end
            end
            local y = 5
            local z = bump(y)
            setSig("Out A", s * 100 + y * 10 + z)
            setSig("Out B", sgn(sig("Coolant Temp") - 90) + 10 * sgn(-3) + 100 * sgn(0))
        end
    )");

    // The right side of and/or runs only when it decides the answer, once
    // it calls a function: here a function with an effect.
    expectSameAsLua("and/or short-circuit around a function", R"(
        local hits = state(0)
        local function touch(v)
            hits = hits + 1
            return v
        end
        function on_tick()
            local rpm = sig("Engine RPM")
            local n = 0
            if rpm > 100000 and touch(1) > 0 then n = n + 1 end
            if rpm > 0 or touch(1) > 0 then n = n + 10 end
            if rpm > 0 and touch(2) > 1 then n = n + 100 end
            if rpm < 0 or touch(0) > 0 then n = n + 1000 end
            setSig("Out A", n)
            setSig("Out B", hits)
        end
    )", 3);

    expectSameAsLua("a CRC-8 from bitwise operators in a function", R"(
        local function crc8(crc, b)
            crc = crc ~ b
            for i = 1, 8 do
                if crc & 0x80 ~= 0 then
                    crc = ((crc << 1) ~ 0x1D) & 0xFF
                else
                    crc = (crc << 1) & 0xFF
                end
            end
            return crc
        end
        function on_tick()
            local c = 0
            for k = 1, 8 do c = crc8(c, k) end
            setSig("Out A", c)
        end
    )");
    CHECK(g_sig[13] == 93.0f); // the J1850 polynomial, init 0, over 01..08

    expectSameAsLua("calls nested in arguments and in each other", R"(
        local function sq(x) return x * x end
        local function sumSq(a, b) return sq(a) + sq(b) end
        local function twice(x) return x + x end
        function on_tick()
            setSig("Out A", twice(sumSq(sq(2), twice(3))) + sq(sq(2) - 1))
            setSig("Out B", sq(1) + sq(2) + sq(3) + sq(4) + sq(5) + sq(6) + sq(7) + sq(8))
        end
    )");

    // A function sees the file scope above it, never its caller's locals,
    // even one of the same name.
    expectSameAsLua("a caller's local does not shadow what a function sees", R"(
        local x = state(5)
        local function f() return x end
        function on_tick()
            local x = 7
            setSig("Out A", f() * 10 + x)
        end
    )");

    // nil is 0: a function that returns nothing, or not on every path. The
    // first statement leaves 2 in the register each later call's value
    // goes to, which a bare return must not hand back.
    std::memset(g_sig, 0, sizeof(g_sig));
    CHECK(runScript(R"(
        local function maybe(x) if x > 5 then return x end end
        local function early(x) if x > 5 then return end return x end
        local function nothing(x) setSig("Fan Request", x) end
        function on_tick()
            local v = 0
            v = early(2)
            setSig("Out A", early(9) + maybe(9) * 100 + maybe(2) * 10)
            setSig("Out B", early(2) + nothing(7) + v * 10)
            nothing(3)
        end
    )"));
    CHECK(g_sig[13] == 900.0f);
    CHECK(g_sig[14] == 22.0f);
    CHECK(g_sig[12] == 3.0f);

    // A call costs only its body: the argument computed in place is the
    // parameter, and the return that ends the body jumps nowhere.
    {
        const auto r = compile("local function sq(x) return x * x end\n"
                               "function on_tick() setSig(\"Out A\", sq(3)) end");
        CHECK(r.ok && r.instructionCount == 5); // LOADK, MUL, MOV, STORESIG, HALT
    }

    // A function nothing calls is compiled, so its mistakes are reported,
    // and otherwise warned about.
    {
        const auto r = compile("local function idle(x) return x end\nfunction on_tick() end");
        CHECK(r.ok && r.warnings.size() == 1
              && r.warnings.value(0).contains(QStringLiteral("never called")));
    }
    expectReject("local function f() setSig(\"Out A\", nope) end\nfunction on_tick() end",
                 "not declared", "a mistake in a function nothing calls");

    expectReject("local function f(x) return f(x) end\n"
                 "function on_tick() setSig(\"Out A\", f(1)) end",
                 "calls itself", "recursion");
    expectReject("function on_tick() setSig(\"Out A\", g(1)) end\n"
                 "function g(x) return x end",
                 "further down", "a function called above its definition");
    expectReject("local function a() return b() end\nlocal function b() return 1 end\n"
                 "function on_tick() setSig(\"Out A\", a()) end",
                 "further down", "a function calling one defined below it");
    expectReject("local function f(x) return x end\n"
                 "function on_tick() setSig(\"Out A\", f(1, 2)) end",
                 "takes 1 argument", "too many arguments");
    expectReject("local function f(x, y) return x end\n"
                 "function on_tick() setSig(\"Out A\", f(1)) end",
                 "takes 2 argument", "too few arguments");
    expectReject("local function f(x) return x, x end\n"
                 "function on_tick() setSig(\"Out A\", f(1)) end",
                 "one value", "two values returned");
    expectReject("local function abs(x) return x end\nfunction on_tick() end",
                 "built in", "a function named like an intrinsic");
    expectReject("local function count() return 1 end\nfunction on_tick() end",
                 "built in", "a function named like a frame function");
    expectReject("local function f() return 1 end\nfunction on_tick() local g = f end",
                 "is a function", "a function used as a value");
    expectReject("local function f() return 1 end\nfunction on_tick() f = 2 end",
                 "cannot be assigned", "assigning to a function");
    expectReject("local function f() return 1 end\nfunction on_tick() local f = 2 end",
                 "function's name", "a local named like a function");
    expectReject("local function f(x) return x end\nfunction f(y) return y end\n"
                 "function on_tick() end",
                 "more than once", "a function defined twice");
    expectReject("local c = state(0)\nlocal function c() return 1 end\nfunction on_tick() end",
                 "already declared", "a function named like a state");
    expectReject("local function c() return 1 end\nlocal c = state(0)\nfunction on_tick() end",
                 "already a function", "a state named like a function");
    expectReject("local function f() return y end\n"
                 "function on_tick() local y = 1 setSig(\"Out A\", f()) end",
                 "a function sees", "the caller's locals are not the function's");
    expectReject("local function f() return c end\nlocal c = state(0)\n"
                 "function on_tick() setSig(\"Out A\", f()) end",
                 "not declared", "state declared below the function");
    expectReject("local function on_tick() end", "cannot be local", "a local on_tick");
    expectReject("local function f(...) return 1 end\nfunction on_tick() end",
                 "varargs", "varargs");
    expectReject("function t.x() end\nfunction on_tick() end", "plain name",
                 "a function stored in a table");
    expectReject("function on_tick()\n  local function g() end\nend",
                 "top level", "a function inside the hook");
    expectReject("function on_tick()\n  local g = function() end\nend",
                 "top level", "an anonymous function");
    expectReject("local f = function() return 1 end\nfunction on_tick() end",
                 "local function f", "an anonymous function at the top");

    // A long function called in many places runs out of instructions, and
    // the message says why.
    {
        QString src = QStringLiteral("local function long(x)\n");
        for (int i = 0; i < 40; ++i)
            src += QStringLiteral("  x = x * 2 + %1\n").arg(i);
        src += QStringLiteral("  return x\nend\nfunction on_tick()\n");
        for (int i = 0; i < 8; ++i)
            src += QStringLiteral("  setSig(\"Out A\", long(%1))\n").arg(i);
        src += QStringLiteral("end\n");
        const auto r = ct::ScriptCompiler::compile(src, symbols());
        CHECK(!r.ok && r.error.contains(QStringLiteral("copy of its body")));
    }
}

// A function that reads a buffer and sends a message declared above it.
void testFramesInFunctions()
{
    std::memset(g_sig, 0, sizeof(g_sig));
    const char *src = R"(
        local keypad = buffer("Keypad Status", 8)
        local reply = message("Keypad Reply")
        local function answer(code)
            setByte(reply, 0, code)
            setByte(reply, 1, byte(keypad, 1) ~ 0xFF)
            return send(reply)
        end
        function on_tick()
            while count(keypad) > 0 do
                if byte(keypad, 0) == 0x40 then setSig("Out A", answer(0x43)) end
                pop(keypad)
            end
        end
    )";
    if (!loadFrames(src))
        return;
    frameIn(0, 0x123, {0x40, 0x0F});
    frameIn(0, 0x123, {0x41, 0x0F});
    tickOnce();
    CHECK(g_sends.size() == 1);
    if (g_sends.size() == 1)
        CHECK(quint8(g_sends[0].data[0]) == 0x43 && quint8(g_sends[0].data[1]) == 0xF0);
    CHECK(g_sig[13] == 1.0f);
}

} // namespace

int main()
{
    const ScriptHost host = { hostRead, hostWrite };
    script_exec_init(&host);

    testArithmeticRoundTrip();
    testComparisonsAndLogic();
    testBranching();
    testStateMachine();
    testStateInitialiser();
    testLoops();
    testRunawayLoopIsBudgetKilled();
    testRejections();
    testRegisterExhaustion();
    testRealisticFanController();
    testBitwiseOperators();
    testFunctions();

    static const ScriptFrameHost frames = { recordSend };
    script_exec_set_frame_host(&frames);
    testFramesRoundTrip();
    testFramesFields();
    testFramesRejections();
    testFramesInFunctions();

    if (fails == 0) {
        std::printf("ALL SCRIPT COMPILER TESTS PASSED\n");
    } else {
        std::printf("%d FAILURES\n", fails);
    }
    return fails ? 1 : 0;
}
