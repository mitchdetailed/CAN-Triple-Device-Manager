/* The CAN Triple 2.0 unit's own answers about a plan, for test_plan_v2: the
 * capacity report it sends, what it would answer a plan's ask
 * (engine_plan_verdict, and the room its names take), and the dependency
 * references its SAVE counts, from the real store and engine (firmware/v2/src)
 * compiled for the host, against RAM models of the configuration flash and its
 * staging copy (firmware/v2/test/test_engine_plan.c's harness).
 *
 * A library of its own, built with only the 2.0 include directory: the 2.0
 * headers define the names the Manager's mirror does (CMD_*, the records), so
 * the two meet only through these plain functions. */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "engine_core.h"
#include "flash_store.h"
#include "label_store.h"
#include "retained_store.h" /* PreserveEntry */

/* ------------------------------------------------- the flash and staging */

#define PAGE 2048u
static uint8_t g_run[FLASH_STORE_CAPACITY];
static uint8_t g_stage[FLASH_STORE_CAPACITY];

static bool nor(uint8_t *region, uint32_t offset, const uint8_t *data, uint32_t length)
{
    if (offset + length > FLASH_STORE_CAPACITY || (offset & 7u) || (length & 7u))
        return false;
    for (uint32_t i = 0; i < length; ++i)
        region[offset + i] &= data[i];
    return true;
}

static bool runErase(void)
{
    memset(g_run, 0xFF, sizeof(g_run));
    return true;
}

static bool runEraseRange(uint32_t offset, uint32_t length)
{
    if (offset % PAGE || length % PAGE || offset + length > FLASH_STORE_CAPACITY)
        return false;
    memset(&g_run[offset], 0xFF, length);
    return true;
}

static bool runProgram(uint32_t offset, const uint8_t *data, uint32_t length)
{
    return nor(g_run, offset, data, length);
}

static const uint8_t *runData(void) { return g_run; }

static bool stageErase(void)
{
    memset(g_stage, 0xFF, sizeof(g_stage));
    return true;
}

static bool stageProgram(uint32_t offset, const uint8_t *data, uint32_t length)
{
    return nor(g_stage, offset, data, length);
}

static const uint8_t *stageData(void) { return g_stage; }

static const FlashStoreDriver kRun = {runErase, runProgram, runData, runEraseRange, PAGE};
static const FlashStoreDriver kStage = {stageErase, stageProgram, stageData, NULL, 0u};

/* A frame on a bus, received or transmitted (v2o_script_run). */
typedef struct {
    uint32_t tick;
    uint8_t bus;
    uint32_t id;
    uint8_t len;
    uint8_t data[64];
} V2oFrame;

/* Where the transmitted frames go while v2o_script_run collects them. */
static V2oFrame *g_rec;
static unsigned g_rec_max, g_rec_count;
static uint32_t g_rec_tick;

static bool hostTransmit(uint8_t bus, uint32_t id, uint8_t ext, uint8_t fd, uint8_t brs,
                         const uint8_t *data, uint8_t len, uint32_t *ticket)
{
    (void)fd;
    (void)brs;
    if (g_rec && g_rec_count < g_rec_max) {
        V2oFrame *f = &g_rec[g_rec_count++];
        memset(f, 0, sizeof(*f));
        f->tick = g_rec_tick;
        f->bus = bus;
        f->id = id | (ext ? 0x80000000u : 0u); /* an extended identifier: its top bit */
        f->len = (len > 64u) ? 64u : len;
        memcpy(f->data, data, f->len);
    }
    if (ticket)
        *ticket = 1u;
    return true;
}

/* A start with nothing stored, on the default plan, with staging. */
static void boot(void)
{
    static bool uid_set;
    if (!uid_set) {
        static const uint8_t uid[CONFIG_UID_LEN] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
        flash_store_set_device_uid(uid);
        uid_set = true;
    }
    memset(g_run, 0xFF, sizeof(g_run));
    memset(g_stage, 0xFF, sizeof(g_stage));
    flash_store_init(&kRun);
    flash_store_set_staging(&kStage);
    static const EngineCallbacks cb = {.transmit_can = hostTransmit};
    engine_init(&cb);
    ControlCanPayload out[3];
    (void)engine_load_config(out);
}

/* ------------------------------------------------------- the answers */

static const CapacityReport k_report = CAPACITY_REPORT_INIT;

/* The capacity report, as the unit sends it and its .ctf carries it. */
const unsigned char *v2o_report(unsigned *size)
{
    *size = (unsigned)sizeof(k_report);
    return (const unsigned char *)&k_report;
}

unsigned v2o_table_count(void) { return FLASH_NUM_TABLES; }

/* The verdict a Send declaring this plan would get from the engine and the
 * store (0, ERR_OUT_OF_BOUNDS, ERR_NO_ROOM), its configuration flash and the
 * RAM of its slices. The names' room is the glue's to judge: v2o_plan_names. */
unsigned v2o_plan_verdict(const uint16_t *cap, uint32_t *flash, uint32_t *arena)
{
    return engine_plan_verdict(cap, flash, arena);
}

/* The room this plan's names take in a staging half: its names, a unit for
 * each channel, `value_names` (phase 4, step 3b) and `notes` slots (Config
 * Notes), as a Send lays them out. */
uint32_t v2o_plan_names(const uint16_t *cap, unsigned value_names, unsigned notes)
{
    LabelGeometry g;
    label_geometry(&g, LABEL_KIND_COUNT, cap[ENGINE_TABLE_MESSAGES], cap[ENGINE_TABLE_SIGNALS],
                   cap[ENGINE_TABLE_RELAYS], (uint16_t)value_names, (uint16_t)notes);
    return label_region_used(&g);
}

/* The values the unit keeps across power cycles for these records, counted by
 * its own walk (engine_retained_next) once they are staged, saved, activated
 * and loaded: `channels` float channels of no message, those whose flagged[]
 * byte is set carrying SIG_BITS_RETAIN, and the counters and integrators given.
 * Negative when the Send could not be put in place. */
long v2o_retained(uint16_t channels, const uint8_t *flagged, const void *counters, unsigned nc,
                  const void *integrators, unsigned ni)
{
    boot();
    uint16_t cap[FLASH_NUM_TABLES];
    memset(cap, 0, sizeof(cap));
    cap[ENGINE_TABLE_SIGNALS] = channels;
    cap[ENGINE_TABLE_COUNTERS] = (uint16_t)nc;
    cap[ENGINE_TABLE_INTEGRATORS] = (uint16_t)ni;
    static CanSignalConfig sigs[2048];
    if (channels > sizeof(sigs) / sizeof(sigs[0]))
        return -1;
    for (unsigned s = 0; s < channels; ++s) {
        CanSignalConfig *c = &sigs[s];
        memset(c, 0, sizeof(*c));
        c->factor = 1.0f;
        c->min_val = -1.0e9f;
        c->max_val = 1.0e9f;
        sig_set_header(c, SIG_MSG_NONE, 0, 1);
        sig_set_bits(c, 0, 32, SIGNAL_TYPE_FLOAT, 0, 0);
        sig_set_retain(c, flagged[s]);
    }
    if (!engine_clear_config())
        return -2;
    engine_begin_config();
    if (engine_stage_plan_check(cap) != 0u || !flash_store_set_plan(cap)) {
        engine_abandon_send();
        return -3;
    }
#define WRITE(table, n, arr) ((n) == 0u || engine_table_write((table), 0, (uint16_t)(n), (const uint8_t *)(arr)))
    if (!WRITE(ENGINE_TABLE_SIGNALS, channels, sigs) || !WRITE(ENGINE_TABLE_COUNTERS, nc, counters)
        || !WRITE(ENGINE_TABLE_INTEGRATORS, ni, integrators)) {
        engine_abandon_send();
        return -4;
    }
#undef WRITE
    ControlCanPayload setup[3];
    memset(setup, 0, sizeof(setup));
    if (!engine_save_config(setup))
        return -5;
    if (engine_send_staged()) {
        uint16_t crc = 0u;
        uint32_t need = 0u, have = 0u;
        if (!flash_store_staged_valid(&crc) || !engine_staged_fits(&need, &have))
            return -6;
        engine_suspend();
        if (!flash_store_activate())
            return -7;
        ControlCanPayload out[3];
        if (!engine_load_config(out))
            return -8;
    }
    long n = 0;
    uint32_t cursor = 0u;
    PreserveEntry e;
    while (engine_retained_next(&cursor, &e))
        ++n;
    return n;
}

/* What a SAVE needs of the engine's RAM for these records, whole: a staged
 * Send of `channels` float channels of no message, the messages given (at
 * least four messages' room, for the message terms) and the records given,
 * each table planned at exactly its count. Its slices (the plan's), its
 * references and (phase 4, step 4c) its transmit queues' least, as
 * engine_staged_fits counts them; `slices` gets the plan's slices. Negative
 * when the Send could not be staged. The records are the 2.0's, byte for byte
 * the Manager's structs; the lookup tables' chunks only take their room. */
long v2o_save_need(uint16_t channels, const void *constants, unsigned nk, const void *t2x16,
                   unsigned n2, const void *t8x8, unsigned n8, const void *math, unsigned nm,
                   const void *counters, unsigned nc, const void *conditions, unsigned nd,
                   const void *messages, unsigned nmsg, const void *tdefs, unsigned ntd,
                   const void *tchunks, unsigned ntc, unsigned long *slices_out)
{
    boot();
    uint16_t cap[FLASH_NUM_TABLES];
    memset(cap, 0, sizeof(cap));
    cap[ENGINE_TABLE_MESSAGES] = (uint16_t)(nmsg > 4u ? nmsg : 4u);
    cap[ENGINE_TABLE_SIGNALS] = channels;
    cap[ENGINE_TABLE_CONSTANTS] = (uint16_t)nk;
    cap[ENGINE_TABLE_TABLES_2X16_DEF] = cap[ENGINE_TABLE_TABLES_2X16_OUT] = (uint16_t)n2;
    cap[ENGINE_TABLE_TABLES_8X8_DEF] = (uint16_t)n8;
    cap[ENGINE_TABLE_TABLES_8X8_ROW] = (uint16_t)(n8 * TABLE_8X8_SITES);
    cap[ENGINE_TABLE_MATH] = (uint16_t)nm;
    cap[ENGINE_TABLE_COUNTERS] = (uint16_t)nc;
    cap[ENGINE_TABLE_CONDITIONS] = (uint16_t)nd;
    cap[ENGINE_TABLE_TABLES] = (uint16_t)ntd;
    cap[ENGINE_TABLE_TABLE_DATA] = (uint16_t)ntc;
    uint32_t slices = 0u;
    if (!engine_plan_ram(cap, &slices, NULL))
        return -1;
    if (!engine_clear_config())
        return -2;
    engine_begin_config();
    if (engine_stage_plan_check(cap) != 0u || !flash_store_set_plan(cap)) {
        engine_abandon_send();
        return -3;
    }
    static CanSignalConfig sigs[2048];
    if (channels > sizeof(sigs) / sizeof(sigs[0])) {
        engine_abandon_send();
        return -4;
    }
    for (unsigned s = 0; s < channels; ++s) {
        CanSignalConfig *c = &sigs[s];
        memset(c, 0, sizeof(*c));
        c->factor = 1.0f;
        c->min_val = -1.0e9f;
        c->max_val = 1.0e9f;
        sig_set_header(c, SIG_MSG_NONE, 0, 1);
        sig_set_bits(c, 0, 32, SIGNAL_TYPE_FLOAT, 0, 0);
    }
#define WRITE(table, n, arr) ((n) == 0u || engine_table_write((table), 0, (uint16_t)(n), (const uint8_t *)(arr)))
    const bool sent = WRITE(ENGINE_TABLE_MESSAGES, nmsg, messages)
                      && WRITE(ENGINE_TABLE_SIGNALS, channels, sigs)
                      && WRITE(ENGINE_TABLE_CONSTANTS, nk, constants)
                      && WRITE(ENGINE_TABLE_TABLES_2X16_DEF, n2, t2x16)
                      && WRITE(ENGINE_TABLE_TABLES_8X8_DEF, n8, t8x8)
                      && WRITE(ENGINE_TABLE_MATH, nm, math)
                      && WRITE(ENGINE_TABLE_COUNTERS, nc, counters)
                      && WRITE(ENGINE_TABLE_CONDITIONS, nd, conditions)
                      && WRITE(ENGINE_TABLE_TABLE_DATA, ntc, tchunks)
                      && WRITE(ENGINE_TABLE_TABLES, ntd, tdefs);
#undef WRITE
    ControlCanPayload setup[3];
    memset(setup, 0, sizeof(setup));
    uint16_t crc = 0u;
    uint32_t need = 0u, have = 0u;
    if (!sent || !engine_save_config(setup) || !flash_store_staged_valid(&crc)) {
        engine_abandon_send();
        return -5;
    }
    (void)engine_staged_fits(&need, &have);
    engine_abandon_send();
    if (need < ((slices + 1u) & ~1u))
        return -6;
    if (slices_out)
        *slices_out = slices;
    return (long)need;
}

/* Maths rows as the unit runs them — averages among them (MATH_OP_EMA, 2.0.12),
 * whose output moves with time: `channels` float channels of no message, then
 * the rows exactly as a Send writes them (the Manager's MathConfig is the
 * unit's, byte for byte), staged, saved, activated and loaded. Then `passes`
 * passes of `ms` each, input channel inputs[k] held at values[pass * ninputs +
 * k] by an override from the start of each pass's step, and every channel's
 * value after each pass into out[pass * channels + channel]. Negative when the
 * Send was refused. */
long v2o_math_run(uint16_t channels, const void *math, unsigned nm, const uint16_t *inputs,
                  unsigned ninputs, const float *values, unsigned passes, uint16_t ms, float *out)
{
    boot();
    uint16_t cap[FLASH_NUM_TABLES];
    memset(cap, 0, sizeof(cap));
    cap[ENGINE_TABLE_MESSAGES] = 4u;
    cap[ENGINE_TABLE_SIGNALS] = channels;
    cap[ENGINE_TABLE_MATH] = (uint16_t)(nm ? nm : 1u);
    if (!engine_clear_config())
        return -1;
    engine_begin_config();
    if (engine_stage_plan_check(cap) != 0u || !flash_store_set_plan(cap)) {
        engine_abandon_send();
        return -2;
    }
    static CanSignalConfig sigs[2048];
    if (channels > sizeof(sigs) / sizeof(sigs[0])) {
        engine_abandon_send();
        return -3;
    }
    for (unsigned s = 0; s < channels; ++s) {
        CanSignalConfig *c = &sigs[s];
        memset(c, 0, sizeof(*c));
        c->factor = 1.0f;
        c->min_val = -1.0e9f;
        c->max_val = 1.0e9f;
        sig_set_header(c, SIG_MSG_NONE, 0, 1);
        sig_set_bits(c, 0, 32, SIGNAL_TYPE_FLOAT, 0, 0);
    }
#define WRITE(table, n, arr) ((n) == 0u || engine_table_write((table), 0, (uint16_t)(n), (const uint8_t *)(arr)))
    const bool sent = WRITE(ENGINE_TABLE_SIGNALS, channels, sigs) && WRITE(ENGINE_TABLE_MATH, nm, math);
#undef WRITE
    ControlCanPayload setup[3];
    memset(setup, 0, sizeof(setup));
    uint16_t crc = 0u;
    uint32_t need = 0u, have = 0u;
    if (!sent || !engine_save_config(setup) || !flash_store_staged_valid(&crc)
        || !engine_staged_fits(&need, &have)) {
        engine_abandon_send();
        return -4;
    }
    engine_suspend();
    ControlCanPayload loaded[3];
    if (!flash_store_activate() || !engine_load_config(loaded))
        return -5;
    engine_set_incremental(true);
    engine_set_pass_refresh(true);
    for (unsigned p = 0; p < passes; ++p) {
        for (unsigned k = 0; k < ninputs; ++k)
            if (engine_set_override(inputs[k], 1, values[p * ninputs + k]) != ERR_OK)
                return -6;
        engine_tick_calc(ms);
        for (unsigned s = 0; s < channels; ++s)
            out[p * channels + s] = engine_signal_value((uint16_t)s);
    }
    return 0;
}

/* A device script as the unit runs it (bytecode version 2's frame buffers
 * among it): the message and channel records in the 2.0's own forms (14 and
 * 36 bytes) and the script's chunks, staged, saved — `need` gets what the SAVE
 * counted of the arena, its frame buffers with it — activated and loaded, and
 * `verdict` what the unit made of the script (ScriptStatus.verify_result).
 * Then `ticks` passes of 10 ms, each after the frames of `in` whose tick it is
 * have arrived on their buses, with every frame the unit transmits collected
 * into `out` (up to `max_out`), and each channel's value after the last pass
 * into `values` (`ns` of them). Negative when the Send was refused; otherwise
 * the frames transmitted. */
long v2o_script_run(const void *messages, unsigned nm, const void *signals, unsigned ns,
                    const void *chunks, unsigned nchunks, const V2oFrame *in, unsigned nin,
                    unsigned ticks, V2oFrame *out, unsigned max_out, float *values,
                    uint32_t *need, uint8_t *verdict)
{
    boot();
    uint16_t cap[FLASH_NUM_TABLES];
    memset(cap, 0, sizeof(cap));
    cap[ENGINE_TABLE_MESSAGES] = (uint16_t)(nm ? nm : 1u);
    cap[ENGINE_TABLE_SIGNALS] = (uint16_t)(ns ? ns : 1u);
    cap[ENGINE_TABLE_SCRIPT] = (uint16_t)(nchunks ? nchunks : 1u);
    if (!engine_clear_config())
        return -1;
    engine_begin_config();
    if (engine_stage_plan_check(cap) != 0u || !flash_store_set_plan(cap)) {
        engine_abandon_send();
        return -2;
    }
#define WRITE(table, n, arr) ((n) == 0u || engine_table_write((table), 0, (uint16_t)(n), (const uint8_t *)(arr)))
    const bool sent = WRITE(ENGINE_TABLE_MESSAGES, nm, messages)
                      && WRITE(ENGINE_TABLE_SIGNALS, ns, signals)
                      && WRITE(ENGINE_TABLE_SCRIPT, nchunks, chunks);
#undef WRITE
    ControlCanPayload setup[3];
    memset(setup, 0, sizeof(setup));
    uint16_t crc = 0u;
    uint32_t have = 0u;
    if (!sent || !engine_save_config(setup) || !flash_store_staged_valid(&crc)
        || !engine_staged_fits(need, &have)) {
        engine_abandon_send();
        return -4;
    }
    engine_suspend();
    ControlCanPayload loaded[3];
    if (!flash_store_activate() || !engine_load_config(loaded))
        return -5;
    for (uint8_t b = 1; b <= 3; ++b)
        engine_set_bus_state(b, 1);
    ScriptStatus st;
    engine_script_status(&st);
    *verdict = st.verify_result;
    g_rec = out;
    g_rec_max = max_out;
    g_rec_count = 0u;
    for (unsigned t = 0; t < ticks; ++t) {
        g_rec_tick = t;
        for (unsigned k = 0; k < nin; ++k)
            if (in[k].tick == t)
                engine_process_can(in[k].bus, in[k].id, 0, in[k].len > 8u, in[k].data, in[k].len);
        engine_tick(10);
    }
    g_rec = NULL;
    for (unsigned s = 0; s < ns; ++s)
        values[s] = engine_signal_value((uint16_t)s);
    return (long)g_rec_count;
}

/* The gateway's functions (firmware 2.1.0, store v26) as the unit runs them: a
 * configuration's tables in the unit's own record forms — tables[t] holding
 * counts[t] records of table t, as a Send writes them — and its bus setup
 * (`setup`, three 13-byte records) and its two device-channel lists (`devch`,
 * DEVCH_COUNT slots, and `devch_ext`, DEVCH_EXT_COUNT; NULL for none), staged,
 * saved, activated and loaded, with each bus's bit rates told as the glue tells
 * them. Then `ticks` services of `tick_ms`, each after the frames of `in` whose
 * tick it is have arrived (the frames' extended flag is the identifier's top
 * bit, 0x80000000), with every frame the unit transmits collected into `out`
 * (up to `max_out`), and the first `nvalues` channels' values after the last
 * into `values`. Negative when the Send was refused; otherwise the frames
 * transmitted. */
long v2o_gateway_run(const void *const *tables, const unsigned *counts, const void *setup,
                     const void *devch, const void *devch_ext,
                     const V2oFrame *in, unsigned nin, unsigned ticks, uint16_t tick_ms,
                     V2oFrame *out, unsigned max_out, float *values, unsigned nvalues)
{
    boot();
    uint16_t cap[FLASH_NUM_TABLES];
    for (int t = 0; t < FLASH_NUM_TABLES; ++t)
        cap[t] = (uint16_t)counts[t];
    if (cap[ENGINE_TABLE_MESSAGES] < 4u)
        cap[ENGINE_TABLE_MESSAGES] = 4u;
    if (!engine_clear_config())
        return -1;
    engine_begin_config();
    if (engine_stage_plan_check(cap) != 0u || !flash_store_set_plan(cap)) {
        engine_abandon_send();
        return -2;
    }
    for (int t = 0; t < FLASH_NUM_TABLES; ++t)
        if (counts[t] != 0u
            && !engine_table_write((EngineTable)t, 0, (uint16_t)counts[t], (const uint8_t *)tables[t])) {
            engine_abandon_send();
            return -3;
        }
    if (devch) {
        DeviceChannelsConfig dc;
        memcpy(&dc, devch, sizeof(dc));
        engine_set_device_channels(&dc);
    }
    if (devch_ext) {
        DeviceChannelsExtConfig dx;
        memcpy(&dx, devch_ext, sizeof(dx));
        engine_set_device_channels_ext(&dx);
    }
    ControlCanPayload bus[3];
    memcpy(bus, setup, sizeof(bus));
    uint16_t crc = 0u;
    uint32_t need = 0u, have = 0u;
    if (!engine_save_config(bus) || !flash_store_staged_valid(&crc)
        || !engine_staged_fits(&need, &have)) {
        engine_abandon_send();
        return -4;
    }
    engine_suspend();
    ControlCanPayload loaded[3];
    if (!flash_store_activate() || !engine_load_config(loaded))
        return -5;
    for (uint8_t b = 1; b <= 3; ++b) {
        engine_set_bus_state(b, loaded[b - 1].mode != 0u ? 1u : 0u);
        engine_set_bus_bitrate(b, loaded[b - 1].baud_rate, loaded[b - 1].data_baud_rate);
        engine_set_bus_idle(b, loaded[b - 1].idle_ms);
    }
    g_rec = out;
    g_rec_max = max_out;
    g_rec_count = 0u;
    for (unsigned t = 0; t < ticks; ++t) {
        g_rec_tick = t;
        for (unsigned k = 0; k < nin; ++k)
            if (in[k].tick == t)
                engine_process_can(in[k].bus, in[k].id & 0x1FFFFFFFu, (in[k].id >> 31) & 1u,
                                   in[k].len > 8u, in[k].data, in[k].len);
        engine_tick(tick_ms);
    }
    g_rec = NULL;
    for (unsigned s = 0; s < nvalues; ++s)
        values[s] = engine_signal_value((uint16_t)s);
    return (long)g_rec_count;
}

/* Lookup tables of any shape (store v25) as the unit runs them: `channels`
 * float channels of no message, then the tables' chunks and Defs exactly as a
 * Send writes them (the Manager's TableDef and TableChunk are the unit's, byte
 * for byte), staged, saved, activated and loaded. Then each probe: the input
 * channels inputs[0..ninputs) held at the probe's values by overrides, two
 * passes, and every channel's value into out[probe * channels + channel].
 * Negative when the Send was refused. */
long v2o_tables_eval(uint16_t channels, const void *defs, unsigned ndefs, const void *chunks,
                     unsigned nchunks, const uint16_t *inputs, unsigned ninputs,
                     const float *probes, unsigned nprobes, float *out)
{
    boot();
    uint16_t cap[FLASH_NUM_TABLES];
    memset(cap, 0, sizeof(cap));
    cap[ENGINE_TABLE_MESSAGES] = 4u;
    cap[ENGINE_TABLE_SIGNALS] = channels;
    cap[ENGINE_TABLE_TABLES] = (uint16_t)(ndefs ? ndefs : 1u);
    cap[ENGINE_TABLE_TABLE_DATA] = (uint16_t)(nchunks ? nchunks : 1u);
    if (!engine_clear_config())
        return -1;
    engine_begin_config();
    if (engine_stage_plan_check(cap) != 0u || !flash_store_set_plan(cap)) {
        engine_abandon_send();
        return -2;
    }
    static CanSignalConfig sigs[2048];
    if (channels > sizeof(sigs) / sizeof(sigs[0])) {
        engine_abandon_send();
        return -3;
    }
    for (unsigned s = 0; s < channels; ++s) {
        CanSignalConfig *c = &sigs[s];
        memset(c, 0, sizeof(*c));
        c->factor = 1.0f;
        c->min_val = -1.0e9f;
        c->max_val = 1.0e9f;
        sig_set_header(c, SIG_MSG_NONE, 0, 1);
        sig_set_bits(c, 0, 32, SIGNAL_TYPE_FLOAT, 0, 0);
    }
#define WRITE(table, n, arr) ((n) == 0u || engine_table_write((table), 0, (uint16_t)(n), (const uint8_t *)(arr)))
    const bool sent = WRITE(ENGINE_TABLE_SIGNALS, channels, sigs)
                      && WRITE(ENGINE_TABLE_TABLE_DATA, nchunks, chunks)
                      && WRITE(ENGINE_TABLE_TABLES, ndefs, defs);
#undef WRITE
    ControlCanPayload setup[3];
    memset(setup, 0, sizeof(setup));
    uint16_t crc = 0u;
    uint32_t need = 0u, have = 0u;
    if (!sent || !engine_save_config(setup) || !flash_store_staged_valid(&crc)
        || !engine_staged_fits(&need, &have)) {
        engine_abandon_send();
        return -4;
    }
    engine_suspend();
    ControlCanPayload loaded[3];
    if (!flash_store_activate() || !engine_load_config(loaded))
        return -5;
    engine_set_incremental(false);
    engine_set_pass_refresh(false);
    for (unsigned p = 0; p < nprobes; ++p) {
        for (unsigned k = 0; k < ninputs; ++k)
            if (engine_set_override(inputs[k], 1, probes[p * ninputs + k]) != ERR_OK)
                return -6;
        engine_tick_calc(10);
        engine_tick_calc(10);
        for (unsigned s = 0; s < channels; ++s)
            out[p * channels + s] = engine_signal_value((uint16_t)s);
    }
    return 0;
}
