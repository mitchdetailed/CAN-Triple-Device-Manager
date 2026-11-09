#include "script_compiler.h"

#include <QVector>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "../model/channel_catalog.h"
#include "../model/configuration.h"
#include "../model/device_mapper.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
#include "script_vm.h"
}

namespace ct {

static_assert(SCRIPT_VERSION_TABLES == unsigned(SCRIPT_VERSION_WITH_TABLES),
              "the capacity's table() version is the VM's");

// ---------------------------------------------------------------- symbols

// The frames a send of transmit message `m` queues on the unit: one per
// compound identifier its active channels name — the engine's
// collectMuxIdentifiers, which keys on the offset, the masked identifier and
// the mask — and one for a message that has none.
static int sendFramesOf(const DeviceTables &tables, int m)
{
    struct Ident {
        int offset;
        quint32 id;
        quint32 mask;
    };
    QVector<Ident> seen;
    const bool wide = tables.capacity.wideMessageIndex();
    for (int i = 0; i < tables.signalConfigs.size(); ++i) {
        const CanSignalConfig &s = tables.signalConfigs[i];
        if (!sigIsActive(s) || sigMsgIdx(s, wide) != m)
            continue;
        const quint32 high = signalMuxHighOf(tables, i);
        const quint32 mask = quint32(s.mux_mask) | (high & 0xFFFF0000u);
        if (mask == 0u)
            continue;
        const quint32 id = (quint32(s.mux_id) | (high << 16)) & mask;
        const int offset = sigMuxByteOffset(s);
        const bool known = std::any_of(seen.cbegin(), seen.cend(), [&](const Ident &k) {
            return k.offset == offset && k.id == id && k.mask == mask;
        });
        if (!known && seen.size() < MAX_TX_MUX_IDS)
            seen.append(Ident{offset, id, mask});
    }
    return seen.isEmpty() ? 1 : int(seen.size());
}

// The mapper's signal table IS the device's: index i in this list is signal slot
// i on the unit, so a script's sig("name") and the running firmware agree by
// construction rather than by a second lookup table. Its message table is the
// device's in the same way, for buffer() and message().
static ScriptSymbols symbolsFromMapping(const MappingResult &mapped)
{
    const DeviceTables &tables = mapped.tables;
    ScriptSymbols out;
    // The unit's channel table: its capacity, or on one that takes a plan the
    // channels this configuration declares, which is every slot the mapper
    // made (the unit verifies a script against exactly that many).
    out.signalSlots = tables.capacity.plansTables()
                          ? int(tables.signalConfigs.size())
                          : tables.capacity.capacityOf(DeviceTable::Signals);
    for (int i = 0; i < tables.signalConfigs.size(); ++i) {
        const auto &sig = tables.signalConfigs[i];
        // The label list when it has the name (the whole of it: a CAN Triple
        // 2.0 keeps 32 bytes, the record's field 31), else the field.
        const QString name =
            (i < tables.signalLabels.size() && !tables.signalLabels[i].isEmpty())
                ? QString::fromUtf8(tables.signalLabels[i])
                : QString::fromUtf8(sig.label, qstrnlen(sig.label, SIGNAL_LABEL_LEN));
        if (!name.isEmpty()) {
            out.signalIndex.insert(name, quint16(i));
        }
    }
    // A channel's own slot wins over every other record that carries its name.
    // A transmitted channel has two: its slot, which everything that computes
    // it writes and the composer packs from, and a record bound to the message
    // that carries the same name and points back at the slot (tx_source). Left
    // to the order above, a channel that is only transmitted resolved to that
    // record, so setSig() wrote a slot nothing packs and sig() read one nothing
    // writes.
    for (auto it = mapped.signalToChannel.constBegin(); it != mapped.signalToChannel.constEnd();
         ++it) {
        if (!it.value().isEmpty() && it.key() >= 0 && it.key() < tables.signalConfigs.size())
            out.signalIndex.insert(it.value(), quint16(it.key()));
    }
    // The device channels this target never publishes and the mapping left
    // without a slot: on the original CAN Triple, the CAN Triple 2.0's own
    // (Channel::canTriple2Only).
    for (const Channel &c : ChannelCatalog::deviceChannels())
        if (c.canTriple2Only && !tables.capacity.isCanTriple2() && !out.signalIndex.contains(c.name))
            out.unpublishedDeviceChannels.insert(c.name);

    // The messages, by their sections' names, and what the target lets a
    // script's links take of them (FRAMES, script_compiler.h).
    const DeviceCapacity &cap = tables.capacity;
    for (int m = 0; m < tables.messages.size(); ++m) {
        const CanMessageConfig &msg = tables.messages[m];
        ScriptMessage sm;
        sm.name = mapped.messageToSection.value(m);
        if (sm.name.isEmpty()) {
            sm.name = (m < tables.messageLabels.size() && !tables.messageLabels[m].isEmpty())
                          ? QString::fromUtf8(tables.messageLabels[m])
                          : QString::fromUtf8(msg.label, qstrnlen(msg.label, sizeof(msg.label)));
        }
        sm.bus = msg.src_bus;
        sm.index = m;
        sm.transmit = (msg.flags & MSGFLAG_TRANSMIT) != 0;
        sm.fd = (msg.flags & MSGFLAG_FD) != 0;
        sm.canId = msg.can_id;
        sm.extended = (msg.flags & MSGFLAG_EXTENDED) != 0;
        sm.bytes = msg.dlc > 0 ? qMin(int(msg.dlc), 64) : (sm.fd ? 64 : 8);
        sm.uds = (msg.tx_trigger_flags & (sm.transmit ? MSGTX_UDS_REQUEST : MSGRX_UDS_RESPONSE)) != 0;
        sm.active = (msg.flags & MSGFLAG_ACTIVE) != 0;
        sm.scriptOnly = sm.transmit && (msg.tx_trigger_flags & MSGTX_SCRIPT_ONLY) != 0;
        sm.frames = sm.transmit ? sendFramesOf(tables, m) : 1;
        out.messages.append(sm);
    }
    // Each transmit message's channels, by the slot the unit packs each from
    // (tx_source): the record bound to the message carries the channel's name
    // and points back at the channel's own slot. A selector-only record carries
    // no value, and a channel in several of a compound message's identifiers
    // is listed once.
    const bool wide = cap.wideMessageIndex();
    for (int i = 0; i < tables.signalConfigs.size(); ++i) {
        const CanSignalConfig &s = tables.signalConfigs[i];
        const quint16 m = sigMsgIdx(s, wide);
        if (!sigIsActive(s) || sigSelectorOnly(s) || m == SIG_MSG_NONE
            || int(m) >= out.messages.size() || !out.messages[m].transmit)
            continue;
        const int slot = (s.tx_source != 0 && int(s.tx_source) - 1 < tables.signalConfigs.size())
                             ? int(s.tx_source) - 1
                             : i;
        QString name = mapped.signalToChannel.value(slot);
        if (name.isEmpty())
            name = (i < tables.signalLabels.size() && !tables.signalLabels[i].isEmpty())
                       ? QString::fromUtf8(tables.signalLabels[i])
                       : QString::fromUtf8(s.label, qstrnlen(s.label, SIGNAL_LABEL_LEN));
        QVector<ScriptMessage::Packed> &packed = out.messages[m].packed;
        const bool listed = std::any_of(packed.cbegin(), packed.cend(),
                                        [&](const ScriptMessage::Packed &p) {
                                            return p.slot == quint16(slot);
                                        });
        if (!listed)
            packed.append(ScriptMessage::Packed{name, quint16(slot)});
    }
    out.maxLinks = cap.scriptMaxLinks;
    out.maxDepth = cap.scriptMaxDepth;
    out.framePool = cap.scriptFramePool;
    if (cap.scriptFrames())
        out.framesRefusal.clear();
    else if (cap.isCanTriple2())
        out.framesRefusal = QStringLiteral(
            "frame buffers need CAN Triple 2.0 firmware 2.0.12 or later - choose it in "
            "File > Target Firmware");
    else
        out.framesRefusal = QStringLiteral(
            "frame buffers need a CAN Triple 2.0 - choose one in File > Target Firmware");

    // The lookup tables (TABLES, script_compiler.h): each Def the mapper made,
    // by the name of the channel it writes. A table that is switched off made
    // none, and is not there to read.
    for (int k = 0; k < tables.tableDefs.size(); ++k) {
        const TableDef &def = tables.tableDefs[k];
        ScriptSymbols::Table t;
        t.name = mapped.signalToChannel.value(def.dest_signal_idx);
        if (t.name.isEmpty())
            continue;
        t.index = k;
        t.axes = (def.flags & TABLEFLAG_Z_AXIS) ? 3 : (def.flags & TABLEFLAG_Y_AXIS) ? 2 : 1;
        out.tables.insert(t.name.toLower(), t);
    }
    out.tableDefs = tables.tableDefs;
    out.tableData = tables.tableData;
    if (cap.scriptTables())
        out.tablesRefusal.clear();
    else if (cap.isCanTriple2())
        out.tablesRefusal = QStringLiteral(
            "table() needs CAN Triple 2.0 firmware 2.1.0 or later - choose it in "
            "File > Target Firmware");
    else
        out.tablesRefusal = QStringLiteral(
            "table() needs a CAN Triple 2.0 - choose one in File > Target Firmware");
    return out;
}

bool ScriptSymbols::fromConfiguration(const Configuration &config, ScriptSymbols *out,
                                      QString *error)
{
    const MappingResult mapped = mapToDevice(config);
    if (!mapped.ok()) {
        if (error) {
            *error = mapped.errors.join(QStringLiteral("\n"));
        }
        return false;
    }
    *out = symbolsFromMapping(mapped);
    return true;
}

ScriptSymbols ScriptSymbols::fromMapping(const MappingResult &mapped)
{
    return symbolsFromMapping(mapped);
}

namespace {

// An image -> the chunk table a Send writes. Shared by the two ways a document
// can have a script (compiled from source, or retained from a device) so the
// two cannot chunk it differently — which for the retained path is the whole
// feature: re-chunking a retained image has to reproduce the bytes the device
// gave back, not merely something equivalent.
//
// The image is padded to a whole number of chunks with zeros. Padding is
// harmless because the header's code_bytes — not the chunk count — says where
// the code ends; the count only bounds it. Zero happens to decode as an
// arithmetic instruction rather than something structural, but it is never
// reached, and script_verify() checks the bound either way.
// `maxChunks` is the script table of the firmware the document targets — its
// capacity's Script entry — so a variant with a larger table takes a larger
// script, and one with none refuses every script by name.
bool chunkImage(const QByteArray &image, QVector<ScriptChunk> *chunks, QString *error,
                int maxChunks)
{
    const int chunkCount =
        (image.size() + int(sizeof(ScriptChunk)) - 1) / int(sizeof(ScriptChunk));
    if (chunkCount > maxChunks) {
        if (error) {
            *error = QObject::tr("The device script is %1 bytes, more than the "
                                 "%2 bytes this device can store.")
                         .arg(image.size())
                         .arg(maxChunks * int(sizeof(ScriptChunk)));
        }
        return false;
    }
    chunks->resize(chunkCount);
    std::memset(chunks->data(), 0, size_t(chunkCount) * int(sizeof(ScriptChunk)));
    std::memcpy(chunks->data(), image.constData(), size_t(image.size()));
    return true;
}

} // namespace

bool ScriptCompiler::attachTo(const Configuration &config, const ScriptSymbols &symbols,
                              QVector<ScriptChunk> *chunks, QString *error)
{
    chunks->clear();
    const int maxChunks = config.capacity().limitOf(DeviceTable::Script);

    // The precedence rule, at the one place that turns a document's script into
    // bytes for a device. Configuration::setScript() has already made "a source
    // AND a stale retained image" unrepresentable, so this is a two-way branch
    // and not a priority contest: whichever half the document holds is the
    // script, and there is never a second candidate to weigh it against.
    if (!config.hasScriptSource()) {
        const QByteArray &retained = config.scriptBytecode();
        if (retained.isEmpty()) {
            return true; // no script at all: zero chunks, which is what clears one
        }
        // Validated AGAIN, here, and the second check is the one that matters
        // most. The image may have reached this document through a .ct3 written
        // months ago, hand-edited, or truncated by whatever copied it — and the
        // Send that would install it runs AFTER CLEAR_CONFIG has erased the
        // unit. A corrupt image written back leaves the device running neither
        // the old script nor a new one, so the user loses both; refusing before
        // the transfer starts costs them nothing.
        QString reason;
        if (!validateScriptImage(retained, &reason, symbols.signalSlots)) {
            if (error) {
                *error = QObject::tr(
                             "The compiled script kept from a device is not a valid script "
                             "image (%1), so it cannot be sent. Nothing has been written to "
                             "the device. Read the device again, or write a script in the "
                             "Script Editor to replace it.")
                             .arg(reason);
            }
            return false;
        }
        return chunkImage(retained, chunks, error, maxChunks);
    }

    const Result r = compile(config.scriptSource(), symbols);
    if (!r.ok) {
        if (error) {
            *error = r.errorLine > 0
                         ? QObject::tr("Device script, line %1: %2")
                               .arg(r.errorLine).arg(r.error)
                         : QObject::tr("Device script: %1").arg(r.error);
        }
        return false;
    }
    return chunkImage(r.image, chunks, error, maxChunks);
}

MappingResult mapWithScript(const Configuration &config)
{
    MappingResult mapped = mapToDevice(config);
    if (!mapped.ok()) {
        // A configuration that will not map cannot resolve channel names either,
        // so there is nothing useful to say about the script yet — the mapping
        // errors are the ones to fix first.
        return mapped;
    }
    // attachTo runs even when the document has no SOURCE, which it did not used
    // to. It has to: a document whose script is a retained device image has no
    // source at all, and the old early return would have sent it nowhere — the
    // exact silent strip this feature removes, reintroduced one level up.

    // Reuse the map just built rather than calling fromConfiguration(), which
    // would map the whole configuration a second time.
    const ScriptSymbols symbols = symbolsFromMapping(mapped);

    QString error;
    if (!ScriptCompiler::attachTo(config, symbols, &mapped.tables.scriptChunks, &error)) {
        mapped.errors.append(error);
        return mapped;
    }
    // An image with frame links (version 2), however the document came to hold
    // it, goes only to a target that runs them, and links message rows that
    // are there and the kind it says. A compiled one always does; one kept from
    // a device names rows of the configuration it was read with, and the
    // messages may have been edited since.
    if (!mapped.tables.scriptChunks.isEmpty()) {
        const QByteArray image =
            scriptImageFromChunks(mapped.tables.scriptChunks, symbols.signalSlots).image;
        if (image.size() >= int(sizeof(ScriptHeader))) {
            ScriptHeader header{};
            std::memcpy(&header, image.constData(), sizeof(header));
            if (header.version > config.capacity().scriptVersion) {
                // What the newest thing it uses is: lookup tables from version
                // 3 (and maybe frame buffers too), frame buffers at 2.
                const bool tables = header.version >= SCRIPT_VERSION_TABLES;
                mapped.errors.append(QStringLiteral(
                    "Device script: it uses %1 (bytecode version %2), which this "
                    "configuration's target does not run - %3")
                                         .arg(tables ? QStringLiteral("table()")
                                                     : QStringLiteral("frame buffers"))
                                         .arg(header.version)
                                         .arg(tables ? symbols.tablesRefusal
                                                     : symbols.framesRefusal));
                return mapped;
            }
            const int linkAt = int(sizeof(ScriptHeader)) + int(header.code_bytes);
            for (quint32 k = 0; header.version >= SCRIPT_VERSION_FRAMES && k < header.links; ++k) {
                if (linkAt + int((k + 1) * sizeof(ScriptLink)) > image.size())
                    break; // the verifier has refused such an image already
                ScriptLink link{};
                std::memcpy(&link, image.constData() + linkAt + k * sizeof(ScriptLink),
                            sizeof(link));
                const bool tx = link.kind == SCRIPT_LINK_TX;
                if (link.msg >= mapped.tables.messages.size()
                    || ((mapped.tables.messages[link.msg].flags & MSGFLAG_TRANSMIT) != 0) != tx) {
                    mapped.errors.append(QStringLiteral(
                        "Device script: the compiled script kept from a device links message %1 as "
                        "a %2 message, and this configuration has no such message there - its "
                        "messages have changed since it was read. Read the device again, or write "
                        "the script in the Script Editor.")
                                             .arg(link.msg + 1)
                                             .arg(tx ? QStringLiteral("transmit")
                                                     : QStringLiteral("receive")));
                    return mapped;
                }
            }
        }
    }

    // A script that reads an extended device channel reads it by slot, so the
    // mapper's by-name answer (readsExtendedDeviceChannels) cannot have seen
    // it. Asked of the IMAGE rather than the source, because a retained image
    // has no source and reads channels all the same.
    if (!mapped.tables.scriptChunks.isEmpty()) {
        const QByteArray image =
            scriptImageFromChunks(mapped.tables.scriptChunks, symbols.signalSlots).image;
        if (image.size() >= int(sizeof(ScriptHeader))) {
            ScriptHeader header{};
            std::memcpy(&header, image.constData(), sizeof(header));
            const int count = qMin(int(header.code_bytes),
                                   int(image.size() - int(sizeof(ScriptHeader))))
                              / int(SCRIPT_INSTR_SIZE);
            for (int i = 0; i < count; ++i) {
                ScriptInstr instr{};
                std::memcpy(&instr,
                            image.constData() + sizeof(ScriptHeader) + i * SCRIPT_INSTR_SIZE,
                            sizeof(instr));
                // A table it reads is a row of the lookup-table list, which a
                // compiled one names from this mapping; one kept from a device
                // names the rows of the configuration it was read with.
                if (instr.op == SCRIPT_OP_TABLE
                    && int(SCRIPT_TABLE_INDEX(instr.imm)) >= mapped.tables.tableDefs.size()) {
                    mapped.errors.append(QStringLiteral(
                        "Device script: the compiled script kept from a device reads lookup "
                        "table %1, and this configuration has no such table - its tables "
                        "have changed since it was read. Read the device again, or write the "
                        "script in the Script Editor.")
                                             .arg(SCRIPT_TABLE_INDEX(instr.imm) + 1));
                    return mapped;
                }
                if (instr.op != SCRIPT_OP_LOADSIG)
                    continue;
                for (int k = 0; k < DEVCH_EXT_COUNT; ++k) {
                    if (mapped.tables.deviceChannelsExt.signal_idx[k] != instr.imm)
                        continue;
                    mapped.readsExtendedDeviceChannels = true;
                    if (!mapped.extendedDeviceChannelsRead.contains(DEVCH_EXT_BASE + k))
                        mapped.extendedDeviceChannelsRead.append(DEVCH_EXT_BASE + k);
                }
            }
        }
    }
    return mapped;
}

namespace {

// ---------------------------------------------------------------- lexer

enum class T {
    End, Name, Number, String,
    // keywords
    Local, Function, If, Then, ElseIf, Else, While, Do, For, End_, Return, Break,
    And, Or, Not, True, False, Nil,
    // symbols
    Assign, Eq, Ne, Lt, Le, Gt, Ge,
    Plus, Minus, Star, Slash, Percent, Caret, Hash, Concat,
    Amp, Pipe, Tilde, Shl, Shr, DSlash, // & | ~ << >> //
    LParen, RParen, Comma, Semi,
    // anything the subset does not use but Lua does (tables, etc.)
    Unsupported,
};

struct Token {
    T type = T::End;
    QString text;
    double number = 0;
    int line = 1;
};

class Lexer
{
public:
    explicit Lexer(const QString &src) : m_src(src) {}

    // Throws QString on a lex error (caught by the compiler's try).
    Token next()
    {
        skipSpaceAndComments();
        Token t;
        t.line = m_line;
        if (m_pos >= m_src.size()) {
            t.type = T::End;
            return t;
        }
        const QChar c = m_src[m_pos];

        if (c.isLetter() || c == QLatin1Char('_')) {
            const int start = m_pos;
            while (m_pos < m_src.size()
                   && (m_src[m_pos].isLetterOrNumber() || m_src[m_pos] == QLatin1Char('_'))) {
                ++m_pos;
            }
            t.text = m_src.mid(start, m_pos - start);
            t.type = keyword(t.text);
            return t;
        }
        if (c.isDigit() || (c == QLatin1Char('.') && m_pos + 1 < m_src.size()
                            && m_src[m_pos + 1].isDigit())) {
            const int start = m_pos;
            bool hex = false;
            if (c == QLatin1Char('0') && m_pos + 1 < m_src.size()
                && (m_src[m_pos + 1] == QLatin1Char('x') || m_src[m_pos + 1] == QLatin1Char('X'))) {
                hex = true;
                m_pos += 2;
                while (m_pos < m_src.size() && isHex(m_src[m_pos])) {
                    ++m_pos;
                }
            } else {
                while (m_pos < m_src.size()
                       && (m_src[m_pos].isDigit() || m_src[m_pos] == QLatin1Char('.')
                           || m_src[m_pos] == QLatin1Char('e') || m_src[m_pos] == QLatin1Char('E')
                           || ((m_src[m_pos] == QLatin1Char('+') || m_src[m_pos] == QLatin1Char('-'))
                               && (m_src[m_pos - 1] == QLatin1Char('e')
                                   || m_src[m_pos - 1] == QLatin1Char('E'))))) {
                    ++m_pos;
                }
            }
            const QString text = m_src.mid(start, m_pos - start);
            bool okNum = false;
            t.number = hex ? double(text.mid(2).toULongLong(&okNum, 16)) : text.toDouble(&okNum);
            if (!okNum) {
                fail(QStringLiteral("'%1' is not a number I can read").arg(text));
            }
            t.type = T::Number;
            t.text = text;
            return t;
        }
        if (c == QLatin1Char('"') || c == QLatin1Char('\'')) {
            const QChar quote = c;
            ++m_pos;
            QString s;
            while (m_pos < m_src.size() && m_src[m_pos] != quote) {
                if (m_src[m_pos] == QLatin1Char('\\') && m_pos + 1 < m_src.size()) {
                    ++m_pos; // the syntax pre-check already validated escapes
                }
                s += m_src[m_pos];
                ++m_pos;
            }
            if (m_pos >= m_src.size()) {
                fail(QStringLiteral("unterminated string"));
            }
            ++m_pos;
            t.type = T::String;
            t.text = s;
            return t;
        }

        ++m_pos;
        switch (c.unicode()) {
        case '+': t.type = T::Plus; break;
        case '-': t.type = T::Minus; break;
        case '*': t.type = T::Star; break;
        case '/':
            if (peek('/')) { ++m_pos; t.type = T::DSlash; } else { t.type = T::Slash; }
            break;
        case '%': t.type = T::Percent; break;
        case '&': t.type = T::Amp; break;
        case '|': t.type = T::Pipe; break;
        case '^': t.type = T::Caret; break;
        case '#': t.type = T::Hash; break;
        case '(': t.type = T::LParen; break;
        case ')': t.type = T::RParen; break;
        case ',': t.type = T::Comma; break;
        case ';': t.type = T::Semi; break;
        case '=':
            if (peek('=')) { ++m_pos; t.type = T::Eq; } else { t.type = T::Assign; }
            break;
        case '~':
            if (peek('=')) { ++m_pos; t.type = T::Ne; } else { t.type = T::Tilde; }
            break;
        case '<':
            if (peek('=')) { ++m_pos; t.type = T::Le; }
            else if (peek('<')) { ++m_pos; t.type = T::Shl; }
            else { t.type = T::Lt; }
            break;
        case '>':
            if (peek('=')) { ++m_pos; t.type = T::Ge; }
            else if (peek('>')) { ++m_pos; t.type = T::Shr; }
            else { t.type = T::Gt; }
            break;
        case '.':
            if (peek('.')) { ++m_pos; t.type = T::Concat; }
            else { t.type = T::Unsupported; t.text = QStringLiteral("."); }
            break;
        default:
            t.type = T::Unsupported;
            t.text = QString(c);
            break;
        }
        return t;
    }

    int line() const { return m_line; }

private:
    static bool isHex(QChar c)
    {
        return c.isDigit() || (c.toLower() >= QLatin1Char('a') && c.toLower() <= QLatin1Char('f'));
    }
    bool peek(char c) const
    {
        return m_pos < m_src.size() && m_src[m_pos] == QLatin1Char(c);
    }
    void skipSpaceAndComments()
    {
        for (;;) {
            while (m_pos < m_src.size() && m_src[m_pos].isSpace()) {
                if (m_src[m_pos] == QLatin1Char('\n')) {
                    ++m_line;
                }
                ++m_pos;
            }
            if (m_pos + 1 < m_src.size() && m_src[m_pos] == QLatin1Char('-')
                && m_src[m_pos + 1] == QLatin1Char('-')) {
                while (m_pos < m_src.size() && m_src[m_pos] != QLatin1Char('\n')) {
                    ++m_pos;
                }
                continue;
            }
            return;
        }
    }
    static T keyword(const QString &s)
    {
        if (s == QLatin1String("local")) return T::Local;
        if (s == QLatin1String("function")) return T::Function;
        if (s == QLatin1String("if")) return T::If;
        if (s == QLatin1String("then")) return T::Then;
        if (s == QLatin1String("elseif")) return T::ElseIf;
        if (s == QLatin1String("else")) return T::Else;
        if (s == QLatin1String("while")) return T::While;
        if (s == QLatin1String("do")) return T::Do;
        if (s == QLatin1String("for")) return T::For;
        if (s == QLatin1String("end")) return T::End_;
        if (s == QLatin1String("return")) return T::Return;
        if (s == QLatin1String("break")) return T::Break;
        if (s == QLatin1String("and")) return T::And;
        if (s == QLatin1String("or")) return T::Or;
        if (s == QLatin1String("not")) return T::Not;
        if (s == QLatin1String("true")) return T::True;
        if (s == QLatin1String("false")) return T::False;
        if (s == QLatin1String("nil")) return T::Nil;
        return T::Name;
    }
    [[noreturn]] void fail(const QString &msg) const { throw QStringLiteral("%1").arg(msg); }

    QString m_src;
    int m_pos = 0;
    int m_line = 1;
};

// ---------------------------------------------------------------- compiler

// Thrown for every compile error; carries the line so the editor can point.
struct CompileError {
    QString message;
    int line;
};

// An intrinsic that lowers to a single arithmetic opcode.
struct Intrinsic {
    const char *name;
    uint8_t op;
    int arity;
};

const Intrinsic kIntrinsics[] = {
    { "abs", MATH_OP_ABS, 1 },      { "neg", MATH_OP_NEG, 1 },
    { "sqrt", MATH_OP_SQRT, 1 },    { "floor", MATH_OP_FLOOR, 1 },
    { "ceil", MATH_OP_CEIL, 1 },    { "round", MATH_OP_ROUND, 1 },
    { "min", MATH_OP_MIN, 2 },      { "max", MATH_OP_MAX, 2 },
    { "clamp", MATH_OP_CLAMP, 3 },  { "lerp", MATH_OP_LERP, 3 },
    { "select", MATH_OP_SELECT, 3 },{ "wrap", MATH_OP_WRAP, 3 },
};

// Rejected by name, each with the reason. Being explicit beats "unknown
// function 'sin'" — the user needs to know it is a deliberate exclusion and
// why, or they will assume a bug and try harder.
struct Banned {
    const char *name;
    const char *reason;
};

const Banned kBanned[] = {
    { "sin", "trigonometric and exponential functions are not available: IEEE-754 "
             "does not require them to be correctly rounded, so the device and the "
             "desktop simulator could disagree by a rounding step and branch "
             "differently" },
    { "cos", "see sin" }, { "tan", "see sin" }, { "asin", "see sin" },
    { "acos", "see sin" }, { "atan", "see sin" },
    { "exp", "see sin" }, { "log", "see sin" }, { "pow", "see sin" },
    { "print", "scripts have no output; write to a channel with setSig instead" },
    { "require", "scripts cannot load modules" },
    { "pcall", "scripts cannot catch errors" },
};

class Compiler
{
public:
    Compiler(const QString &source, const ScriptSymbols &symbols)
        : m_lex(source), m_symbols(symbols)
    {
    }

    ScriptCompiler::Result run()
    {
        ScriptCompiler::Result r;
        try {
            lexAll();
            advance();
            parseChunk();
            r.image = buildImage();
            r.ok = true;
            r.instructionCount = m_code.size();
            r.stateUsed = m_stateCount;
            r.stateDeclared = m_stateDeclared;
            r.registersUsed = m_maxReg;
            r.straightLineCost = m_straightLineCost;
            r.loopsPresent = m_loopsPresent;
            r.warnings = m_warnings;
            r.links = m_linkInfo;
            r.framePoolBytes = m_poolBytes;
        } catch (const CompileError &e) {
            r.ok = false;
            r.error = e.message;
            r.errorLine = e.line;
        } catch (const QString &e) {
            r.ok = false;
            r.error = e;
            r.errorLine = m_lex.line();
        }
        return r;
    }

private:
    // ------------------------------------------------------------ errors

    [[noreturn]] void fail(const QString &msg) const { throw CompileError{ msg, m_tok.line }; }
    [[noreturn]] void failAt(const QString &msg, int line) const
    {
        throw CompileError{ msg, line };
    }

    // ------------------------------------------------------------ tokens

    // The script is lexed whole before anything is parsed, so a function's
    // body can be read again at each of its calls (FUNCTIONS, below). The
    // tokens end in one End; m_at is the current token's place among them.
    void lexAll()
    {
        for (;;) {
            m_toks.append(m_lex.next());
            if (m_toks.last().type == T::End) {
                return;
            }
        }
    }
    void advance()
    {
        m_prev = m_tok;
        if (m_at + 1 < m_toks.size()) {
            ++m_at;
        }
        m_tok = m_toks[m_at];
    }
    void seek(int at)
    {
        m_at = at;
        m_tok = m_toks[at];
    }
    T peekType() const { return m_at + 1 < m_toks.size() ? m_toks[m_at + 1].type : T::End; }
    bool check(T t) const { return m_tok.type == t; }
    bool accept(T t)
    {
        if (check(t)) { advance(); return true; }
        return false;
    }
    void expect(T t, const char *what)
    {
        if (!accept(t)) {
            fail(QStringLiteral("expected %1").arg(QLatin1String(what)));
        }
    }

    // ------------------------------------------------------------ emit

    int emitInstr(uint8_t op, uint8_t dst, uint8_t a, uint8_t b, uint32_t imm)
    {
        // A function's trial compile (defineFunction) is thrown away, so only
        // the code that stays counts toward the limit.
        if (m_trial == 0 && m_code.size() >= int(SCRIPT_MAX_INSTRUCTIONS)) {
            fail(QStringLiteral("script is too large: over %1 instructions%2")
                     .arg(SCRIPT_MAX_INSTRUCTIONS)
                     .arg(m_expanded ? QStringLiteral(" - every call of a function is a copy "
                                                      "of its body, so a long function called "
                                                      "in many places adds up")
                                     : QString()));
        }
        ScriptInstr in{};
        in.op = op; in.dst = dst; in.a = a; in.b = b; in.imm = imm;
        m_code.append(in);
        // Straight-line cost: what one pass costs with no loop iterating. A
        // floor, and labelled as one — see Result::straightLineCost.
        m_straightLineCost += script_op_cost(op);
        return m_code.size() - 1;
    }
    void patchJump(int at, int target) { m_code[at].imm = uint32_t(target); }
    int here() const { return m_code.size(); }

    // ------------------------------------------------------------ registers

    // Named locals occupy [0, m_localTop); temporaries are allocated above and
    // released at the end of every statement. Nothing spills — there is no
    // stack to spill to — so running out is a compile error that names the
    // limit rather than silently reusing a live register.
    int allocTemp()
    {
        if (m_tempTop >= int(SCRIPT_NUM_REGS)) {
            fail(QStringLiteral(
                     "expression needs more than the %1 available registers - "
                     "split it into steps using local variables%2")
                     .arg(SCRIPT_NUM_REGS)
                     .arg(m_inline.isEmpty() ? QString()
                                             : QStringLiteral(" (a function's arguments and "
                                                              "locals are held until it "
                                                              "returns)")));
        }
        const int r = m_tempTop++;
        if (m_tempTop > m_maxReg) {
            m_maxReg = m_tempTop;
        }
        return r;
    }
    void releaseTemps() { m_tempTop = m_localTop; }

    int declareLocal(const QString &name, bool isState, int stateSlot)
    {
        if (functionNamed(name) >= 0) {
            fail(QStringLiteral("'%1' is a function's name - call the variable something else")
                     .arg(name));
        }
        for (int i = m_locals.size() - 1; i >= m_scopeBase; --i) {
            if (m_locals[i].name == name) {
                fail(QStringLiteral("'%1' is already declared in this scope").arg(name));
            }
        }
        Local l;
        l.name = name;
        l.isState = isState;
        if (isState) {
            l.slot = stateSlot;
        } else {
            if (m_localTop >= int(SCRIPT_NUM_REGS)) {
                fail(QStringLiteral("too many local variables (limit %1)")
                         .arg(SCRIPT_NUM_REGS));
            }
            l.slot = m_localTop++;
            if (m_localTop > m_maxReg) {
                m_maxReg = m_localTop;
            }
        }
        m_locals.append(l);
        m_tempTop = m_localTop;
        return l.slot;
    }

    struct Local {
        QString name;
        int slot = 0;
        bool isState = false;
        // A buffer or a message (FRAMES): its link, and whether it is one to
        // send. Neither a register nor a value; only the frame functions take it.
        int link = -1;
        bool tx = false;
    };
    // In a function's body: its parameters and its own locals, then the file
    // scope declared above its definition - never the locals of the code that
    // called it, as in Lua.
    const Local *findLocal(const QString &name) const
    {
        const int floor = m_inline.isEmpty() ? 0 : m_inline.last().localsBase;
        for (int i = m_locals.size() - 1; i >= floor; --i) {
            if (m_locals[i].name == name) {
                return &m_locals[i];
            }
        }
        if (!m_inline.isEmpty()) {
            for (int i = m_functions[m_inline.last().fn].visible - 1; i >= 0; --i) {
                if (m_locals[i].name == name) {
                    return &m_locals[i];
                }
            }
        }
        return nullptr;
    }

    // ------------------------------------------------------------ chunk

    void parseChunk()
    {
        // File scope carries state declarations and the hook definitions. Order
        // is free, but state must be declared before a hook that uses it, which
        // falls out of single-pass compilation and is worth saying plainly in
        // the error when it bites.
        while (!check(T::End)) {
            if (accept(T::Semi)) {
                continue;
            }
            if (check(T::Local) && peekType() == T::Function) {
                advance();
                parseFunction(/*isLocal=*/true);
            } else if (check(T::Local)) {
                parseFileScopeLocal();
            } else if (check(T::Function)) {
                parseFunction(/*isLocal=*/false);
            } else {
                fail(QStringLiteral(
                    "only 'local <name> = state(<initial>)', buffer(...) and message(...) "
                    "declarations, functions and 'function on_tick() ... end' are allowed at "
                    "the top level"));
            }
        }
        if (m_entryTick < 0) {
            failAt(QStringLiteral("no 'function on_tick() ... end' was defined - a "
                                  "script needs a hook or it would never run"),
                   1);
        }
        for (const Function &f : m_functions) {
            if (f.calls == 0) {
                m_warnings.append(
                    QStringLiteral("'%1' (line %2) is never called").arg(f.name).arg(f.line));
            }
        }
    }

    void parseFileScopeLocal()
    {
        expect(T::Local, "'local'");
        if (!check(T::Name)) {
            fail(QStringLiteral("expected a name after 'local'"));
        }
        const QString name = m_tok.text;
        const int line = m_tok.line;
        advance();
        if (functionNamed(name) >= 0) {
            failAt(QStringLiteral("'%1' is already a function").arg(name), line);
        }
        expect(T::Assign, "'=' - a top-level local must be 'local x = state(0)'");
        if (check(T::Function)) {
            failAt(QStringLiteral("write a function as 'local function %1(...) ... end'").arg(name),
                   line);
        }
        if (check(T::Name)
            && (m_tok.text == QLatin1String("buffer") || m_tok.text == QLatin1String("message"))) {
            parseLinkDeclaration(name, line);
            return;
        }
        if (!(check(T::Name) && m_tok.text == QLatin1String("state"))) {
            failAt(QStringLiteral(
                       "top-level locals must be persistent state: write "
                       "'local %1 = state(0)'. Ordinary locals belong inside a hook.")
                       .arg(name),
                   line);
        }
        advance();
        expect(T::LParen, "'(' after state");
        if (!check(T::Number)) {
            fail(QStringLiteral("state() needs a constant initial value"));
        }
        const double initial = m_tok.number;
        advance();
        expect(T::RParen, "')'");

        if (m_stateCount >= int(SCRIPT_NUM_STATE)) {
            fail(QStringLiteral("too many state variables (limit %1)").arg(SCRIPT_NUM_STATE));
        }
        const int slot = m_stateCount++;
        ++m_stateDeclared;
        declareLocal(name, /*isState=*/true, slot);
        m_stateInit.append(qMakePair(slot, float(initial)));
    }

    // ------------------------------------------------------------ frames

    // `local name = buffer([bus,] "Message"[, depth])` or
    // `local name = message([bus,] "Message")`: a link (script_vm.h, FRAMES),
    // the token at `buffer` or `message`.
    void parseLinkDeclaration(const QString &name, int line)
    {
        const bool tx = m_tok.text == QLatin1String("message");
        const QString fn = m_tok.text;
        advance();
        if (!m_symbols.framesRefusal.isEmpty())
            failAt(QStringLiteral("%1() is not available: %2").arg(fn, m_symbols.framesRefusal),
                   line);
        expect(T::LParen, "'('");
        int bus = 0;
        if (check(T::Number)) {
            bus = parseConstantInt(1, 3, QStringLiteral("the bus (1, 2 or 3)"));
            expect(T::Comma, tx ? "',' - message(bus, \"name\")" : "',' - buffer(bus, \"name\")");
        }
        if (!check(T::String))
            fail(QStringLiteral("%1() needs the message's name from Communications in quotes, "
                                "e.g. %1(\"Keypad Status\")")
                     .arg(fn));
        const QString messageName = m_tok.text;
        const int nameLine = m_tok.line;
        advance();
        int depth = 0;
        if (!tx) {
            depth = int(SCRIPT_DEFAULT_DEPTH);
            if (accept(T::Comma))
                depth = parseConstantInt(1, m_symbols.maxDepth,
                                         QStringLiteral("the frames a buffer holds"));
            if (depth > m_symbols.maxDepth)
                depth = m_symbols.maxDepth;
        }
        expect(T::RParen, "')'");
        const ScriptMessage &message = resolveMessage(messageName, bus, tx, fn, nameLine);

        if (m_links.size() >= m_symbols.maxLinks)
            failAt(QStringLiteral("a script can link at most %1 messages").arg(m_symbols.maxLinks),
                   line);
        ScriptLink link{};
        link.msg = quint16(message.index);
        link.kind = tx ? SCRIPT_LINK_TX : SCRIPT_LINK_RX;
        link.depth = quint8(depth);
        link.bytes = quint8(qBound(1, message.bytes, int(SCRIPT_FRAME_BYTES_MAX)));
        const int pool = m_poolBytes + int(script_link_pool_bytes(&link));
        if (pool > m_symbols.framePool)
            failAt(QStringLiteral("the script's buffers would take %1 bytes, more than the %2 a "
                                  "device script may have: hold fewer frames, e.g. "
                                  "buffer(\"%3\", 4)")
                       .arg(pool)
                       .arg(m_symbols.framePool)
                       .arg(message.name),
                   line);
        m_poolBytes = pool;

        for (int i = m_locals.size() - 1; i >= m_scopeBase; --i)
            if (m_locals[i].name == name)
                failAt(QStringLiteral("'%1' is already declared in this scope").arg(name), line);
        Local l;
        l.name = name;
        l.link = m_links.size();
        l.tx = tx;
        m_locals.append(l);
        m_links.append(link);
        ScriptCompiler::Result::Link info;
        info.local = name;
        info.message = message;
        info.depth = depth;
        m_linkInfo.append(info);
    }

    // The message a link names: by name, on `bus` when it is not 0, of the
    // direction asked for, and one the script may link.
    const ScriptMessage &resolveMessage(const QString &name, int bus, bool tx, const QString &fn,
                                        int line)
    {
        const QString wanted = name.trimmed();
        QVector<int> same, other;
        for (int i = 0; i < m_symbols.messages.size(); ++i) {
            const ScriptMessage &m = m_symbols.messages[i];
            if (m.name.trimmed().compare(wanted, Qt::CaseInsensitive) != 0)
                continue;
            if (bus != 0 && m.bus != bus)
                continue;
            (m.transmit == tx ? same : other).append(i);
        }
        const QString where = bus ? QStringLiteral(" on CAN %1").arg(bus) : QString();
        if (same.isEmpty()) {
            if (!other.isEmpty())
                failAt(tx ? QStringLiteral("'%1'%2 is a receive message: message() takes one to "
                                           "send - to read its frames, link it with buffer()")
                                .arg(name, where)
                          : QStringLiteral("'%1'%2 is a transmit message: buffer() takes a "
                                           "receive message - to send it, link it with message()")
                                .arg(name, where),
                       line);
            failAt(QStringLiteral("no message named '%1'%2 in Communications").arg(name, where),
                   line);
        }
        if (same.size() > 1) {
            QStringList buses;
            for (int i : same)
                buses << QStringLiteral("CAN %1").arg(m_symbols.messages[i].bus);
            failAt(QStringLiteral("'%1' is a message on %2: name its bus, e.g. %3(%4, \"%1\")")
                       .arg(name, buses.join(QStringLiteral(" and ")), fn)
                       .arg(m_symbols.messages[same.first()].bus),
                   line);
        }
        const ScriptMessage &m = m_symbols.messages[same.first()];
        if (m.uds)
            failAt(QStringLiteral("'%1' is a UDS request: its frames are the transport's, so a "
                                  "script cannot link it")
                       .arg(name),
                   line);
        if (tx && m.bytes < 1)
            failAt(QStringLiteral("'%1' has no data bytes to send").arg(name), line);
        if (!m.active)
            m_warnings.append(QStringLiteral("'%1' is on CAN %2, which is Off: %3")
                                  .arg(m.name)
                                  .arg(m.bus)
                                  .arg(tx ? QStringLiteral("send() will send nothing")
                                          : QStringLiteral("its buffer will stay empty")));
        return m;
    }

    // A constant whole number from `lo` to `hi`, as a frame function's bit
    // position or length must be: the device takes them as immediates.
    int parseConstantInt(int lo, int hi, const QString &what)
    {
        if (!check(T::Number))
            fail(QStringLiteral("%1 must be a whole number written in the script, %2 to %3")
                     .arg(what)
                     .arg(lo)
                     .arg(hi));
        const double v = m_tok.number;
        if (v != std::floor(v) || v < lo || v > hi)
            fail(QStringLiteral("%1 must be a whole number from %2 to %3, not %4")
                     .arg(what)
                     .arg(lo)
                     .arg(hi)
                     .arg(m_tok.text));
        advance();
        return int(v);
    }

    // A buffer (tx false) or a message (tx true) as the first argument of a
    // frame function `fn`: its link.
    int parseLinkArgument(bool tx, const QString &fn)
    {
        if (!check(T::Name))
            fail(tx ? QStringLiteral("%1() takes a message declared at the top as "
                                     "local reply = message(\"...\"), e.g. %1(reply)")
                          .arg(fn)
                    : QStringLiteral("%1() takes a buffer declared at the top as "
                                     "local keypad = buffer(\"...\"), e.g. %1(keypad)")
                          .arg(fn));
        const QString name = m_tok.text;
        const Local *local = findLocal(name);
        if (!local || local->link < 0)
            fail(QStringLiteral("'%1' is not a %2 - declare one at the top: local %1 = %3(\"...\")")
                     .arg(name, tx ? QStringLiteral("message") : QStringLiteral("buffer"),
                          tx ? QStringLiteral("message") : QStringLiteral("buffer")));
        if (local->tx != tx)
            fail(tx ? QStringLiteral("'%1' is a buffer of received frames: %2() takes a message "
                                     "to send")
                          .arg(name, fn)
                    : QStringLiteral("'%1' is a message to send: %2() reads a buffer of received "
                                     "frames")
                          .arg(name, fn));
        advance();
        return local->link;
    }

    // `start`, `length` and the byte order of a field of link `link`, checked
    // against its bytes as the device's verifier checks them.
    uint32_t parseField(int link, const QString &fn, bool motorola, bool isSigned, int line)
    {
        expect(T::Comma, "',' - the field's start bit");
        const int start = parseConstantInt(0, 511, QStringLiteral("the start bit"));
        expect(T::Comma, "',' - the field's length in bits");
        const int length = parseConstantInt(1, 32, QStringLiteral("the length"));
        const int bytes = m_links[link].bytes;
        const int first = start / 8;
        const int nbytes = (start % 8 + length + 7) / 8;
        const bool inside =
            motorola ? (first < bytes && first + 1 >= nbytes) : (first + nbytes <= bytes);
        if (!inside)
            failAt(QStringLiteral("%1(%2, %3) leaves the %4 bytes of '%5'%6")
                       .arg(fn)
                       .arg(start)
                       .arg(length)
                       .arg(bytes)
                       .arg(m_linkInfo[link].message.name)
                       .arg(motorola ? QStringLiteral(" (Motorola: from the start bit's byte "
                                                      "toward byte 0)")
                                     : QString()),
                   line);
        return SCRIPT_FIELD(uint32_t(link), uint32_t(start), uint32_t(length),
                            (motorola ? SCRIPT_FIELD_MOTOROLA : 0u)
                                | (isSigned ? SCRIPT_FIELD_SIGNED : 0u));
    }

    // A frame function that is a statement (pop, setByte, setBits, setBitsm,
    // clear, send), its '(' the current token. False when `name` is not one.
    bool parseFrameStatement(const QString &name, int line)
    {
        const bool setBits = name == QLatin1String("setBits");
        const bool setBitsm = name == QLatin1String("setBitsm");
        if (name == QLatin1String("pop")) {
            advance();
            const int link = parseLinkArgument(false, name);
            expect(T::RParen, "')'");
            emitInstr(SCRIPT_OP_RXPOP, 0, 0, 0, uint32_t(link));
            return true;
        }
        if (name == QLatin1String("setByte")) {
            advance();
            const int link = parseLinkArgument(true, name);
            expect(T::Comma, "',' - setByte(message, index, value)");
            const int index = parseExpr(0);
            expect(T::Comma, "',' - setByte(message, index, value)");
            const int value = parseExpr(0);
            expect(T::RParen, "')'");
            emitInstr(SCRIPT_OP_TXBYTE, 0, uint8_t(value), uint8_t(index), uint32_t(link));
            return true;
        }
        if (setBits || setBitsm) {
            advance();
            const int link = parseLinkArgument(true, name);
            const uint32_t field = parseField(link, name, setBitsm, false, line);
            expect(T::Comma, "',' - the value to set");
            const int value = parseExpr(0);
            expect(T::RParen, "')'");
            emitInstr(SCRIPT_OP_TXBITS, 0, uint8_t(value), 0, field);
            return true;
        }
        if (name == QLatin1String("clear")) {
            advance();
            const int link = parseLinkArgument(true, name);
            expect(T::RParen, "')'");
            emitInstr(SCRIPT_OP_TXCLEAR, 0, 0, 0, uint32_t(link));
            return true;
        }
        if (name == QLatin1String("send")) {
            advance();
            const int link = parseLinkArgument(true, name);
            expect(T::RParen, "')'");
            emitInstr(SCRIPT_OP_TXSEND, uint8_t(allocTemp()), 0, 0, uint32_t(link));
            return true;
        }
        return false;
    }

    // A frame function that has a value (count, byte, bits, bitsm, sbits,
    // sbitsm, id, length, lost, send), its '(' already taken: the register
    // holding it, or -1 when `name` is not one.
    int parseFrameValue(const QString &name, int line)
    {
        struct Simple {
            const char *name;
            uint8_t op;
            bool tx;
        };
        static const Simple kSimple[] = {
            { "count", SCRIPT_OP_RXCOUNT, false }, { "id", SCRIPT_OP_RXID, false },
            { "length", SCRIPT_OP_RXLEN, false },  { "lost", SCRIPT_OP_RXLOST, false },
            { "send", SCRIPT_OP_TXSEND, true },
        };
        for (const Simple &s : kSimple) {
            if (name != QLatin1String(s.name))
                continue;
            const int link = parseLinkArgument(s.tx, name);
            expect(T::RParen, "')'");
            const int dst = allocTemp();
            emitInstr(s.op, uint8_t(dst), 0, 0, uint32_t(link));
            return dst;
        }
        if (name == QLatin1String("byte")) {
            const int link = parseLinkArgument(false, name);
            expect(T::Comma, "',' - byte(buffer, index)");
            const int index = parseExpr(0);
            expect(T::RParen, "')'");
            const int dst = allocTemp();
            emitInstr(SCRIPT_OP_RXBYTE, uint8_t(dst), 0, uint8_t(index), uint32_t(link));
            return dst;
        }
        const bool bits = name == QLatin1String("bits"), bitsm = name == QLatin1String("bitsm");
        const bool sbits = name == QLatin1String("sbits"), sbitsm = name == QLatin1String("sbitsm");
        if (bits || bitsm || sbits || sbitsm) {
            const int link = parseLinkArgument(false, name);
            const uint32_t field = parseField(link, name, bitsm || sbitsm, sbits || sbitsm, line);
            expect(T::RParen, "')'");
            const int dst = allocTemp();
            emitInstr(SCRIPT_OP_RXBITS, uint8_t(dst), 0, 0, field);
            return dst;
        }
        return -1;
    }

    // ------------------------------------------------------------ functions
    //
    // FUNCTIONS. A function of the script's own is compiled where it is
    // called: its body's tokens are read again at each call, with fresh
    // registers holding the arguments as its parameters, and `return` leaves
    // the value in a register of the caller's. The VM has no call instruction
    // and needs none, so a script with functions runs on every firmware that
    // runs scripts. What follows from it is said where it bites: a function is
    // defined above the code that calls it, it cannot call itself, and every
    // call adds a copy of its body to the script's instructions.

    // `function name(params)`, after `local` or not: on_tick, or a function of
    // the script's.
    void parseFunction(bool isLocal)
    {
        expect(T::Function, "'function'");
        if (!check(T::Name)) {
            fail(QStringLiteral("expected a function name"));
        }
        const QString name = m_tok.text;
        const int line = m_tok.line;
        advance();
        if (check(T::Unsupported)
            && (m_tok.text == QLatin1String(".") || m_tok.text == QLatin1String(":"))) {
            fail(QStringLiteral("a function's name is a plain name - there are no tables to "
                                "put one in"));
        }
        expect(T::LParen, "'('");
        QStringList params;
        if (!check(T::RParen)) {
            for (;;) {
                if (check(T::Concat) || (check(T::Unsupported) && m_tok.text == QLatin1String("."))) {
                    fail(QStringLiteral("varargs ('...') are not available - name each "
                                        "parameter"));
                }
                if (!check(T::Name)) {
                    fail(QStringLiteral("expected a parameter name"));
                }
                params << m_tok.text;
                advance();
                if (!accept(T::Comma)) {
                    break;
                }
            }
        }
        expect(T::RParen, "')'");

        if (name == QLatin1String("on_rx") || name == QLatin1String("on_tx")) {
            failAt(QStringLiteral(
                       "'%1' is a phase-3 hook this firmware does not run yet - only "
                       "on_tick is available")
                       .arg(name),
                   line);
        }
        if (name == QLatin1String("on_tick")) {
            if (isLocal) {
                failAt(QStringLiteral("the unit calls on_tick, so it cannot be local - write "
                                      "'function on_tick()'"),
                       line);
            }
            if (!params.isEmpty()) {
                failAt(QStringLiteral("hooks take no parameters"), line);
            }
            parseHook(line);
            return;
        }
        if (name.startsWith(QLatin1String("on_"))) {
            failAt(QStringLiteral("'%1' is not a hook - the only hook is on_tick (a function of "
                                  "your own needs a name that does not start with on_)")
                       .arg(name),
                   line);
        }
        defineFunction(name, params, line);
    }

    // A function of the script's, its body the current token: recorded with
    // where its body is, what it sees and how it ends, and compiled once on
    // trial so a mistake in it is reported before anything calls it.
    void defineFunction(const QString &name, const QStringList &params, int line)
    {
        if (reservedName(name)) {
            failAt(QStringLiteral("'%1' is built in - give your function another name").arg(name),
                   line);
        }
        if (functionNamed(name) >= 0) {
            failAt(QStringLiteral("'%1' is defined more than once").arg(name), line);
        }
        if (findLocal(name)) {
            failAt(QStringLiteral("'%1' is already declared").arg(name), line);
        }
        for (int i = 0; i < params.size(); ++i) {
            if (params.indexOf(params[i]) != i) {
                failAt(QStringLiteral("'%1' names two parameters").arg(params[i]), line);
            }
            if (params[i] == name || functionNamed(params[i]) >= 0) {
                failAt(QStringLiteral("parameter '%1' has a function's name").arg(params[i]),
                       line);
            }
        }
        Function f;
        f.name = name;
        f.params = params;
        f.line = line;
        f.body = m_at;
        f.visible = m_locals.size();
        // Its closing `end`, and the `return` that ends its outermost block if
        // one does: Lua allows a return only as the last statement of a block,
        // so that one is the body's last statement.
        int depth = 0;
        int at = f.body;
        for (;; ++at) {
            const T t = m_toks[at].type;
            if (t == T::End) {
                failAt(QStringLiteral("'end' expected to close '%1'").arg(name), line);
            }
            if (t == T::Function || t == T::If || t == T::Do) {
                ++depth;
            } else if (t == T::End_) {
                if (depth == 0) {
                    break;
                }
                --depth;
            } else if (t == T::Return && depth == 0) {
                f.finalReturn = at;
            }
        }
        f.end = at;
        if (f.finalReturn >= 0) {
            const T after = m_toks[f.finalReturn + 1].type;
            f.returnsValue = after != T::End_ && after != T::Semi;
        }
        m_functions.append(f);
        trialCompile(m_functions.size() - 1);
        seek(f.end);
        advance();
    }

    // Function `index`'s body compiled against fresh registers, and the code
    // thrown away: a function nothing calls yet is still checked.
    void trialCompile(int index)
    {
        const int codeMark = m_code.size();
        const uint32_t costMark = m_straightLineCost;
        const bool loopsMark = m_loopsPresent;
        const int maxRegMark = m_maxReg;
        ++m_trial;
        const int result = allocTemp();
        QVector<int> params;
        for (int i = 0; i < m_functions[index].params.size(); ++i) {
            params.append(allocTemp());
        }
        expandBody(index, result, params);
        --m_trial;
        m_code.resize(codeMark);
        m_straightLineCost = costMark;
        m_loopsPresent = loopsMark;
        m_maxReg = maxRegMark;
        releaseTemps();
    }

    // A call of function `index`, its '(' taken: the arguments, then the body
    // compiled in place. Returns the register holding its value when `want`,
    // else -1.
    int callFunction(int index, int line, bool want)
    {
        const QString name = m_functions[index].name;
        for (const InlineFrame &f : m_inline) {
            if (f.fn == index) {
                failAt(QStringLiteral("'%1' calls itself - a function is compiled into each "
                                      "place it is called, so it cannot recurse: use a loop")
                           .arg(name),
                       line);
            }
        }
        if (!m_inline.isEmpty() && index > m_inline.last().fn) {
            failAt(QStringLiteral("define '%1' above '%2', which calls it")
                       .arg(name, m_functions[m_inline.last().fn].name),
                   line);
        }
        ++m_functions[index].calls;
        if (m_trial == 0) {
            m_expanded = true;
        }
        // The value's register first, below the arguments, so it outlives them.
        const int tempMark = m_tempTop;
        const int result = want ? allocTemp() : -1;
        const int argBase = m_tempTop;
        QVector<int> args;
        if (!check(T::RParen)) {
            for (;;) {
                args.append(parseExpr(0));
                if (!accept(T::Comma)) {
                    break;
                }
            }
        }
        expect(T::RParen, "')'");
        const int wanted = m_functions[index].params.size();
        if (args.size() != wanted) {
            failAt(QStringLiteral("'%1' takes %2 argument(s), not %3")
                       .arg(name)
                       .arg(wanted)
                       .arg(args.size()),
                   line);
        }
        // Each parameter is a register of its own: the one an argument was
        // just computed into, or a copy of a variable the caller named, so
        // assigning to a parameter never changes the caller's variable.
        QVector<int> params;
        for (int a : args) {
            if (a >= argBase) {
                params.append(a);
            } else {
                const int r = allocTemp();
                emitInstr(SCRIPT_OP_MOV, uint8_t(r), uint8_t(a), 0, 0);
                params.append(r);
            }
        }
        expandBody(index, result, params);
        m_tempTop = want ? result + 1 : tempMark;
        return result;
    }

    // Function `index`'s body compiled here, its parameters in `params`, its
    // value to `result` (-1: unused). The token position is put back after.
    void expandBody(int index, int result, const QVector<int> &params)
    {
        const Function fn = m_functions[index];
        const int savedAt = m_at;
        const Token savedPrev = m_prev;
        const int savedLocalTop = m_localTop;
        const int savedScopeBase = m_scopeBase;
        const int localsBase = m_locals.size();
        QVector<QVector<int>> savedBreaks;
        savedBreaks.swap(m_breakPatches);

        // Everything the caller holds stays held: the body's statements
        // release their temporaries down to here, not to the caller's locals.
        m_localTop = m_tempTop;
        m_scopeBase = localsBase;
        InlineFrame frame;
        frame.fn = index;
        frame.result = result;
        frame.localsBase = localsBase;
        m_inline.append(frame);
        for (int i = 0; i < fn.params.size(); ++i) {
            Local l;
            l.name = fn.params[i];
            l.slot = params[i];
            m_locals.append(l);
        }
        // Falling off the end returns nil, which is 0; a body whose last
        // statement returns a value never falls off it.
        if (result >= 0 && !fn.returnsValue) {
            emitInstr(SCRIPT_OP_LOADK, uint8_t(result), 0, 0, floatBits(0.0f));
        }
        seek(fn.body);
        parseBlock();
        expect(T::End_, "'end' to close the function");
        for (int at : m_inline.last().returnPatches) {
            patchJump(at, here());
        }
        m_inline.removeLast();
        m_locals.resize(localsBase);
        m_localTop = savedLocalTop;
        m_scopeBase = savedScopeBase;
        m_breakPatches.swap(savedBreaks);
        seek(savedAt);
        m_prev = savedPrev;
    }

    // `return` in a function's body, the token after it current; `at` is the
    // return's own place.
    void returnFromFunction(int at, bool bare)
    {
        const int depth = m_inline.size() - 1;
        const int result = m_inline[depth].result;
        const Function &fn = m_functions[m_inline[depth].fn];
        if (bare) {
            // A bare return gives nil, which is 0: set here unless the value
            // was set to 0 before the body (expandBody).
            if (result >= 0 && fn.returnsValue) {
                emitInstr(SCRIPT_OP_LOADK, uint8_t(result), 0, 0, floatBits(0.0f));
            }
        } else {
            const int v = parseExpr(0);
            if (check(T::Comma)) {
                fail(QStringLiteral("a function returns one value"));
            }
            if (result >= 0 && v != result) {
                emitInstr(SCRIPT_OP_MOV, uint8_t(result), uint8_t(v), 0, 0);
            }
        }
        // The return that ends the body's outermost block falls through to
        // the end; any other jumps there.
        if (at != fn.finalReturn) {
            m_inline[depth].returnPatches.append(emitInstr(SCRIPT_OP_JMP, 0, 0, 0, 0));
        }
    }

    // The function named `name`, or -1.
    int functionNamed(const QString &name) const
    {
        for (int i = 0; i < m_functions.size(); ++i) {
            if (m_functions[i].name == name) {
                return i;
            }
        }
        return -1;
    }

    // The device's own functions, which a function of the script's may not
    // take the name of.
    static bool reservedName(const QString &name)
    {
        static const char *const kNames[] = { "sig",   "setSig",  "state",   "buffer",
                                              "message", "pop",   "setByte", "setBits",
                                              "setBitsm", "clear", "table" };
        for (const char *n : kNames) {
            if (name == QLatin1String(n)) {
                return true;
            }
        }
        for (const Intrinsic &fn : kIntrinsics) {
            if (name == QLatin1String(fn.name)) {
                return true;
            }
        }
        return frameValueName(name);
    }

    // Whether a function `name` is defined after the current token.
    bool definedBelow(const QString &name) const
    {
        for (int i = m_at + 1; i + 1 < m_toks.size(); ++i) {
            if (m_toks[i].type == T::Function && m_toks[i + 1].type == T::Name
                && m_toks[i + 1].text == name) {
                return true;
            }
        }
        return false;
    }

    void parseHook(int line)
    {
        if (m_entryTick >= 0) {
            failAt(QStringLiteral("on_tick is defined more than once"), line);
        }

        // The hook's entry is the first instruction of its prologue.
        m_entryTick = emitStateInitPrologue();

        const int scopeBase = m_locals.size();
        const int savedScopeBase = m_scopeBase;
        m_scopeBase = scopeBase;
        parseBlock();
        expect(T::End_, "'end' to close on_tick");
        closeScope(scopeBase);
        m_scopeBase = savedScopeBase;

        // Patch every `return` to land on the trailing HALT.
        const int haltAt = emitInstr(SCRIPT_OP_HALT, 0, 0, 0, 0);
        for (int at : m_returnPatches) {
            patchJump(at, haltAt);
        }
        m_returnPatches.clear();
    }

    // State variables are initialised on the FIRST tick only. There is no
    // separate init hook, and zeroed state (which is what a fresh load gives)
    // cannot be told from "the user chose 0" — so a sentinel slot records
    // whether the prologue has run. It costs one state slot and four
    // instructions once, which is cheaper than an init-hook opcode in the ABI.
    int emitStateInitPrologue()
    {
        if (m_stateInit.isEmpty()) {
            return here();
        }
        if (m_stateCount >= int(SCRIPT_NUM_STATE)) {
            fail(QStringLiteral("no state slot left for the initialiser flag "
                                "(limit %1)")
                     .arg(SCRIPT_NUM_STATE));
        }
        const int flagSlot = m_stateCount++;
        const int entry = here();

        const int r = allocTemp();
        emitInstr(SCRIPT_OP_LOADST, uint8_t(r), 0, 0, uint32_t(flagSlot));
        const int skip = emitInstr(SCRIPT_OP_JNZ, 0, uint8_t(r), 0, 0); // patched below
        for (const auto &init : m_stateInit) {
            emitInstr(SCRIPT_OP_LOADK, uint8_t(r), 0, 0, floatBits(init.second));
            emitInstr(SCRIPT_OP_STOREST, 0, uint8_t(r), 0, uint32_t(init.first));
        }
        emitInstr(SCRIPT_OP_LOADK, uint8_t(r), 0, 0, floatBits(1.0f));
        emitInstr(SCRIPT_OP_STOREST, 0, uint8_t(r), 0, uint32_t(flagSlot));
        patchJump(skip, here());
        releaseTemps();
        return entry;
    }

    void closeScope(int base)
    {
        while (m_locals.size() > base) {
            if (!m_locals.last().isState && m_locals.last().link < 0) {
                --m_localTop;
            }
            m_locals.removeLast();
        }
        m_tempTop = m_localTop;
    }

    // ------------------------------------------------------------ statements

    void parseBlock()
    {
        for (;;) {
            if (check(T::End_) || check(T::Else) || check(T::ElseIf) || check(T::End)) {
                return;
            }
            parseStatement();
        }
    }

    void parseStatement()
    {
        if (accept(T::Semi)) {
            return;
        }
        if (check(T::Local)) { parseLocalStatement(); return; }
        if (check(T::If))    { parseIf();  return; }
        if (check(T::While)) { parseWhile(); return; }
        if (check(T::For))   { parseFor(); return; }
        if (check(T::Do))    { parseDoBlock(); return; }
        if (check(T::Return)) {
            const int at = m_at;
            advance();
            const bool bare =
                check(T::End_) || check(T::Else) || check(T::ElseIf) || check(T::Semi);
            if (!m_inline.isEmpty()) {
                returnFromFunction(at, bare);
                releaseTemps();
                return;
            }
            if (!bare) {
                fail(QStringLiteral("a hook cannot return a value"));
            }
            m_returnPatches.append(emitInstr(SCRIPT_OP_JMP, 0, 0, 0, 0));
            return;
        }
        if (check(T::Break)) {
            advance();
            if (m_breakPatches.isEmpty()) {
                fail(QStringLiteral("'break' outside a loop"));
            }
            m_breakPatches.last().append(emitInstr(SCRIPT_OP_JMP, 0, 0, 0, 0));
            return;
        }
        if (check(T::Function)) {
            fail(QStringLiteral("functions are defined at the top level, outside on_tick "
                                "and each other"));
        }
        parseAssignmentOrCall();
        releaseTemps();
    }

    void parseDoBlock()
    {
        expect(T::Do, "'do'");
        const int base = m_locals.size();
        parseBlock();
        expect(T::End_, "'end'");
        closeScope(base);
    }

    void parseLocalStatement()
    {
        expect(T::Local, "'local'");
        if (check(T::Function)) {
            fail(QStringLiteral("functions are defined at the top level, outside on_tick "
                                "and each other"));
        }
        if (!check(T::Name)) {
            fail(QStringLiteral("expected a name after 'local'"));
        }
        const QString name = m_tok.text;
        advance();
        expect(T::Assign, "'=' - locals must be initialised");
        if (check(T::Function)) {
            fail(QStringLiteral("a function is defined at the top level, as 'local function "
                                "%1(...) ... end'")
                     .arg(name));
        }
        if (check(T::Name) && m_tok.text == QLatin1String("state")) {
            fail(QStringLiteral("state() variables must be declared at the top level, "
                                "outside the hook, so they persist across ticks"));
        }
        // The local count is checked BEFORE the expression so exhausting it
        // reports "too many local variables" rather than allocTemp's "this
        // expression needs more registers" — which would send someone off to
        // simplify an expression when the real problem is the eightieth local.
        if (m_localTop >= int(SCRIPT_NUM_REGS)) {
            fail(QStringLiteral("too many local variables (limit %1) - a script this "
                                "large needs splitting up")
                     .arg(SCRIPT_NUM_REGS));
        }
        // The initialiser is compiled BEFORE the name is declared, so
        // `local x = x` reads the OUTER x, as Lua does. Declaring first would
        // silently read the new, uninitialised one.
        const int src = parseExpr(0);
        const int slot = declareLocal(name, false, 0);
        if (src != slot) {
            emitInstr(SCRIPT_OP_MOV, uint8_t(slot), uint8_t(src), 0, 0);
        }
        releaseTemps();
    }

    void parseAssignmentOrCall()
    {
        if (!check(T::Name)) {
            fail(QStringLiteral("expected a statement"));
        }
        const QString name = m_tok.text;
        const int line = m_tok.line;

        // setSig(...) is the one call that is a statement.
        if (name == QLatin1String("setSig")) {
            advance();
            expect(T::LParen, "'(' after setSig");
            const quint16 idx = parseChannelArgument();
            expect(T::Comma, "',' - setSig(channel, value)");
            const int val = parseExpr(0);
            expect(T::RParen, "')'");
            emitInstr(SCRIPT_OP_STORESIG, 0, uint8_t(val), 0, idx);
            return;
        }

        // The frame functions that are statements (FRAMES): pop, setByte,
        // setBits, setBitsm, clear, and send for its effect. A function of
        // the script's called for what it does, its value unused.
        advance();
        if (check(T::LParen)) {
            const int fn = functionNamed(name);
            if (fn >= 0) {
                advance();
                callFunction(fn, line, false);
                return;
            }
            if (parseFrameStatement(name, line))
                return;
            if (frameValueName(name))
                failAt(QStringLiteral("%1() has a value and does nothing on its own - use it, "
                                      "e.g. local n = %1(...)")
                           .arg(name),
                       line);
        }
        const Local *local = findLocal(name);
        if (!local) {
            // A call to something that is not setSig, or an assignment to an
            // undeclared name — both worth distinct messages.
            if (check(T::LParen)) {
                failAt(bannedOrUnknown(name), line);
            }
            if (functionNamed(name) >= 0) {
                failAt(QStringLiteral("'%1' is a function and cannot be assigned to").arg(name),
                       line);
            }
            failAt(QStringLiteral("'%1' is not declared - locals need 'local %1 = ...'")
                       .arg(name),
                   line);
        }
        if (local->link >= 0)
            failAt(QStringLiteral("'%1' is a %2 and cannot be assigned to")
                       .arg(name, local->tx ? QStringLiteral("message") : QStringLiteral("buffer")),
                   line);
        expect(T::Assign, "'=' - a bare name is not a statement");
        const int src = parseExpr(0);
        if (local->isState) {
            emitInstr(SCRIPT_OP_STOREST, 0, uint8_t(src), 0, uint32_t(local->slot));
        } else if (src != local->slot) {
            emitInstr(SCRIPT_OP_MOV, uint8_t(local->slot), uint8_t(src), 0, 0);
        }
    }

    void parseIf()
    {
        expect(T::If, "'if'");
        QVector<int> endJumps;
        for (;;) {
            const int cond = parseExpr(0);
            expect(T::Then, "'then'");
            const int falseJump = emitInstr(SCRIPT_OP_JZ, 0, uint8_t(cond), 0, 0);
            releaseTemps();

            const int base = m_locals.size();
            parseBlock();
            closeScope(base);

            if (check(T::ElseIf)) {
                endJumps.append(emitInstr(SCRIPT_OP_JMP, 0, 0, 0, 0));
                patchJump(falseJump, here());
                advance();
                continue;
            }
            if (accept(T::Else)) {
                endJumps.append(emitInstr(SCRIPT_OP_JMP, 0, 0, 0, 0));
                patchJump(falseJump, here());
                const int elseBase = m_locals.size();
                parseBlock();
                closeScope(elseBase);
                expect(T::End_, "'end' to close if");
                break;
            }
            expect(T::End_, "'end' to close if");
            patchJump(falseJump, here());
            break;
        }
        for (int at : endJumps) {
            patchJump(at, here());
        }
    }

    void parseWhile()
    {
        expect(T::While, "'while'");
        m_loopsPresent = true;
        const int top = here();
        const int cond = parseExpr(0);
        expect(T::Do, "'do'");
        const int exit = emitInstr(SCRIPT_OP_JZ, 0, uint8_t(cond), 0, 0);
        releaseTemps();

        m_breakPatches.append(QVector<int>());
        const int base = m_locals.size();
        parseBlock();
        closeScope(base);
        expect(T::End_, "'end' to close while");

        emitInstr(SCRIPT_OP_JMP, 0, 0, 0, uint32_t(top));
        patchJump(exit, here());
        for (int at : m_breakPatches.last()) {
            patchJump(at, here());
        }
        m_breakPatches.removeLast();
    }

    void parseFor()
    {
        expect(T::For, "'for'");
        if (!check(T::Name)) {
            fail(QStringLiteral("expected a loop variable"));
        }
        const QString var = m_tok.text;
        advance();
        expect(T::Assign, "'=' - only numeric for is supported: for i = a, b do");
        m_loopsPresent = true;

        // The control variable is a local for the loop's scope.
        const int base = m_locals.size();
        const int startReg = parseExpr(0);
        const int slot = declareLocal(var, false, 0);
        if (startReg != slot) {
            emitInstr(SCRIPT_OP_MOV, uint8_t(slot), uint8_t(startReg), 0, 0);
        }
        expect(T::Comma, "',' - for i = a, b do");

        // The limit is evaluated ONCE into a dedicated register, matching Lua,
        // so a loop whose limit expression reads a channel does not re-read it
        // (and cannot be made to run forever by a changing input).
        const int limitReg = allocTemp();
        const int limitSrc = parseExpr(0);
        if (limitSrc != limitReg) {
            emitInstr(SCRIPT_OP_MOV, uint8_t(limitReg), uint8_t(limitSrc), 0, 0);
        }
        // Reserve the limit register for the loop's lifetime.
        const int savedLocalTop = m_localTop;
        m_localTop = qMax(m_localTop, limitReg + 1);
        m_tempTop = m_localTop;

        // The step must be a compile-time constant so the comparison's DIRECTION
        // is known now. A runtime step would need a sign test every iteration,
        // or an opcode that does not exist; requiring a literal costs nothing
        // real and keeps the loop two instructions shorter.
        double step = 1.0;
        if (accept(T::Comma)) {
            bool negate = false;
            if (accept(T::Minus)) {
                negate = true;
            }
            if (!check(T::Number)) {
                fail(QStringLiteral("the 'for' step must be a constant number"));
            }
            step = m_tok.number * (negate ? -1.0 : 1.0);
            advance();
            if (step == 0.0) {
                fail(QStringLiteral("a 'for' step of 0 would never finish"));
            }
        }
        expect(T::Do, "'do'");

        const int top = here();
        const int condReg = allocTemp();
        emitInstr(step > 0 ? MATH_OP_LE : MATH_OP_GE, uint8_t(condReg), uint8_t(slot),
             uint8_t(limitReg), 0);
        const int exit = emitInstr(SCRIPT_OP_JZ, 0, uint8_t(condReg), 0, 0);
        m_tempTop = m_localTop;

        m_breakPatches.append(QVector<int>());
        parseBlock();
        expect(T::End_, "'end' to close for");

        const int stepReg = allocTemp();
        emitInstr(SCRIPT_OP_LOADK, uint8_t(stepReg), 0, 0, floatBits(float(step)));
        emitInstr(MATH_OP_ADD, uint8_t(slot), uint8_t(slot), uint8_t(stepReg), 0);
        m_tempTop = m_localTop;
        emitInstr(SCRIPT_OP_JMP, 0, 0, 0, uint32_t(top));

        patchJump(exit, here());
        for (int at : m_breakPatches.last()) {
            patchJump(at, here());
        }
        m_breakPatches.removeLast();

        m_localTop = savedLocalTop;
        closeScope(base);
    }

    // ------------------------------------------------------------ expressions

    struct OpInfo { uint8_t op; int prec; };

    // Precedence, lowest binds loosest: Lua 5.4's table for the operators the
    // subset has (its 8, concatenation, is refused).
    bool binaryOp(T t, OpInfo *out) const
    {
        switch (t) {
        case T::Or:      *out = { MATH_OP_LOR, 1 }; return true;
        case T::And:     *out = { MATH_OP_LAND, 2 }; return true;
        case T::Lt:      *out = { MATH_OP_LT, 3 }; return true;
        case T::Gt:      *out = { MATH_OP_GT, 3 }; return true;
        case T::Le:      *out = { MATH_OP_LE, 3 }; return true;
        case T::Ge:      *out = { MATH_OP_GE, 3 }; return true;
        case T::Ne:      *out = { MATH_OP_NE, 3 }; return true;
        case T::Eq:      *out = { MATH_OP_EQ, 3 }; return true;
        case T::Pipe:    *out = { MATH_OP_OR, 4 }; return true;
        case T::Tilde:   *out = { MATH_OP_XOR, 5 }; return true;
        case T::Amp:     *out = { MATH_OP_AND, 6 }; return true;
        case T::Shl:     *out = { MATH_OP_MUL, 7 }; return true; // parseShift
        case T::Shr:     *out = { MATH_OP_MUL, 7 }; return true;
        case T::Plus:    *out = { MATH_OP_ADD, 9 }; return true;
        case T::Minus:   *out = { MATH_OP_SUB, 9 }; return true;
        case T::Star:    *out = { MATH_OP_MUL, 10 }; return true;
        case T::Slash:   *out = { MATH_OP_DIV, 10 }; return true;
        case T::DSlash:  *out = { MATH_OP_DIV, 10 }; return true; // then FLOOR
        case T::Percent: *out = { MATH_OP_MOD, 10 }; return true;
        default: return false;
        }
    }

    // Precedence climbing. Returns the register holding the value.
    int parseExpr(int minPrec)
    {
        int lhs = parseUnary();
        for (;;) {
            OpInfo info;
            if (!binaryOp(m_tok.type, &info) || info.prec < minPrec) {
                if (m_tok.type == T::Caret) {
                    fail(QStringLiteral(
                        "'^' (power) is not available: it is not required to be "
                        "correctly rounded, so the device and the desktop simulator "
                        "could disagree. Use repeated multiplication."));
                }
                if (m_tok.type == T::Concat) {
                    fail(QStringLiteral("string concatenation is not available - "
                                        "scripts work with numbers only"));
                }
                return lhs;
            }
            const T op = m_tok.type;
            advance();
            if (op == T::Shl || op == T::Shr) {
                lhs = parseShift(lhs, op == T::Shl);
                continue;
            }
            if ((op == T::And || op == T::Or) && operandCallsFunction(info.prec)) {
                lhs = parseShortCircuit(lhs, op == T::And, info.prec);
                continue;
            }
            const int rhs = parseExpr(info.prec + 1);
            const int dst = allocTemp();
            emitInstr(info.op, uint8_t(dst), uint8_t(lhs), uint8_t(rhs), 0);
            if (op == T::DSlash) {
                // Lua's floor division: the quotient rounded down.
                emitInstr(MATH_OP_FLOOR, uint8_t(dst), uint8_t(dst), 0, 0);
            }
            lhs = dst;
        }
    }

    // `<<` or `>>` taken, the count the current token. A shift is by a
    // constant, which is what lets it be arithmetic: a << n is a * 2^n and
    // a >> n is floor(a / 2^n), exact in float for any n from 0 to 31.
    int parseShift(int lhs, bool left)
    {
        const char *op = left ? "<<" : ">>";
        if (!check(T::Number) || m_tok.number != std::floor(m_tok.number) || m_tok.number < 0
            || m_tok.number > 31) {
            fail(QStringLiteral("a shift is by a whole number from 0 to 31 written in the "
                                "script, e.g. x %1 8")
                     .arg(QLatin1String(op)));
        }
        const int n = int(m_tok.number);
        advance();
        // An operator binding tighter than the shift would make the count
        // part of a larger expression: x << 2 + 1 is x << 3 in Lua.
        if (check(T::Plus) || check(T::Minus) || check(T::Star) || check(T::Slash)
            || check(T::DSlash) || check(T::Percent) || check(T::Caret) || check(T::Concat)) {
            fail(QStringLiteral("a shift is by one number written in the script: x %1 3, not "
                                "x %1 2 + 1")
                     .arg(QLatin1String(op)));
        }
        const int k = loadConstant(std::ldexp(1.0f, left ? n : -n));
        const int dst = allocTemp();
        emitInstr(MATH_OP_MUL, uint8_t(dst), uint8_t(lhs), uint8_t(k), 0);
        if (!left) {
            emitInstr(MATH_OP_FLOOR, uint8_t(dst), uint8_t(dst), 0, 0);
        }
        return dst;
    }

    // `and` or `or` taken, the right side calling a function of the script's,
    // which can set a channel or send a frame: so the right side runs only
    // when it decides the answer, as Lua's short circuit has it. The value is
    // still 1 or 0, as LAND and LOR give it, and an operand is true when it is
    // greater than zero as for them.
    int parseShortCircuit(int lhs, bool isAnd, int prec)
    {
        const uint8_t op = isAnd ? MATH_OP_LAND : MATH_OP_LOR;
        const int dst = allocTemp();
        emitInstr(op, uint8_t(dst), uint8_t(lhs), uint8_t(lhs), 0);
        const int skip = emitInstr(isAnd ? SCRIPT_OP_JZ : SCRIPT_OP_JNZ, 0, uint8_t(dst), 0, 0);
        const int rhs = parseExpr(prec + 1);
        emitInstr(op, uint8_t(dst), uint8_t(rhs), uint8_t(rhs), 0);
        patchJump(skip, here());
        return dst;
    }

    // Whether the operand starting at the current token calls a function of
    // the script's, read ahead to where it ends: a closing parenthesis, a
    // keyword or separator, an operator binding no tighter than `prec`, or
    // the start of the next statement. It may say yes for a call just past
    // the operand, which costs a jump; never no for one inside it.
    bool operandCallsFunction(int prec) const
    {
        if (m_functions.isEmpty()) {
            return false;
        }
        int depth = 0;
        bool operand = false; // the previous token ended an operand
        for (int i = m_at; i < m_toks.size(); ++i) {
            const Token &t = m_toks[i];
            switch (t.type) {
            case T::LParen:
                ++depth;
                operand = false;
                continue;
            case T::RParen:
                if (depth == 0) {
                    return false;
                }
                --depth;
                operand = true;
                continue;
            case T::Comma:
                if (depth == 0) {
                    return false;
                }
                operand = false;
                continue;
            case T::End: case T::Then: case T::Do: case T::End_: case T::Else:
            case T::ElseIf: case T::Semi: case T::Local: case T::Return: case T::Break:
            case T::If: case T::While: case T::For: case T::Function: case T::Assign:
                return false;
            default:
                break;
            }
            OpInfo info;
            if (depth == 0 && binaryOp(t.type, &info) && info.prec <= prec) {
                return false;
            }
            const bool starts = t.type == T::Name || t.type == T::Number || t.type == T::String
                                || t.type == T::True || t.type == T::False || t.type == T::Nil;
            if (depth == 0 && operand && starts) {
                return false;
            }
            if (t.type == T::Name && m_toks[i + 1].type == T::LParen
                && functionNamed(t.text) >= 0) {
                return true;
            }
            operand = starts;
        }
        return false;
    }

    int parseUnary()
    {
        if (accept(T::Minus)) {
            const int v = parseUnary();
            const int dst = allocTemp();
            emitInstr(MATH_OP_NEG, uint8_t(dst), uint8_t(v), 0, 0);
            return dst;
        }
        if (accept(T::Tilde)) {
            // Bitwise not: xor with every bit set.
            const int v = parseUnary();
            const int ones = loadConstant(-1.0f);
            const int dst = allocTemp();
            emitInstr(MATH_OP_XOR, uint8_t(dst), uint8_t(v), uint8_t(ones), 0);
            return dst;
        }
        if (accept(T::Not)) {
            const int v = parseUnary();
            const int dst = allocTemp();
            emitInstr(MATH_OP_LNOT, uint8_t(dst), uint8_t(v), 0, 0);
            return dst;
        }
        if (check(T::Hash)) {
            fail(QStringLiteral("'#' (length) is not available - there are no tables "
                                "or strings"));
        }
        return parsePrimary();
    }

    int parsePrimary()
    {
        if (check(T::Number)) {
            const double v = m_tok.number;
            advance();
            return loadConstant(float(v));
        }
        if (check(T::True)) { advance(); return loadConstant(1.0f); }
        if (check(T::False) || check(T::Nil)) { advance(); return loadConstant(0.0f); }
        if (accept(T::LParen)) {
            const int v = parseExpr(0);
            expect(T::RParen, "')'");
            return v;
        }
        if (check(T::String)) {
            fail(QStringLiteral("strings are only allowed as a channel name inside "
                                "sig() or setSig()"));
        }
        if (check(T::Name)) {
            const QString name = m_tok.text;
            const int line = m_tok.line;
            advance();

            if (check(T::LParen)) {
                return parseCall(name, line);
            }
            const Local *local = findLocal(name);
            if (!local) {
                if (functionNamed(name) >= 0) {
                    failAt(QStringLiteral("'%1' is a function - call it: %1(...)").arg(name),
                           line);
                }
                failAt(QStringLiteral("'%1' is not declared%2")
                           .arg(name, m_inline.isEmpty()
                                          ? QString()
                                          : QStringLiteral(" - a function sees its parameters, "
                                                           "its own locals, and the state, "
                                                           "buffers and messages declared above "
                                                           "it")),
                       line);
            }
            if (local->link >= 0) {
                failAt(local->tx
                           ? QStringLiteral("'%1' is a message to send, not a value: set its "
                                            "bytes with setByte(%1, i, v) and send it with "
                                            "send(%1)")
                                 .arg(name)
                           : QStringLiteral("'%1' is a buffer of frames, not a value: read it "
                                            "with count(%1), byte(%1, i) or bits(%1, start, "
                                            "length)")
                                 .arg(name),
                       line);
            }
            if (local->isState) {
                const int dst = allocTemp();
                emitInstr(SCRIPT_OP_LOADST, uint8_t(dst), 0, 0, uint32_t(local->slot));
                return dst;
            }
            return local->slot;
        }
        fail(QStringLiteral("expected a value"));
    }

    int parseCall(const QString &name, int line)
    {
        expect(T::LParen, "'('");

        const int fn = functionNamed(name);
        if (fn >= 0) {
            return callFunction(fn, line, true);
        }

        if (name == QLatin1String("sig")) {
            // A device channel this target never publishes, which nothing gave
            // a slot (ScriptSymbols::unpublishedDeviceChannels): the 0 the unit
            // would read, so a script written for a CAN Triple 2.0 still
            // compiles for the original. Said once per line: a function's body
            // is compiled at every call.
            if (check(T::String) && m_symbols.unpublishedDeviceChannels.contains(m_tok.text)) {
                const QString channel = m_tok.text;
                const int at = m_tok.line;
                advance();
                expect(T::RParen, "')'");
                const QString warning =
                    QStringLiteral("'%1' (line %2) reads 0: only a CAN Triple 2.0 publishes it, "
                                   "and this configuration is for the original CAN Triple")
                        .arg(channel)
                        .arg(at);
                if (!m_warnings.contains(warning))
                    m_warnings.append(warning);
                const int dst = allocTemp();
                emitInstr(SCRIPT_OP_LOADK, uint8_t(dst), 0, 0, floatBits(0.0f));
                return dst;
            }
            const quint16 idx = parseChannelArgument();
            expect(T::RParen, "')'");
            const int dst = allocTemp();
            emitInstr(SCRIPT_OP_LOADSIG, uint8_t(dst), 0, 0, idx);
            return dst;
        }
        if (name == QLatin1String("setSig")) {
            failAt(QStringLiteral("setSig() is a statement and has no value - call it "
                                  "on its own line"),
                   line);
        }
        if (name == QLatin1String("state")) {
            failAt(QStringLiteral("state() may only appear in a top-level declaration: "
                                  "local x = state(0)"),
                   line);
        }
        if (name == QLatin1String("buffer") || name == QLatin1String("message")) {
            failAt(QStringLiteral("%1() may only appear in a top-level declaration: "
                                  "local x = %1(\"Message name\")")
                       .arg(name),
                   line);
        }
        if (name == QLatin1String("pop") || name == QLatin1String("setByte")
            || name == QLatin1String("setBits") || name == QLatin1String("setBitsm")
            || name == QLatin1String("clear")) {
            failAt(QStringLiteral("%1() is a statement and has no value - call it on its own "
                                  "line")
                       .arg(name),
                   line);
        }
        if (frameValueName(name)) {
            return parseFrameValue(name, line);
        }
        if (name == QLatin1String("table")) {
            return parseTable(line);
        }

        for (const Intrinsic &fn : kIntrinsics) {
            if (name != QLatin1String(fn.name)) {
                continue;
            }
            int args[3] = { 0, 0, 0 };
            for (int i = 0; i < fn.arity; ++i) {
                if (i > 0) {
                    expect(T::Comma, "',' between arguments");
                }
                args[i] = parseExpr(0);
            }
            if (check(T::Comma)) {
                failAt(QStringLiteral("%1() takes %2 argument(s)")
                           .arg(name)
                           .arg(fn.arity),
                       line);
            }
            expect(T::RParen, "')'");
            const int dst = allocTemp();
            emitInstr(fn.op, uint8_t(dst), uint8_t(args[0]), uint8_t(args[1]),
                 uint32_t(args[2]));
            return dst;
        }
        failAt(bannedOrUnknown(name), line);
    }

    // table("Name", x[, y[, z]]) (TABLES, script_compiler.h): the lookup table
    // whose output channel is "Name", read at the inputs given, one per axis.
    // The table is named by its row in the device's list, as a channel is by
    // its slot.
    int parseTable(int line)
    {
        if (!m_symbols.tablesRefusal.isEmpty())
            failAt(QStringLiteral("table() is not available: %1").arg(m_symbols.tablesRefusal),
                   line);
        if (!check(T::String)) {
            fail(QStringLiteral("expected the table's name in quotes - the name of the channel it "
                                "writes, e.g. table(\"Torque Limit\", rpm)"));
        }
        const QString wanted = m_tok.text;
        const int nameLine = m_tok.line;
        advance();
        const auto it = m_symbols.tables.constFind(wanted.toLower());
        if (it == m_symbols.tables.constEnd()) {
            failAt(QStringLiteral("no lookup table writes a channel named '%1' in this "
                                  "configuration (a table that is switched off is not there to "
                                  "read)")
                       .arg(wanted),
                   nameLine);
        }
        const ScriptSymbols::Table &t = it.value();
        static const char *const kAxes[] = { "x", "x, y", "x, y, z" };
        const QString usage = QStringLiteral("table(\"%1\", %2)")
                                  .arg(t.name, QLatin1String(kAxes[t.axes - 1]));
        const QString axesText = t.axes == 1 ? QStringLiteral("1 axis")
                                             : QStringLiteral("%1 axes").arg(t.axes);
        int args[3] = { 0, 0, 0 };
        for (int i = 0; i < t.axes; ++i) {
            if (!accept(T::Comma)) {
                failAt(QStringLiteral("'%1' has %2, so it takes an input for each: %3")
                           .arg(t.name, axesText, usage),
                       line);
            }
            args[i] = parseExpr(0);
        }
        if (check(T::Comma)) {
            failAt(QStringLiteral("'%1' has %2, so it takes an input for each and no more: %3")
                       .arg(t.name, axesText, usage),
                   line);
        }
        expect(T::RParen, "')'");
        const int dst = allocTemp();
        emitInstr(SCRIPT_OP_TABLE, uint8_t(dst), uint8_t(args[0]), uint8_t(args[1]),
                  SCRIPT_TABLE_IMM(uint32_t(t.index), uint32_t(args[2])));
        return dst;
    }

    // The frame functions with a value (parseFrameValue).
    static bool frameValueName(const QString &name)
    {
        static const char *const kNames[] = { "count", "byte",   "bits", "bitsm", "sbits",
                                              "sbitsm", "id",    "length", "lost", "send" };
        for (const char *n : kNames)
            if (name == QLatin1String(n))
                return true;
        return false;
    }

    // A channel name argument: a string literal resolved against the config.
    quint16 parseChannelArgument()
    {
        if (!check(T::String)) {
            fail(QStringLiteral("expected a channel name in quotes, e.g. "
                                "sig(\"Engine RPM\")"));
        }
        const QString channel = m_tok.text;
        const int line = m_tok.line;
        advance();
        const auto it = m_symbols.signalIndex.constFind(channel);
        if (it == m_symbols.signalIndex.constEnd()) {
            // Reached for setSig(): sig() reads such a channel as 0.
            if (m_symbols.unpublishedDeviceChannels.contains(channel))
                failAt(QStringLiteral("'%1' is a device channel only a CAN Triple 2.0 publishes, "
                                      "and this configuration is for the original CAN Triple")
                           .arg(channel),
                       line);
            failAt(QStringLiteral("no channel named '%1' in this configuration")
                       .arg(channel),
                   line);
        }
        return it.value();
    }

    QString bannedOrUnknown(const QString &name) const
    {
        for (const Banned &b : kBanned) {
            if (name == QLatin1String(b.name)) {
                if (std::strcmp(b.reason, "see sin") == 0) {
                    return QStringLiteral(
                               "'%1' is not available: trigonometric and exponential "
                               "functions are not required by IEEE-754 to be correctly "
                               "rounded, so the device and the desktop simulator could "
                               "disagree by a rounding step and branch differently")
                        .arg(name);
                }
                return QStringLiteral("'%1' is not available: %2")
                    .arg(name, QLatin1String(b.reason));
            }
        }
        if (definedBelow(name)) {
            return QStringLiteral("'%1' is defined further down - define a function above the "
                                  "code that calls it")
                .arg(name);
        }
        return QStringLiteral("'%1' is not a function a script can call").arg(name);
    }

    int loadConstant(float v)
    {
        // A literal past FLT_MAX narrows to +/-Inf on the cast in parsePrimary,
        // which the device verifier then rejects as non-finite - reported to
        // the user as an "internal compiler error" it is not. Catch it here,
        // the single chokepoint every constant flows through, and say what is
        // actually wrong.
        if (!std::isfinite(v))
            fail(QStringLiteral("a numeric constant is outside the range a 32-bit "
                                "float can represent (scripts run in float32 on "
                                "the device)"));
        const int dst = allocTemp();
        emitInstr(SCRIPT_OP_LOADK, uint8_t(dst), 0, 0, floatBits(v));
        return dst;
    }

    static uint32_t floatBits(float f)
    {
        uint32_t b;
        std::memcpy(&b, &f, sizeof(b));
        return b;
    }

    // ------------------------------------------------------------ image

    QByteArray buildImage()
    {
        if (m_code.isEmpty()) {
            fail(QStringLiteral("the script produced no code"));
        }
        // Every hook path ends in the HALT parseFunction emitted, but the image
        // as a whole must also END in one — the verifier checks the final
        // instruction, so a trailing state-init or patch could otherwise leave
        // something else last.
        if (m_code.last().op != SCRIPT_OP_HALT) {
            emitInstr(SCRIPT_OP_HALT, 0, 0, 0, 0);
        }

        const uint32_t codeBytes = uint32_t(m_code.size()) * SCRIPT_INSTR_SIZE;
        const uint32_t linkBytes = uint32_t(m_links.size()) * uint32_t(sizeof(ScriptLink));
        QByteArray image;
        image.resize(int(sizeof(ScriptHeader) + codeBytes + linkBytes));

        // Version 1 for a script that links nothing, so it still runs on every
        // firmware that runs scripts; version 2, with its link table after the
        // code, for one that does (script_vm.h, FRAMES); version 3 for one that
        // reads a lookup table, links or none (TABLES). Asked of the code that
        // stays, not of what was parsed: a function's trial compile is thrown
        // away.
        const bool readsTables =
            std::any_of(m_code.cbegin(), m_code.cend(),
                        [](const ScriptInstr &in) { return in.op == SCRIPT_OP_TABLE; });
        ScriptHeader h{};
        h.magic = SCRIPT_MAGIC;
        h.version = readsTables ? SCRIPT_VERSION_TABLES
                                : (m_links.isEmpty() ? 1u : SCRIPT_VERSION_FRAMES);
        h.num_state = uint16_t(m_stateCount);
        h.code_bytes = codeBytes;
        h.entry_tick = uint32_t(m_entryTick);
        h.entry_rx = SCRIPT_NO_ENTRY;
        h.entry_tx = SCRIPT_NO_ENTRY;
        h.links = uint32_t(m_links.size());

        std::memcpy(image.data() + sizeof(ScriptHeader), m_code.constData(), codeBytes);
        if (linkBytes != 0u) {
            std::memcpy(image.data() + sizeof(ScriptHeader) + codeBytes, m_links.constData(),
                        linkBytes);
        }
        h.code_crc32 =
            script_crc32(image.constData() + sizeof(ScriptHeader), codeBytes + linkBytes);
        std::memcpy(image.data(), &h, sizeof(h));

        // Run the DEVICE's verifier on our own output, against the channel
        // table of the firmware the symbols were resolved for. A compiler that
        // emitted an image the device would refuse is a compiler bug; catching
        // it here means it never reaches a vehicle, and the failure names the
        // exact check rather than arriving as "the script did not load".
        const uint8_t verdict = script_verify(image.constData(), uint32_t(image.size()),
                                              uint16_t(m_symbols.signalSlots));
        if (verdict != SCRIPT_OK) {
            fail(QStringLiteral(
                     "internal compiler error: the generated bytecode failed the "
                     "device verifier (code %1). Please report this script.")
                     .arg(verdict));
        }
        return image;
    }

    // ------------------------------------------------------------ state

    Lexer m_lex;
    const ScriptSymbols &m_symbols;
    QVector<Token> m_toks;
    int m_at = -1;
    Token m_tok;
    Token m_prev;

    // FUNCTIONS: each one defined, in order of definition, and the calls
    // being compiled, innermost last.
    struct Function {
        QString name;
        QStringList params;
        int line = 0;
        int body = 0;               // its first token after ')'
        int end = 0;                // its closing `end`
        int finalReturn = -1;       // the `return` ending its outermost block, if one does
        bool returnsValue = false;  // ... with a value
        int visible = 0;            // the file-scope declarations above it: what it sees
        int calls = 0;
    };
    struct InlineFrame {
        int fn = 0;
        int result = -1;            // the register its value goes to; -1 when unused
        int localsBase = 0;         // its parameters' place in m_locals
        QVector<int> returnPatches;
    };
    QVector<Function> m_functions;
    QVector<InlineFrame> m_inline;
    int m_trial = 0;                // inside a trial compile (defineFunction)
    bool m_expanded = false;        // a call was compiled into the script

    QVector<ScriptInstr> m_code;
    QVector<Local> m_locals;
    // The links (FRAMES): the table the image carries after its code, what
    // each names for the editor, and the RAM their buffers take.
    QVector<ScriptLink> m_links;
    QVector<ScriptCompiler::Result::Link> m_linkInfo;
    int m_poolBytes = 0;
    QVector<QPair<int, float>> m_stateInit;
    QVector<int> m_returnPatches;
    QVector<QVector<int>> m_breakPatches;
    QStringList m_warnings;

    int m_localTop = 0;
    int m_tempTop = 0;
    int m_maxReg = 0;
    int m_scopeBase = 0;
    int m_stateCount = 0;
    // The user's state() variables, without the once-only initialiser flag the
    // compiler allocates alongside them. Reported separately because the two
    // answer different questions: m_stateCount is what the DEVICE allocates and
    // what the limit applies to, m_stateDeclared is what the person WROTE and
    // what a state view should show.
    int m_stateDeclared = 0;
    int m_entryTick = -1;
    uint32_t m_straightLineCost = 0;
    bool m_loopsPresent = false;
};

// Lua is the syntax authority: if it will not load, report ITS message, which
// carries the line and is better than anything worth hand-writing for
// unbalanced blocks and the like. Only if Lua is satisfied does the subset
// compiler get to complain about semantics.
bool luaSyntaxCheck(const QString &source, QString *error, int *line)
{
    lua_State *L = luaL_newstate();
    if (!L) {
        return true; // cannot check; let the subset compiler try
    }
    const QByteArray src = source.toUtf8();
    const bool ok = luaL_loadbufferx(L, src.constData(), size_t(src.size()),
                                     "=script", "t") == LUA_OK;
    if (!ok && error) {
        QString msg = QString::fromUtf8(lua_tostring(L, -1));
        // Lua prefixes "script:12: "; lift the line number out for the editor.
        const int colon = msg.indexOf(QLatin1Char(':'));
        if (colon >= 0) {
            const int colon2 = msg.indexOf(QLatin1Char(':'), colon + 1);
            if (colon2 > colon) {
                bool okNum = false;
                const int n = msg.mid(colon + 1, colon2 - colon - 1).toInt(&okNum);
                if (okNum && line) {
                    *line = n;
                }
                msg = msg.mid(colon2 + 1).trimmed();
            }
        }
        *error = msg;
    }
    lua_close(L);
    return ok;
}

} // namespace

ScriptCompiler::Result ScriptCompiler::compile(const QString &source,
                                               const ScriptSymbols &symbols)
{
    Result r;
    QString syntaxError;
    int syntaxLine = 0;
    if (!luaSyntaxCheck(source, &syntaxError, &syntaxLine)) {
        r.ok = false;
        r.error = syntaxError;
        r.errorLine = syntaxLine;
        return r;
    }
    Compiler c(source, symbols);
    return c.run();
}

} // namespace ct
