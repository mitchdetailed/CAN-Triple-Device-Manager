// Compiling a Lua subset to device bytecode (script_vm.h).
//
// WHY THIS IS NOT "just walk Lua's AST": Lua exposes no AST. Its parser
// (lparser.c) goes straight from source to Lua's own register bytecode, which
// is an internal format with upvalues, closures and metatables, and which
// changes between releases. Reverse-engineering it would be a worse dependency
// than a parser.
//
// So the split is: the embedded Lua is the SYNTAX authority — luaL_loadbuffer
// decides whether the text is valid Lua at all, and its error messages (with
// line numbers) are better than anything worth hand-writing — and the parser
// here is the SUBSET authority, walking the same text to emit bytecode. A
// script therefore fails in one of two clearly different ways: "that is not
// Lua" (from Lua) or "that is Lua this device cannot run" (from here), and the
// second names the construct and why.
//
// The compiler runs script_verify() on its own output before returning. A
// compiler that emitted an image the device would reject is a compiler bug, and
// it should be caught on the desktop rather than by a unit in a vehicle.
//
// ---------------------------------------------------------------------------
// THE LANGUAGE
// ---------------------------------------------------------------------------
//
//   -- Persistent state, declared at file scope. Survives across ticks.
//   local count = state(0)
//   local mode  = state(0)
//
//   function on_tick()
//       local rpm = sig("Engine RPM")        -- read a channel by NAME
//       local hot = rpm > 6000
//
//       if hot then
//           setSig("Fan Request", 1)
//       else
//           setSig("Fan Request", 0)
//       end
//
//       count = count + 1
//       if count >= 100 then count = 0 end
//   end
//
// Channels are addressed by name, resolved here against the configuration's
// signal map — a script that names a channel which does not exist is a compile
// error, not a silent read of slot 0. One exception, said as a warning: for the
// original CAN Triple, sig() of a device channel only a CAN Triple 2.0
// publishes (the supply, vehicle sleep, Device Script Running) is the 0 that
// unit would read, so a script written for a 2.0 still compiles for it;
// setSig() of one is refused.
//
// Available: local variables, arithmetic (+ - * / // %), comparison
// (< <= > >= == ~=), and/or/not, the bitwise operators (& | ~ << >>),
// if/elseif/else, while, numeric for with a CONSTANT step, break, return, the
// script's own functions (below), and the intrinsics
//   sig(name) setSig(name, v) abs min max floor ceil round sqrt
//   clamp(x,lo,hi) lerp(a,b,t) select(c,a,b) wrap(x,lo,hi)
//
// `//` is Lua's floor division: a // b is floor(a / b), and 0 when b is 0 as
// a / 0 is. `%` is NOT Lua's: it keeps the dividend's sign (C's fmod), so
// -1 % 3 is -1 here and 2 in Lua. `&`, `|`, binary `~` (xor) and unary `~`
// (not) work on whole numbers in signed 32 bits: a fraction is cut off toward
// zero, where Lua would refuse it, and a value beyond the range saturates.
// A shift is by a constant from 0 to 31 written in the script: a << n is
// a * 2^n and a >> n is floor(a / 2^n), so a negative number keeps its sign
// where Lua's 64-bit shift would not. Precedence is Lua 5.4's: or, and,
// comparisons, |, ~, &, shifts, + -, * / // %, unary, loosest first. Every
// one compiles to arithmetic the VM already has (MATH_OP_AND/OR/XOR, MUL,
// DIV, FLOOR), so it runs on every firmware that runs scripts.
//
// FUNCTIONS: a script may define its own at the top level, above the code
// that calls them —
//
//   local function scaled(x, k) return x * k + 40 end
//   function on_tick() setSig("Out", scaled(sig("In"), 0.5)) end
//
// (`local function` and `function` mean the same here). The VM has no call
// instruction, so each call is compiled in place: the arguments into fresh
// registers, the body, its value into the caller's register. Hence a function
// cannot call itself; it sees its parameters, its own locals and the state,
// buffers, messages and functions declared above it, never its caller's
// locals; it returns one value, or nil (0) when it returns none; a call passes
// exactly the arguments it names; and every call adds a copy of its body to
// the script's instructions. A function nothing calls is still compiled once,
// so its mistakes are reported, and then warned about.
//
// FRAMES (bytecode version 2; a CAN Triple 2.0 from firmware 2.0.12, which
// says so in its capacity report): messages of Communications, named as there,
// linked at the top level —
//
//   local keypad = buffer("Keypad Status", 8)  -- a receive message's frames
//   local reply  = message("Keypad Reply")      -- a transmit message to send
//
// (buffer(2, "Name") and message(2, "Name") name the bus where two buses have
// a message of that name; a buffer holds 8 frames unless told, up to the
// unit's limit) — and then, in on_tick,
//   count(b) byte(b, i) bits(b, start, len) bitsm sbits sbitsm id(b)
//   length(b) lost(b)                                       read the oldest frame
//   pop(b)                                                  reach the next
//   setByte(m, i, v) setBits(m, start, len, v) setBitsm     set the frame's bytes
//   clear(m) send(m)                                        clear them; send it
// with bit fields in Communications' own numbering (a field's least
// significant bit, DBC style; bits Intel, bitsm Motorola) and constant starts
// and lengths. A script that links nothing compiles to version 1 as it always
// did, so it still runs on every firmware.
//
// TABLES (bytecode version 3; a CAN Triple 2.0 from firmware 2.1.0): a lookup
// table of Calculations > Tables read at inputs of the script's own, named by
// its output channel, with one input per axis —
//
//   local limit = table("Torque Limit", rpm)            -- a 1-axis table
//   local want  = table("Torque Request", rpm, pedal)   -- a 2-axis one
//
// by the unit's own arithmetic (the table's pass and the script read it the
// same way, to the bit), leaving the table's output channel alone. A script
// that reads no table compiles to the version it did before.
//
// Deliberately absent, each a compile error naming itself: Lua's tables ({}),
// strings as values, closures, recursion, functions as values, varargs, goto,
// repeat, `#`, concatenation, and the transcendentals (sin/cos/exp/log/pow and
// `^`). The transcendentals are refused for a specific reason, not squeamishness
// — IEEE-754 does not require them to be correctly rounded, so device libm and
// host libm may differ by an ULP, and a comparison on that difference branches
// differently. Excluding them is what lets the desktop simulator's result be
// trusted on the device (see DETERMINISM in script_vm.h).
//
// `and`/`or` yield 1.0/0.0 rather than Lua's operand values, and do NOT
// short-circuit — unless the right side calls one of the script's functions,
// which can set a channel or send a frame, and then it runs only when it
// decides the answer, as in Lua. Elsewhere not short-circuiting is safe
// because the rest of an expression has no side effects — sig() is a pure
// read and setSig() is a statement — so the only visible difference is the
// value, which the docs state.
#pragma once

#include <QByteArray>
#include <QHash>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>

// device_mapper.h, not just wire_structs.h: mapWithScript() below returns a
// MappingResult. The dependency runs one way — the mapper knows nothing about
// scripting — which is what keeps Lua out of everything that maps.
#include "../model/device_mapper.h"

namespace ct {

class Configuration;

// A message of the configuration a script may link (FRAMES, above): its row in
// the device's message table and what a link to it holds.
struct ScriptMessage {
    QString name;          // its Communications section, as shown there
    int bus = 1;           // 1..3
    int index = 0;         // its row in the message table
    bool transmit = false;
    int bytes = 8;         // its length: what a link to it keeps or sets
    quint32 canId = 0;     // its identifier
    bool extended = false;
    bool fd = false;
    bool uds = false;      // a UDS request's message: its frames are the transport's
    bool active = true;    // its bus is on
    int frames = 1;        // the frames a send of it queues: its compound identifiers, or 1
    bool scriptOnly = false; // sent by the script alone (MSGTX_SCRIPT_ONLY)
    // A transmit message's own channels, which the unit packs over a send's
    // bytes: each one's name and the value slot it is packed from. The
    // simulator records their values at each send (SentFrame::packed).
    struct Packed {
        QString channel;
        quint16 slot = 0;
    };
    QVector<Packed> packed;
};

// Channel name -> device signal slot. Built from the configuration's mapping so
// a script names channels the same way the rest of the program does.
struct ScriptSymbols {
    QHash<QString, quint16> signalIndex;
    // Device channels the target never publishes and the mapping gave no slot:
    // on the original CAN Triple, the ones only a CAN Triple 2.0 has
    // (Channel::canTriple2Only). sig() of one is the 0 it would read there,
    // with a warning; setSig() of one is refused.
    QSet<QString> unpublishedDeviceChannels;
    // The channel table of the firmware the indices were resolved for — the
    // tables' capacity — which is what the device's verifier bounds a script's
    // channel references against. This build's ceiling until a mapping says
    // otherwise.
    int signalSlots = MAX_SIGNALS;
    // The messages a script may link, in message-table order, and what the
    // target allows its links (DeviceCapacity: scriptMaxLinks and the rest).
    // `framesRefusal` is empty where the target runs frame buffers and
    // otherwise says why it does not, which buffer() and message() then
    // answer with.
    QVector<ScriptMessage> messages;
    QString framesRefusal = QStringLiteral("frame buffers need a CAN Triple 2.0");
    int maxLinks = 0;
    int maxDepth = 0;
    int framePool = 0;
    // The lookup tables a script may read (TABLES, above), by their output
    // channel's name in lower case: each one's row in the device's list and its
    // axes. `tablesRefusal` is empty where the target runs table() and
    // otherwise says why it does not, which table() then answers with.
    struct Table {
        QString name; // its output channel, as written
        int index = 0;
        int axes = 1;
    };
    QHash<QString, Table> tables;
    QString tablesRefusal = QStringLiteral("table() needs a CAN Triple 2.0");
    // And the tables as the unit holds them, which the simulator reads
    // (ScriptSimulator::setTables).
    QVector<TableDef> tableDefs;
    QVector<TableChunk> tableData;

    // Build from a configuration by running the device mapper. Returns false
    // with *error when the configuration itself cannot be mapped (the same
    // failure a Send would hit), because a script cannot be resolved against a
    // configuration that has no valid signal layout.
    static bool fromConfiguration(const Configuration &config, ScriptSymbols *out,
                                  QString *error);
    // The same, from a mapping already made (mapWithScript has one).
    static ScriptSymbols fromMapping(const MappingResult &mapped);
};

class ScriptCompiler
{
public:
    struct Result {
        bool ok = false;
        QByteArray image;      // ScriptHeader + bytecode, ready to chunk
        QString error;         // when !ok
        int errorLine = 0;     // 1-based; 0 when not line-specific
        QStringList warnings;

        // Reported so the editor can show the budget picture before anything is
        // sent. straightLineCost is the cost of one pass with every loop taken
        // ZERO times and every branch's cheaper arm chosen: a floor, not a
        // bound. A script with loops can cost far more, which is what the
        // simulator is for — hence loopsPresent, so the UI knows when to say so.
        int instructionCount = 0;
        // stateUsed is what the DEVICE allocates, which is one more than the
        // script declared whenever there are initialisers: the compiler spends a
        // slot on a once-only flag so `state(0)` sets the value on the first
        // tick and not on every one. stateDeclared is what the user wrote, and
        // is what a state view should show — the flag is bookkeeping and would
        // only be a register nobody can explain.
        int stateUsed = 0;
        int stateDeclared = 0;
        int registersUsed = 0;
        quint32 straightLineCost = 0;
        bool loopsPresent = false;

        // The script's links (FRAMES), in link order: the local it was
        // declared as and the message it names. Empty for a script of version
        // 1. framePoolBytes is the RAM their buffers take on the unit
        // (script_frame_pool_bytes), which counts in the configuration's.
        struct Link {
            QString local;       // "keypad"
            ScriptMessage message;
            int depth = 0;       // frames a buffer holds; 0 for a message to send
        };
        QVector<Link> links;
        int framePoolBytes = 0;
    };

    static Result compile(const QString &source, const ScriptSymbols &symbols);

    // Turn the document's script — however it holds one — into the chunks a Send
    // writes, and apply the precedence rule while doing it. This is the ONE
    // place a document's script becomes bytes for a device:
    //
    //   a source          -> compile it; that is the script
    //   a retained image  -> send it back verbatim, byte for byte
    //   neither           -> zero chunks, which is how a script is REMOVED from
    //                        a device: the Send writes the table as it finds it
    //
    // Returns false with *error when the script cannot be sent, and a Send must
    // treat that as blocking rather than as a warning. Two ways it happens:
    //
    //   - the source does not compile. Installing a configuration whose script
    //     does not build would leave the device running the PREVIOUS script
    //     against NEW tables, a combination nobody has tested.
    //   - the retained image does not pass the device's verifier. It is refused
    //     HERE, before the transfer's CLEAR_CONFIG erases the unit, because a
    //     corrupt image written back leaves the device with neither the old
    //     script nor a new one.
    static bool attachTo(const Configuration &config, const ScriptSymbols &symbols,
                         QVector<ScriptChunk> *chunks, QString *error);
};

// mapToDevice() with the document's script attached to tables.scriptChunks —
// compiled from source, or the image a Get retained, whichever the document
// holds. THIS is what a Send, a Verify or anything else comparing against a
// device should call; plain mapToDevice() leaves scriptChunks empty, which reads
// as "this configuration has no script" and would quietly send a document's
// script nowhere, or report a device that has one as differing.
//
// A compile failure — or a retained image the device's verifier refuses — comes
// back as an ordinary entry in MappingResult::errors, so every existing
// `if (!mapped.ok())` path already blocks the Send before anything is erased.
//
// It lives here rather than in device_mapper.cpp because the compiler needs Lua
// and needs the signal map the mapper produces; putting it in the mapper would
// make the dependency circular and drag Lua into every test that links a
// mapping.
MappingResult mapWithScript(const Configuration &config);

} // namespace ct
