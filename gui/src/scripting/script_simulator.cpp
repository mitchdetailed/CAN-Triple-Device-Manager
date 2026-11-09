#include "script_simulator.h"

#include <cstring>

extern "C" {
#include "script_exec.h"
#include "script_vm.h"
}

namespace ct {
namespace {

// The simulated value table. Sized like the TARGET device's — the channel
// count the script was compiled against, handed to load() — so a script that
// writes the highest legal slot behaves the same here, and so script_verify()'s
// max_signals bound means the same thing on both sides. A vector rather than a
// MAX_SIGNALS array because a firmware variant may hold more channels than this
// build's constant, and the one place the Manager still sized itself from the
// constant would otherwise refuse, in the simulator, a script the unit runs.
// Never smaller than the built-in number: a script compiled for a smaller
// variant runs against the larger table without harm, and setSignal() callers
// that predate variants keep their range.
int g_signals = MAX_SIGNALS;
QVector<float> g_sig(MAX_SIGNALS);

float simRead(uint16_t idx) { return idx < g_signals ? g_sig[idx] : 0.0f; }

// Which slots the current tick wrote, so the UI can distinguish "the script set
// this" from "this is the value I seeded". The VM has no notion of this — it is
// purely a simulator affordance — so it is tracked by wrapping the host writer.
QVector<bool> g_written(MAX_SIGNALS);
bool g_trackWrites = false;

void trackingWrite(uint16_t idx, float v)
{
    if (idx < g_signals) {
        g_sig[idx] = v;
        if (g_trackWrites) {
            g_written[idx] = true;
        }
    }
}

void sizeTables(int signalSlots)
{
    g_signals = qMax(signalSlots, int(MAX_SIGNALS));
    g_sig.fill(0.0f, g_signals);
    g_written.fill(false, g_signals);
}

// The script's sends (FRAMES): recorded rather than composed, as there is no
// message table here (SentFrame). The frames each message's send queues on the
// unit, so the tick's cap (SCRIPT_MAX_SENDS) falls where it falls there.
QVector<ScriptSimulator::SentFrame> g_sent;
QHash<quint16, int> g_sendFrames;
QHash<quint16, QVector<quint16>> g_packedSlots;
int g_currentTick = 0;
QHash<quint16, int> g_linkOfMessage; // a transmit message's row -> its link, for the record

uint8_t simSend(uint16_t msg, const uint8_t *data, uint8_t bytes, uint8_t allowed)
{
    const int frames = qMax(1, g_sendFrames.value(msg, 1));
    if (frames > int(allowed))
        return 0;
    ScriptSimulator::SentFrame f;
    f.tick = g_currentTick;
    f.link = g_linkOfMessage.value(msg, -1);
    f.message = msg;
    f.data = QByteArray(reinterpret_cast<const char *>(data), bytes);
    // The values the unit would pack now: it composes the frame at the send.
    for (const quint16 slot : g_packedSlots.value(msg))
        f.packed.append(simRead(slot));
    g_sent.append(f);
    return uint8_t(frames);
}

// The lookup tables a script's table() reads (TABLES): the mapping's Defs and
// the chunks their numbers are in, laid out for script_table_eval as the
// engine's tableShapeOf lays a stored table out, so the answer is the unit's.
QVector<TableDef> g_tableDefs;
QVector<TableChunk> g_tableData;

bool simTableLookup(uint16_t table, float x, float y, float z, float *out)
{
    if (table >= g_tableDefs.size())
        return false;
    const TableDef &d = g_tableDefs[table];
    if (!(d.flags & TABLEFLAG_ACTIVE))
        return false;
    uint32_t xo = 0, yo = 0, zo = 0, vo = 0;
    const uint32_t bytes = tableLayout(d, &xo, &yo, &zo, &vo);
    if (bytes == 0 || bytes > uint32_t(d.chunk_count) * TABLE_CHUNK_BYTES
        || int(d.first_chunk) + int(d.chunk_count) > g_tableData.size())
        return false;
    // One pointer: the chunks are consecutive, as on the unit.
    const uint8_t *block = g_tableData[d.first_chunk].bytes;
    const bool hasY = (d.flags & TABLEFLAG_Y_AXIS) != 0;
    const bool hasZ = (d.flags & TABLEFLAG_Z_AXIS) != 0;
    ScriptTableShape s{};
    s.axes = hasZ ? 3u : (hasY ? 2u : 1u);
    s.sites[0] = block + xo;
    s.sites[1] = block + yo;
    s.sites[2] = block + zo;
    s.values = block + vo;
    s.count[0] = d.x_count;
    s.count[1] = hasY ? d.y_count : 1u;
    s.count[2] = hasZ ? d.z_count : 1u;
    s.type[0] = d.x_type;
    s.type[1] = d.y_type;
    s.type[2] = d.z_type;
    s.dps[0] = d.x_dps;
    s.dps[1] = d.y_dps;
    s.dps[2] = d.z_dps;
    s.value_type = d.value_type;
    s.value_dps = d.value_dps;
    s.interp = uint8_t(((d.flags & TABLEFLAG_X_INTERP) ? 1u : 0u)
                       | ((d.flags & TABLEFLAG_Y_INTERP) ? 2u : 0u)
                       | ((d.flags & TABLEFLAG_Z_INTERP) ? 4u : 0u));
    *out = script_table_eval(&s, x, y, z);
    return true;
}

} // namespace

ScriptSimulator::ScriptSimulator()
{
    static const ScriptHost host = { simRead, trackingWrite };
    script_exec_init(&host);
    static const ScriptFrameHost frames = { simSend };
    script_exec_set_frame_host(&frames);
    static const ScriptTableHost tables = { simTableLookup };
    script_exec_set_table_host(&tables);
    reset();
}

ScriptSimulator::~ScriptSimulator()
{
    // Leave the shared VM with nothing loaded: the image this object owns is
    // about to be freed, and the VM holds pointers into it — and into the pool.
    script_exec_clear();
    script_exec_set_pool(nullptr, 0);
}

quint8 ScriptSimulator::load(const QByteArray &image, int signalSlots)
{
    m_signalSlots = signalSlots;
    m_image.clear();
    reset();
    // The VM keeps POINTERS into the image rather than copying it (on the
    // device it points straight at memory-mapped flash), so the buffer has to
    // outlive the load — hence the member copy.
    m_image = image;
    return loadImage();
}

// The image over a pool its links fit, as the unit carves one for them, and
// its link table for pushFrame and the record of the sends. The VM's verdict.
quint8 ScriptSimulator::loadImage()
{
    // Forget the last image first: the VM still points into its links, and the
    // pool below is laid out afresh over whatever is adopted when it is set —
    // which must not be an image this object has already let go of.
    script_exec_clear();
    m_links.clear();
    g_linkOfMessage.clear();
    const quint32 pool =
        script_frame_pool_bytes(m_image.constData(), quint32(m_image.size()));
    m_pool.fill(0u, int((pool + 3u) / 4u));
    script_exec_set_pool(m_pool.isEmpty() ? nullptr : m_pool.data(), pool);
    const quint8 rc = script_exec_load(m_image.constData(), quint32(m_image.size()),
                                       quint16(g_signals));
    m_loaded = rc == SCRIPT_OK;
    if (!m_loaded || pool == 0u)
        return rc;
    const ScriptHeader *h = script_header(m_image.constData(), quint32(m_image.size()));
    const ScriptLink *links = script_links(m_image.constData());
    for (quint32 i = 0; i < h->links; ++i) {
        m_links.append(Link{links[i].msg, links[i].kind == SCRIPT_LINK_RX});
        if (links[i].kind == SCRIPT_LINK_TX && !g_linkOfMessage.contains(links[i].msg))
            g_linkOfMessage.insert(links[i].msg, int(i));
    }
    return rc;
}

bool ScriptSimulator::linkIsReceive(int link) const
{
    return link >= 0 && link < m_links.size() && m_links[link].receive;
}

int ScriptSimulator::framesHeld(int link) const
{
    return linkIsReceive(link) ? int(script_exec_frames_held(quint8(link))) : 0;
}

quint32 ScriptSimulator::framesLost(int link) const
{
    return linkIsReceive(link) ? script_exec_frames_lost(quint8(link)) : 0u;
}

bool ScriptSimulator::pushFrame(int link, quint32 id, const QByteArray &data, bool extended,
                                bool fd)
{
    if (!m_loaded || !linkIsReceive(link))
        return false;
    const QByteArray bytes = data.left(int(SCRIPT_FRAME_BYTES_MAX));
    script_exec_capture(m_links[link].message, id,
                        quint8((extended ? SCRIPT_CAPTURE_EXTENDED : 0u)
                               | (fd ? SCRIPT_CAPTURE_FD : 0u)),
                        reinterpret_cast<const uint8_t *>(bytes.constData()),
                        quint8(bytes.size()));
    return true;
}

void ScriptSimulator::setSendFrames(const QHash<quint16, int> &framesByMessage)
{
    g_sendFrames = framesByMessage;
}

void ScriptSimulator::setPackedSlots(const QHash<quint16, QVector<quint16>> &slotsByMessage)
{
    g_packedSlots = slotsByMessage;
}

void ScriptSimulator::setTables(const QVector<TableDef> &defs, const QVector<TableChunk> &data)
{
    g_tableDefs = defs;
    g_tableData = data;
}

void ScriptSimulator::setSignal(quint16 index, float value)
{
    if (index < g_signals) {
        g_sig[index] = value;
    }
}

float ScriptSimulator::signal(quint16 index) const
{
    return index < g_signals ? g_sig[index] : 0.0f;
}

void ScriptSimulator::reset()
{
    sizeTables(m_signalSlots);
    m_tick = 0;
    g_sent.clear();
    // Reload rather than merely clearing state, so a reset genuinely reproduces
    // a fresh config load — including re-running the script's state()
    // initialisers on the next tick, and emptying its buffers.
    if (!m_image.isEmpty()) {
        loadImage();
    }
}

ScriptSimulator::TickResult ScriptSimulator::step(const QHash<QString, quint16> &watched)
{
    TickResult r;
    r.tick = m_tick;
    if (!m_loaded) {
        return r;
    }

    g_written.fill(false);
    g_trackWrites = true;
    g_sent.clear();
    g_currentTick = m_tick;
    script_exec_begin_tick();
    r.fault = script_exec_on_tick();
    g_trackWrites = false;
    r.sent = g_sent;
    g_sent.clear();
    for (int i = 0; i < m_links.size(); ++i)
        r.held.append(m_links[i].receive ? framesHeld(i) : -1);
    ++m_tick;

    // The cost the tick actually spent, straight from the VM's own accounting —
    // the same counter that would have faulted it, so what the simulator shows
    // is what the device would charge.
    // The VM's own struct, not wire_structs.h's mirror of it (both are in
    // scope here now that the header names MAX_SIGNALS).
    ::ScriptStatus st{};
    script_exec_status(&st);
    r.cost = st.last_cost;

    for (auto it = watched.constBegin(); it != watched.constEnd(); ++it) {
        ChannelValue cv;
        cv.name = it.key();
        cv.index = it.value();
        cv.value = signal(it.value());
        cv.writtenByScript = it.value() < g_signals && g_written[it.value()];
        r.channels.append(cv);
    }
    std::sort(r.channels.begin(), r.channels.end(),
              [](const ChannelValue &a, const ChannelValue &b) {
                  return a.name.localeAwareCompare(b.name) < 0;
              });

    for (unsigned i = 0; i < SCRIPT_NUM_STATE; ++i) {
        r.state.append(script_exec_state(quint16(i)));
    }
    return r;
}

quint32 ScriptSimulator::budget() const
{
    return scriptTickBudget(); // the target's, while a ScriptCostScope holds one
}

ScriptCostScope::ScriptCostScope(const DeviceCapacity &target)
    : m_costs(target.scriptCosts)
{
    uint32_t count = 0;
    m_previousCosts = script_host_costs(&count);
    m_previousCount = count;
    m_previousBudget = script_tick_budget();
    script_set_host_costs(m_costs.isEmpty()
                              ? nullptr
                              : reinterpret_cast<const uint8_t *>(m_costs.constData()),
                          uint32_t(m_costs.size()));
    script_set_host_budget(uint32_t(qMax(0, target.scriptBudget)));
}

ScriptCostScope::~ScriptCostScope()
{
    script_set_host_costs(m_previousCosts, m_previousCount);
    script_set_host_budget(m_previousBudget);
}

quint32 scriptOpCost(quint8 op)
{
    return script_op_cost(op);
}

quint32 scriptTickBudget()
{
    return script_tick_budget();
}

} // namespace ct
