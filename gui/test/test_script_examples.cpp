// Every device-script example that ships with the program, compiled and run.
//
// The examples in examples/scripts/ are shipped into the installed program and
// offered by the editor's "Load Script…" button, so a user's first contact with
// scripting may well be loading one and pressing Send. An example that does not
// compile, or that the engine kills for exceeding its tick budget, is worse than
// no example at all: it reads as a broken product and the user has no way to know
// the fault is not theirs.
//
// Nothing here knows what any individual script DOES — that is the author's
// business and the comment block at the top of each file. What is checked is the
// contract every one of them must meet:
//
//   * it compiles against the real ScriptCompiler,
//   * the real device VM verifies the image,
//   * and over a long run, on several different input patterns, it never faults
//     and never exceeds SCRIPT_TICK_BUDGET — with the CAN Triple's costs, and
//     again with the CAN Triple 2.0's, read from its firmware's script_vm.h
//     (the table the unit reports), since the help promises both. A public
//     clone, which has that firmware as a binary only, checks the first.
//
// The input patterns matter. A script is easy to write so that it behaves on
// mid-range values and divides by zero on a cold start, so the sweep deliberately
// includes all-zero (every channel unread, engine stopped, vehicle stationary)
// and a saturating value, not just something comfortable.
//
// Symbols are derived from the source itself: every sig("X") and setSig("X") name
// is collected and given a slot. That keeps an example a single self-contained
// file with no companion symbol table to drift out of step with it.

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QRegularExpression>
#include <QString>
#include <QStringList>

#include <cstdio>
#include <optional>

#include "../src/scripting/script_compiler.h"
#include "../src/scripting/script_simulator.h"

#include "script_vm.h"

static int fails = 0;

#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);              \
            ++fails;                                                                 \
        }                                                                            \
    } while (0)

namespace {

using namespace ct;

// Every channel the script names, in the order first seen. Both sig() and
// setSig() take a literal name — the compiler requires it — so a regular
// expression over the source is a complete answer here, not an approximation.
// The same for the messages a frames example links (buffer() a receive
// message, message() a transmit one, each eight bytes), on a target that runs
// frame buffers as a CAN Triple 2.0 from 2.0.12 does.
ScriptSymbols symbolsFor(const QString &source)
{
    ScriptSymbols syms;
    // Custom delimiter: the pattern itself contains )" which would otherwise
    // end the raw string early.
    static const QRegularExpression re(
        QStringLiteral(R"RX((?:setSig|sig)\s*\(\s*"([^"]*)")RX"));
    quint16 next = 0;
    auto it = re.globalMatch(source);
    while (it.hasNext()) {
        const QString name = it.next().captured(1);
        if (!name.isEmpty() && !syms.signalIndex.contains(name))
            syms.signalIndex.insert(name, next++);
    }
    static const QRegularExpression links(
        QStringLiteral(R"RX(\b(buffer|message)\s*\(\s*(?:\d\s*,\s*)?"([^"]*)")RX"));
    auto l = links.globalMatch(source);
    while (l.hasNext()) {
        const QRegularExpressionMatch m = l.next();
        ScriptMessage msg;
        msg.name = m.captured(2);
        msg.index = int(syms.messages.size());
        msg.transmit = m.captured(1) == QLatin1String("message");
        msg.canId = 0x100u + quint32(msg.index);
        syms.messages.append(msg);
    }
    syms.framesRefusal.clear();
    syms.maxLinks = int(SCRIPT_MAX_LINKS);
    syms.maxDepth = int(SCRIPT_MAX_DEPTH);
    syms.framePool = int(SCRIPT_FRAME_POOL_MAX);
    return syms;
}

struct Pattern {
    const char *what;
    float value;
};

// Seeds applied to every channel at once. All-zero is the cold-start case that
// finds unguarded division; the large value finds accumulators that saturate or
// wrap.
const Pattern kPatterns[] = {
    { "all zero", 0.0f },
    { "all one", 1.0f },
    { "mid-range", 100.0f },
    { "large", 4000.0f },
};

// The CAN Triple 2.0's cost model as its firmware states it: script_vm.h's
// SCRIPT_OP_COSTS_INIT and SCRIPT_FRAME_OP_COSTS_INIT, laid out as its
// capacity report lays them (the frame opcodes' costs from 0x40), and its
// SCRIPT_TICK_BUDGET. Read from the header rather than copied here, so the
// two cannot drift apart. Only where the build found that header
// (CT_V2_SCRIPT_VM_H): a public clone has the 2.0's firmware as a binary.
#ifdef CT_V2_SCRIPT_VM_H
bool v2CostModel(DeviceCapacity *out)
{
    QFile f(QStringLiteral(CT_V2_SCRIPT_VM_H));
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return false;
    const QString text = QString::fromUtf8(f.readAll());
    const auto table = [&text](const char *macro) {
        QByteArray costs;
        const int at = text.indexOf(QStringLiteral("#define %1 {").arg(QLatin1String(macro)));
        if (at < 0)
            return costs;
        const int open = text.indexOf(QLatin1Char('{'), at);
        const int close = text.indexOf(QLatin1Char('}'), open);
        QString body = text.mid(open + 1, close - open - 1);
        static const QRegularExpression comment(QStringLiteral("/\\*[^*]*\\*/"));
        body.remove(comment);
        body.remove(QLatin1Char('\\'));
        for (const QString &part : body.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
            bool ok = false;
            const int v = part.trimmed().toInt(&ok);
            if (!ok || v < 0 || v > 255)
                return QByteArray();
            costs.append(char(v));
        }
        return costs;
    };
    QByteArray costs = table("SCRIPT_OP_COSTS_INIT");
    const QByteArray frames = table("SCRIPT_FRAME_OP_COSTS_INIT");
    static const QRegularExpression budgetRe(
        QStringLiteral("#define SCRIPT_TICK_BUDGET\\s+(\\d+)u"));
    const QRegularExpressionMatch budget = budgetRe.match(text);
    if (costs.size() < 0x2F || costs.size() > SCRIPT_FRAME_OPCODE_FIRST || frames.isEmpty()
        || !budget.hasMatch())
        return false;
    costs.append(QByteArray(SCRIPT_FRAME_OPCODE_FIRST - costs.size(), char(1)));
    costs.append(frames);
    out->scriptCosts = costs;
    out->scriptBudget = budget.captured(1).toInt();
    return out->scriptBudget > 0;
}
#endif

DeviceCapacity g_v2;
// Whether g_v2 holds the CAN Triple 2.0's cost model (CT_V2_SCRIPT_VM_H).
bool g_haveV2 = false;

void checkExample(const QString &path)
{
    const QString name = QFileInfo(path).fileName();

    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        std::printf("FAIL  %s: cannot read\n", qPrintable(name));
        ++fails;
        return;
    }
    const QString source = QString::fromUtf8(f.readAll());
    f.close();

    const ScriptSymbols syms = symbolsFor(source);
    const ScriptCompiler::Result r = ScriptCompiler::compile(source, syms);
    if (!r.ok) {
        std::printf("FAIL  %s: does not compile: %s\n", qPrintable(name),
                    qPrintable(r.error));
        ++fails;
        return;
    }

    ScriptSimulator sim;
    const quint8 verify = sim.load(r.image);
    if (verify != SCRIPT_OK) {
        std::printf("FAIL  %s: the device verifier rejects it (code %u)\n",
                    qPrintable(name), unsigned(verify));
        ++fails;
        return;
    }

    // What to read back — every channel, so the simulator reports them all.
    QHash<QString, quint16> watched = syms.signalIndex;

    // Each unit's cost model in turn: the CAN Triple's, the VM's own, then the
    // CAN Triple 2.0's where this tree has it.
    quint32 peaks[2] = { 0, 0 };
    for (int model = 0; model < (g_haveV2 ? 2 : 1); ++model) {
        const char *unit = model == 0 ? "CAN Triple" : "CAN Triple 2.0";
        std::optional<ScriptCostScope> costs;
        if (model == 1)
            costs.emplace(g_v2);
        quint32 &peak = peaks[model];
        for (const Pattern &p : kPatterns) {
            sim.reset();
            for (auto it = syms.signalIndex.constBegin(); it != syms.signalIndex.constEnd(); ++it)
                sim.setSignal(it.value(), p.value);

            // Long enough for a slow accumulator or a multi-tick state machine to
            // come round several times: 500 ticks is five seconds of device time.
            for (int tick = 0; tick < 500; ++tick) {
                // A frames example's buffers: a frame a tick, of the pattern's
                // value in every byte, and every other tick one whose first byte
                // is the 0x40 a request starts with, so the paths that answer run.
                for (int link = 0; link < sim.linkCount(); ++link) {
                    if (!sim.linkIsReceive(link))
                        continue;
                    QByteArray frame(8, char(quint8(qBound(0.0f, p.value, 255.0f))));
                    if (tick % 2 == 0)
                        frame[0] = char(0x40);
                    sim.pushFrame(link, 0x100u + quint32(link), frame);
                }
                const ScriptSimulator::TickResult t = sim.step(watched);
                peak = qMax(peak, t.cost);
                if (t.fault != 0) {
                    std::printf("FAIL  %s: fault %u on tick %d with %s inputs on a %s "
                                "(cost %u)\n",
                                qPrintable(name), unsigned(t.fault), tick, p.what, unit,
                                unsigned(t.cost));
                    ++fails;
                    return;
                }
                if (t.cost > sim.budget()) {
                    std::printf("FAIL  %s: cost %u exceeds a %s's %u budget with %s inputs\n",
                                qPrintable(name), unsigned(t.cost), unit,
                                unsigned(sim.budget()), p.what);
                    ++fails;
                    return;
                }
            }
        }
    }

    if (g_haveV2)
        std::printf("  ok  %-28s %4d instructions, peak cost %4u / %u, on a CAN Triple 2.0 "
                    "%4u / %u\n",
                    qPrintable(name), r.instructionCount, unsigned(peaks[0]),
                    unsigned(SCRIPT_TICK_BUDGET), unsigned(peaks[1]),
                    unsigned(g_v2.scriptBudget));
    else
        std::printf("  ok  %-28s %4d instructions, peak cost %4u / %u\n", qPrintable(name),
                    r.instructionCount, unsigned(peaks[0]), unsigned(SCRIPT_TICK_BUDGET));
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);

    const QString dir = argc > 1 ? QString::fromLocal8Bit(argv[1])
                                 : QStringLiteral(CT_EXAMPLES_DIR);
    QDir d(dir);
    const QStringList files = d.entryList({QStringLiteral("*.lua")}, QDir::Files, QDir::Name);

    // A sweep over an empty directory passes every assertion in it and proves
    // nothing — the one way this test could rot into a no-op is by being pointed
    // somewhere the examples are not. So the count is itself an assertion.
    if (files.isEmpty()) {
        std::printf("FAIL  no example scripts found in %s\n", qPrintable(d.absolutePath()));
        return 1;
    }
    std::printf("examples in %s\n", qPrintable(d.absolutePath()));
#ifdef CT_V2_SCRIPT_VM_H
    if (!v2CostModel(&g_v2)) {
        std::printf("FAIL  cannot read the CAN Triple 2.0's costs from %s\n", CT_V2_SCRIPT_VM_H);
        return 1;
    }
    g_haveV2 = true;
#else
    std::printf("the CAN Triple 2.0's firmware source is not in this tree: the CAN Triple's "
                "costs only\n");
#endif

    for (const QString &f : files)
        checkExample(d.filePath(f));

    if (fails == 0) {
        std::printf("test_script_examples: %lld example(s), all compile and stay in budget\n",
                    static_cast<long long>(files.size()));
        return 0;
    }
    std::printf("test_script_examples: %d check(s) failed\n", fails);
    return 1;
}
