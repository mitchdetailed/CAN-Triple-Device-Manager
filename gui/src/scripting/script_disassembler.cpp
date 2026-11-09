#include "script_disassembler.h"

#include <QCoreApplication>
#include <QStringList>

#include <cstring>

#include "../model/device_mapper.h" // validateScriptImage / scriptVerifyText
#include "../protocol/wire_structs.h"

// The contract this decodes. Every field offset, opcode value and limit below
// is from here and nowhere else.
extern "C" {
#include "script_vm.h"
}

namespace ct {

namespace {

QString reg(quint8 r)
{
    return QStringLiteral("r%1").arg(r);
}

// A LOADK immediate is the float's BIT PATTERN, not its value — memcpy, not a
// cast, because reading a float through a uint32_t* is undefined and the
// optimiser is entitled to notice.
QString immediateAsFloat(quint32 imm)
{
    float value = 0.0f;
    std::memcpy(&value, &imm, sizeof(value));
    // 'g' with 7 significant digits: enough to round-trip a float32 in almost
    // every case, short enough that 1.0 prints as "1" rather than "1.0000000".
    return QString::number(double(value), 'g', 7);
}

// "signal[10]" — with the document's current name for the slot appended when it
// has one. The NUMBER is always shown and always first, because the number is
// what the image carries: a document whose channels were edited after the Get
// can name slot 10 something the device has never called it, and a listing that
// showed only the name would be quietly describing a different script.
QString signalRef(quint32 imm, const QHash<quint16, QString> &channelNames)
{
    const QString slot = QStringLiteral("signal[%1]").arg(imm);
    if (imm > 0xFFFF) {
        return slot; // cannot be a slot index; the verifier would have refused it
    }
    const QString name = channelNames.value(quint16(imm));
    return name.isEmpty() ? slot : QStringLiteral("%1 (%2)").arg(slot, name);
}

// A frame instruction's link, "L0", and a field's "L0, 8, 7".
QString linkRef(quint32 imm)
{
    return QStringLiteral("L%1").arg(imm & 0xFFu);
}

QString fieldRef(quint32 imm)
{
    return QStringLiteral("%1, %2, %3")
        .arg(linkRef(imm))
        .arg(SCRIPT_FIELD_START(imm))
        .arg(SCRIPT_FIELD_LENGTH(imm));
}

// A frame opcode (FRAMES, script_vm.h) in the Lua it was written as: the
// function's name and its arguments, so the listing reads like the script.
void describeFrameOp(const ScriptInstr &in, ScriptListingLine *line)
{
    const bool motorola = (in.imm & SCRIPT_FIELD_MOTOROLA) != 0;
    const bool isSigned = (in.imm & SCRIPT_FIELD_SIGNED) != 0;
    switch (in.op) {
    case SCRIPT_OP_RXCOUNT:
        line->mnemonic = QStringLiteral("RXCOUNT");
        line->operands = QStringLiteral("%1 = count(%2)").arg(reg(in.dst), linkRef(in.imm));
        break;
    case SCRIPT_OP_RXBYTE:
        line->mnemonic = QStringLiteral("RXBYTE");
        line->operands = QStringLiteral("%1 = byte(%2, %3)").arg(reg(in.dst), linkRef(in.imm),
                                                                 reg(in.b));
        break;
    case SCRIPT_OP_RXBITS:
        line->mnemonic = QStringLiteral("RXBITS");
        line->operands = QStringLiteral("%1 = %2%3(%4)")
                             .arg(reg(in.dst),
                                  isSigned ? QStringLiteral("sbits") : QStringLiteral("bits"),
                                  motorola ? QStringLiteral("m") : QString(), fieldRef(in.imm));
        break;
    case SCRIPT_OP_RXID:
        line->mnemonic = QStringLiteral("RXID");
        line->operands = QStringLiteral("%1 = id(%2)").arg(reg(in.dst), linkRef(in.imm));
        break;
    case SCRIPT_OP_RXLEN:
        line->mnemonic = QStringLiteral("RXLEN");
        line->operands = QStringLiteral("%1 = length(%2)").arg(reg(in.dst), linkRef(in.imm));
        break;
    case SCRIPT_OP_RXPOP:
        line->mnemonic = QStringLiteral("RXPOP");
        line->operands = QStringLiteral("pop(%1)").arg(linkRef(in.imm));
        break;
    case SCRIPT_OP_RXLOST:
        line->mnemonic = QStringLiteral("RXLOST");
        line->operands = QStringLiteral("%1 = lost(%2)").arg(reg(in.dst), linkRef(in.imm));
        break;
    case SCRIPT_OP_TXBYTE:
        line->mnemonic = QStringLiteral("TXBYTE");
        line->operands = QStringLiteral("setByte(%1, %2, %3)")
                             .arg(linkRef(in.imm), reg(in.b), reg(in.a));
        break;
    case SCRIPT_OP_TXBITS:
        line->mnemonic = QStringLiteral("TXBITS");
        line->operands = QStringLiteral("setBits%1(%2, %3)")
                             .arg(motorola ? QStringLiteral("m") : QString(), fieldRef(in.imm),
                                  reg(in.a));
        break;
    case SCRIPT_OP_TXSEND:
        line->mnemonic = QStringLiteral("TXSEND");
        line->operands = QStringLiteral("%1 = send(%2)").arg(reg(in.dst), linkRef(in.imm));
        break;
    case SCRIPT_OP_TXCLEAR:
        line->mnemonic = QStringLiteral("TXCLEAR");
        line->operands = QStringLiteral("clear(%1)").arg(linkRef(in.imm));
        break;
    default:
        line->mnemonic = QStringLiteral("?");
        line->operands = QStringLiteral("unknown opcode 0x%1").arg(in.op, 2, 16, QLatin1Char('0'));
        break;
    }
}

} // namespace

ScriptListing disassembleScriptImage(const QByteArray &image,
                                     const QHash<quint16, QString> &channelNames,
                                     const QHash<quint16, QString> &messageNames,
                                     const QHash<quint16, QString> &tableNames)
{
    ScriptListing out;
    out.maxInstructions = int(SCRIPT_MAX_INSTRUCTIONS);
    out.imageBytes = image.size();

    if (image.isEmpty()) {
        return out; // no script; valid stays false and error stays empty
    }

    // The DEVICE's verifier decides whether these bytes are decodable, not this
    // function. That is not belt-and-braces: an image that fails verification
    // may have a code_bytes that runs off the end of the buffer, an opcode that
    // is not an instruction, or a jump into the middle of nothing — and a
    // decoder that walked it anyway would print a plausible listing of
    // instructions the device would never run. Refusing, and saying why, is the
    // honest answer and it is the same verdict the Send path gives.
    QString reason;
    if (!validateScriptImage(image, &reason)) {
        out.error = reason;
        return out;
    }

    ScriptHeader header{};
    std::memcpy(&header, image.constData(), sizeof(header));
    out.valid = true;
    out.stateCount = int(header.num_state);
    out.codeBytes = int(header.code_bytes);
    out.instructionCount = int(header.code_bytes / SCRIPT_INSTR_SIZE);
    out.hasTickEntry = header.entry_tick != SCRIPT_NO_ENTRY;
    out.entryTick = out.hasTickEntry ? int(header.entry_tick) : 0;
    out.version = header.version;

    // The links, after the code (the verifier has proved them there).
    for (quint32 k = 0; header.version >= SCRIPT_VERSION_FRAMES && k < header.links; ++k) {
        ScriptLink link{};
        std::memcpy(&link,
                    image.constData() + sizeof(ScriptHeader) + header.code_bytes
                        + k * sizeof(ScriptLink),
                    sizeof(link));
        const QString name = messageNames.value(link.msg);
        const QString message = name.isEmpty()
                                    ? QStringLiteral("message %1").arg(link.msg + 1)
                                    : QStringLiteral("message %1 (%2)").arg(link.msg + 1).arg(name);
        out.links.append(link.kind == SCRIPT_LINK_RX
                             ? QCoreApplication::translate(
                                   "ct::ScriptDisassembler",
                                   "L%1  buffer of %2: %3 frames of %4 bytes")
                                   .arg(k)
                                   .arg(message)
                                   .arg(link.depth)
                                   .arg(link.bytes)
                             : QCoreApplication::translate("ct::ScriptDisassembler",
                                                           "L%1  %2 to send: %3 bytes")
                                   .arg(k)
                                   .arg(message)
                                   .arg(link.bytes));
    }

    for (int i = 0; i < out.instructionCount; ++i) {
        ScriptInstr instr{};
        std::memcpy(&instr, image.constData() + sizeof(ScriptHeader) + i * SCRIPT_INSTR_SIZE,
                    sizeof(instr));

        ScriptListingLine line;
        line.index = i;
        line.cost = script_op_cost(instr.op);
        line.isEntry = out.hasTickEntry && i == out.entryTick;

        if (instr.op <= SCRIPT_OP_ARITH_MAX) {
            // The opcode IS the MathOp, so the mnemonic is the math op's name
            // and the arity is mathOpArity() — the same two answers the math
            // grid gives, from the same table, so the listing cannot call an
            // op something the rest of the program does not.
            //
            // Register c rides in imm's LOW BYTE (script_vm.h, INSTRUCTION
            // FORMAT); the verifier has already proved the other three bytes
            // are zero, so masking is a read of the field rather than a repair.
            line.mnemonic = QString::fromLatin1(mathOpName(instr.op));
            const int arity = mathOpArity(instr.op);
            QStringList args{ reg(instr.a) };
            if (arity >= 2) {
                args << reg(instr.b);
            }
            if (arity >= 3) {
                args << reg(quint8(instr.imm & 0xFFu));
            }
            line.operands = QStringLiteral("%1 <- (%2)").arg(reg(instr.dst), args.join(
                QStringLiteral(", ")));
        } else {
            switch (instr.op) {
            case SCRIPT_OP_LOADK:
                line.mnemonic = QStringLiteral("LOADK");
                line.operands = QStringLiteral("%1 = %2").arg(reg(instr.dst),
                                                              immediateAsFloat(instr.imm));
                break;
            case SCRIPT_OP_LOADSIG:
                line.mnemonic = QStringLiteral("LOADSIG");
                line.operands = QStringLiteral("%1 = %2").arg(reg(instr.dst),
                                                              signalRef(instr.imm, channelNames));
                break;
            case SCRIPT_OP_STORESIG:
                line.mnemonic = QStringLiteral("STORESIG");
                line.operands = QStringLiteral("%1 = %2").arg(signalRef(instr.imm, channelNames),
                                                              reg(instr.a));
                break;
            case SCRIPT_OP_LOADST:
                line.mnemonic = QStringLiteral("LOADST");
                line.operands = QStringLiteral("%1 = state[%2]").arg(reg(instr.dst)).arg(instr.imm);
                break;
            case SCRIPT_OP_STOREST:
                line.mnemonic = QStringLiteral("STOREST");
                line.operands = QStringLiteral("state[%1] = %2").arg(instr.imm).arg(reg(instr.a));
                break;
            case SCRIPT_OP_MOV:
                line.mnemonic = QStringLiteral("MOV");
                line.operands = QStringLiteral("%1 = %2").arg(reg(instr.dst), reg(instr.a));
                break;
            case SCRIPT_OP_JMP:
                line.mnemonic = QStringLiteral("JMP");
                // An INSTRUCTION index, which is why the listing is numbered in
                // instructions: "-> 12" has to name a line the reader can find.
                line.operands = QStringLiteral("-> %1").arg(instr.imm);
                break;
            case SCRIPT_OP_JZ:
                line.mnemonic = QStringLiteral("JZ");
                line.operands = QStringLiteral("if %1 == 0 -> %2").arg(reg(instr.a)).arg(instr.imm);
                break;
            case SCRIPT_OP_JNZ:
                line.mnemonic = QStringLiteral("JNZ");
                line.operands = QStringLiteral("if %1 != 0 -> %2").arg(reg(instr.a)).arg(instr.imm);
                break;
            case SCRIPT_OP_HALT:
                line.mnemonic = QStringLiteral("HALT");
                break;
            case SCRIPT_OP_RXCOUNT:
            case SCRIPT_OP_RXBYTE:
            case SCRIPT_OP_RXBITS:
            case SCRIPT_OP_RXID:
            case SCRIPT_OP_RXLEN:
            case SCRIPT_OP_RXPOP:
            case SCRIPT_OP_RXLOST:
            case SCRIPT_OP_TXBYTE:
            case SCRIPT_OP_TXBITS:
            case SCRIPT_OP_TXSEND:
            case SCRIPT_OP_TXCLEAR:
                describeFrameOp(instr, &line);
                break;
            case SCRIPT_OP_TABLE: {
                // Version 3 (TABLES): the table's row, numbered from 1 as the
                // Tables window lists them, and the three input registers; an
                // axis the table does not have ignores its own.
                const quint32 row = SCRIPT_TABLE_INDEX(instr.imm);
                const QString name = tableNames.value(quint16(row));
                line.mnemonic = QStringLiteral("TABLE");
                line.operands = QStringLiteral("%1 = table %2%3 at (%4, %5, %6)")
                                    .arg(reg(instr.dst))
                                    .arg(row + 1)
                                    .arg(name.isEmpty() ? QString()
                                                        : QStringLiteral(" (%1)").arg(name))
                                    .arg(reg(instr.a), reg(instr.b),
                                         reg(quint8(SCRIPT_TABLE_Z(instr.imm))));
                break;
            }
            default:
                // Unreachable: script_verify() returns ERR_OPCODE for anything
                // not handled above, and this function returned early on that.
                // Kept so a future opcode added to the verifier and not to this
                // switch shows up as a named gap instead of a blank line.
                line.mnemonic = QStringLiteral("?");
                line.operands = QStringLiteral("unknown opcode 0x%1")
                                    .arg(instr.op, 2, 16, QLatin1Char('0'));
                break;
            }
        }
        out.lines.append(line);
    }
    return out;
}

QString scriptListingSummary(const ScriptListing &listing)
{
    if (!listing.valid) {
        if (listing.imageBytes == 0) {
            return QCoreApplication::translate("ct::ScriptDisassembler",
                                               "This document holds no compiled script.");
        }
        // The verifier's words, because they are the same words the Send would
        // refuse with — a user who sees "checksum mismatch" here and "checksum
        // mismatch" there is looking at one fault, not two.
        return QCoreApplication::translate(
                   "ct::ScriptDisassembler",
                   "This is not a script image the device would accept (%1), so it cannot "
                   "be listed. %2 bytes.")
            .arg(listing.error)
            .arg(listing.imageBytes);
    }

    // The instruction count against the device's ceiling, because that ceiling
    // is the one a script actually runs into (SCRIPT_MAX_INSTRUCTIONS), and a
    // listing that showed a count with nothing to measure it against would
    // leave the reader to guess whether 900 was a lot.
    QString text = QCoreApplication::translate(
                       "ct::ScriptDisassembler",
                       "%1 of %2 instructions, %3 state register(s), %4 bytes of bytecode "
                       "(%5 bytes with the header).")
                       .arg(listing.instructionCount)
                       .arg(listing.maxInstructions)
                       .arg(listing.stateCount)
                       .arg(listing.codeBytes)
                       .arg(listing.imageBytes);
    if (!listing.links.isEmpty()) {
        // Version 2: what the L-numbers in the operands are.
        text += QCoreApplication::translate("ct::ScriptDisassembler",
                                            " Frame links (bytecode version %1): %2.")
                    .arg(listing.version)
                    .arg(listing.links.join(QStringLiteral("; ")));
    }
    if (listing.hasTickEntry) {
        text += QCoreApplication::translate("ct::ScriptDisassembler",
                                            " on_tick starts at instruction %1.")
                    .arg(listing.entryTick);
    } else {
        // A legal image that never runs. Worth saying plainly: it verifies, it
        // loads, the device reports a script present — and nothing happens.
        text += QCoreApplication::translate(
            "ct::ScriptDisassembler",
            " This image implements no on_tick, so the device would load it and never "
            "run it.");
    }
    return text;
}

} // namespace ct
