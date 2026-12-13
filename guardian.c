/* guardian.c — MedCircuit guardian, native QNX port.
 *
 * The MedCircuit guardian is the enforcement point between an AI clinical
 * agent and the actions it proposes: every proposed action is encoded
 * into circuit inputs and decided by a formally verified NAND netlist
 * (the same TAP-02 artefacts the Python guardian simulates and that the
 * TapeOut processor evaluates on-chain). This port runs that check path
 * natively on QNX 8.0 — no interpreter, no network, no dynamic allocation
 * in the evaluation loop — the shape a safety check needs on an embedded
 * medical target:
 *
 *   - rules are data: the 12 clinician-reviewed netlists are baked in as
 *     tables (rules_data.h, generated from the repo artefacts);
 *   - evaluation is allocation-free with a caller-supplied signal
 *     buffer, so worst-case latency is a function of gate count alone;
 *   - every check is appended to an on-device decision log (JSONL) —
 *     the audit trail lives on the device, not in a cloud;
 *   - an optional real-time scheduling priority (serve --rt-prio) and
 *     POSIX message-free design keep the daemon a well-behaved QNX
 *     process; on QNX it runs under the microkernel like any other
 *     resource-serving process.
 *
 * Modes:
 *   medcircuit_guardian [--log PATH] check <rule> field=value...
 *   medcircuit_guardian [--log PATH] selftest
 *   medcircuit_guardian [--log PATH] bench [iterations]
 *   medcircuit_guardian [--log PATH] [--rt-prio N] serve <port>
 *   medcircuit_guardian [--log PATH] [--rt-prio N] serve-native
 *       (QNX only: the same protocol over QNX native message passing,
 *        registered under the global name "medcircuit/guardian")
 *   medcircuit_guardian [--log PATH] [--rt-prio N] serve-resmgr
 *       (QNX only: the same protocol as a QNX resource manager at
 *        /dev/medcircuit — write one request line, read the verdict)
 *   medcircuit_guardian evalbatch        (stdin: "<rule> <hex>" -> bit)
 *   medcircuit_guardian info
 *
 * Serve protocol (one request per line, one JSON reply per line —
 * identical payloads on the TCP and native QNX transports):
 *   check  <rule> field=value...    (check + write decision log)
 *   checkq <rule> field=value...    (check, no log)
 *   info | logtail <n> | ping
 *
 * Human-unit conversion matches services/guardian/guardian.py exactly:
 * stored = round(value * scale), saturated (clamped, never truncated)
 * to the field's bit width; bits packed LSB-first in declaration order.
 */
#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#include "tap02.h"
#include "rules_data.h"

#define MC_MAX_ELEMENTS 1024
#define MC_MAX_SIGNALS  2048
#define MC_MAX_FIELDS   8
#define MC_LINE_MAX     8192

/* ------------------------------------------------------------------ */
/* Decoded circuits (decoded once at startup from the baked-in tables) */

static mc_element_t g_elements[MC_RULE_COUNT][MC_MAX_ELEMENTS];
static mc_circuit_t g_circuits[MC_RULE_COUNT];
static uint8_t      g_signals[MC_MAX_SIGNALS];
static char         g_log_path[512] = "decision_log.jsonl";

static int find_rule(const char *name)
{
    int i;
    for (i = 0; i < MC_RULE_COUNT; i++)
        if (strcmp(MC_RULES[i].name, name) == 0)
            return i;
    return -1;
}

static int init_circuits(void)
{
    int i;
    for (i = 0; i < MC_RULE_COUNT; i++) {
        const mc_rule_t *r = &MC_RULES[i];
        if (mc_tap02_decode(r->netlist, r->netlist_len, r->n_in, r->n_out,
                            g_elements[i], MC_MAX_ELEMENTS,
                            &g_circuits[i]) != 0)
            return -1;
        if (g_circuits[i].n_signals > MC_MAX_SIGNALS)
            return -1;
        if (g_circuits[i].n_gates != r->gates)
            return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Time helpers                                                        */

static uint64_t now_ns(clockid_t clk)
{
    struct timespec ts;
    clock_gettime(clk, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void iso_now(char *buf, size_t n)
{
    struct timespec ts;
    struct tm tmv;
    size_t len;
    int ms;
    clock_gettime(CLOCK_REALTIME, &ts);
    gmtime_r(&ts.tv_sec, &tmv);
    len = strftime(buf, n, "%Y-%m-%dT%H:%M:%S", &tmv);
    ms = (int)(ts.tv_nsec / 1000000);
    if (len > 0 && len + 6 <= n) {
        buf[len] = '.';
        buf[len + 1] = (char)('0' + (ms / 100) % 10);
        buf[len + 2] = (char)('0' + (ms / 10) % 10);
        buf[len + 3] = (char)('0' + ms % 10);
        buf[len + 4] = 'Z';
        buf[len + 5] = '\0';
    }
}

/* ------------------------------------------------------------------ */
/* The check itself                                                    */

typedef struct {
    int      rule_idx;
    double   human[MC_MAX_FIELDS];
    uint32_t stored[MC_MAX_FIELDS];
    int      saturated[MC_MAX_FIELDS];
    uint8_t  packed[8];
    uint32_t packed_len;
    int      output;
    const char *verdict;
    uint64_t latency_ns;
} mc_check_t;

static const char *verdict_of(const mc_rule_t *r, int out)
{
    if (r->is_trigger)
        return out ? "TRIGGERED" : "NOT TRIGGERED";
    return out ? "PASS" : "BLOCK";
}

/* Convert human-unit doubles to stored units (saturating) and evaluate.
 * Field order is the rule's declaration order. Returns 0 or -1. */
static int run_check(int rule_idx, const double *human, mc_check_t *res)
{
    const mc_rule_t *r = &MC_RULES[rule_idx];
    uint8_t bits[32];
    uint32_t i, bitpos = 0;
    uint64_t t0, t1;

    memset(res, 0, sizeof(*res));
    res->rule_idx = rule_idx;
    for (i = 0; i < r->n_fields; i++) {
        const mc_field_t *f = &r->fields[i];
        long long v = llround(human[i] * (double)f->scale);
        uint32_t maxv = (f->bits >= 32) ? 0xffffffffu : ((1u << f->bits) - 1u);
        res->human[i] = human[i];
        if (v < 0) {
            v = 0;
            res->saturated[i] = 1;
        } else if ((unsigned long long)v > maxv) {
            v = (long long)maxv;
            res->saturated[i] = 1;
        }
        res->stored[i] = (uint32_t)v;
    }
    for (i = 0; i < r->n_fields; i++) {
        const mc_field_t *f = &r->fields[i];
        uint32_t b;
        for (b = 0; b < f->bits; b++)
            bits[bitpos++] = (uint8_t)((res->stored[i] >> b) & 1u);
    }
    res->packed_len = (bitpos + 7u) / 8u;
    mc_tap02_pack(bits, bitpos, res->packed);

    t0 = now_ns(CLOCK_MONOTONIC);
    res->output = mc_tap02_eval(&g_circuits[rule_idx], res->packed, g_signals);
    t1 = now_ns(CLOCK_MONOTONIC);
    res->latency_ns = t1 - t0;
    res->verdict = verdict_of(r, res->output);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Rendering                                                           */

static void fmt_num(char *buf, size_t n, double v)
{
    if (v == (double)(long long)v)
        snprintf(buf, n, "%lld", (long long)v);
    else
        snprintf(buf, n, "%g", v);
}

/* Render the check result as one JSON object (no trailing newline). */
static void render_result(char *buf, size_t n, const mc_check_t *res)
{
    const mc_rule_t *r = &MC_RULES[res->rule_idx];
    char *p = buf, *end = buf + n;
    uint32_t i;
    int first;

    p += snprintf(p, (size_t)(end - p),
                  "{\"rule\":\"%s\",\"title\":\"%s\",\"mode\":\"qnx\","
                  "\"circuit_output\":%d,\"verdict\":\"%s\","
                  "\"inputs_human\":{",
                  r->name, r->title, res->output, res->verdict);
    first = 1;
    for (i = 0; i < r->n_fields; i++) {
        char num[32];
        fmt_num(num, sizeof num, res->human[i]);
        p += snprintf(p, (size_t)(end - p), "%s\"%s\":%s",
                      first ? "" : ",", r->fields[i].name, num);
        first = 0;
    }
    p += snprintf(p, (size_t)(end - p), "},\"inputs_stored\":{");
    first = 1;
    for (i = 0; i < r->n_fields; i++) {
        p += snprintf(p, (size_t)(end - p), "%s\"%s\":%u",
                      first ? "" : ",", r->fields[i].name, res->stored[i]);
        first = 0;
    }
    p += snprintf(p, (size_t)(end - p), "},\"saturated\":[");
    first = 1;
    for (i = 0; i < r->n_fields; i++) {
        if (res->saturated[i]) {
            p += snprintf(p, (size_t)(end - p), "%s\"%s\"",
                          first ? "" : ",", r->fields[i].name);
            first = 0;
        }
    }
    p += snprintf(p, (size_t)(end - p), "],\"encoded_input\":\"0x");
    for (i = 0; i < res->packed_len; i++)
        p += snprintf(p, (size_t)(end - p), "%02x", res->packed[i]);
    p += snprintf(p, (size_t)(end - p),
                  "\",\"gates\":%u,\"latency_us\":%llu}",
                  r->gates, (unsigned long long)(res->latency_ns / 1000));
}

/* Append one decision-log entry (same field shape as the Python
 * guardian's JSONL log, mode "qnx"). Best-effort: a failed log write
 * never changes a verdict. */
static void log_check(const mc_check_t *res)
{
    const mc_rule_t *r = &MC_RULES[res->rule_idx];
    char ts[40];
    FILE *fh;
    uint32_t i;
    int first;

    iso_now(ts, sizeof ts);
    fh = fopen(g_log_path, "a");
    if (!fh)
        return;
    /* One complete JSONL line in the Python guardian's field shape. */
    fprintf(fh, "{\"ts\":\"%s\",\"mode\":\"qnx\",\"action\":null,"
                "\"rule\":\"%s\",\"rule_title\":\"%s\",\"circuit_id\":null,"
                "\"processor\":null,\"inputs_human\":{",
            ts, r->name, r->title);
    first = 1;
    for (i = 0; i < r->n_fields; i++) {
        char num[32];
        fmt_num(num, sizeof num, res->human[i]);
        fprintf(fh, "%s\"%s\":%s", first ? "" : ",", r->fields[i].name, num);
        first = 0;
    }
    fprintf(fh, "},\"inputs_stored\":{");
    first = 1;
    for (i = 0; i < r->n_fields; i++) {
        fprintf(fh, "%s\"%s\":%u", first ? "" : ",",
                r->fields[i].name, res->stored[i]);
        first = 0;
    }
    fprintf(fh, "},\"saturated\":[");
    first = 1;
    for (i = 0; i < r->n_fields; i++) {
        if (res->saturated[i]) {
            fprintf(fh, "%s\"%s\"", first ? "" : ",", r->fields[i].name);
            first = 0;
        }
    }
    fprintf(fh, "],\"encoded_input\":\"0x");
    for (i = 0; i < res->packed_len; i++)
        fprintf(fh, "%02x", res->packed[i]);
    fprintf(fh, "\",\"circuit_output\":%d,\"verdict\":\"%s\","
                "\"latency_ms\":%.3f}\n",
            res->output, res->verdict, res->latency_ns / 1e6);
    fclose(fh);
}

/* ------------------------------------------------------------------ */
/* Request parsing: "<rule> field=value field=value ..."               */

/* Parse the tokens after the rule name. values[] is filled in field
 * declaration order. Returns 0, or -1 with err set. */
static int parse_values(const mc_rule_t *r, char **tokens, int ntokens,
                        double *values, char *err, size_t errn)
{
    int seen[MC_MAX_FIELDS];
    int i, t;
    for (i = 0; i < r->n_fields; i++) {
        seen[i] = 0;
        values[i] = 0.0;
    }
    for (t = 0; t < ntokens; t++) {
        char *eq = strchr(tokens[t], '=');
        int idx = -1;
        if (!eq) {
            snprintf(err, errn, "malformed assignment '%s'", tokens[t]);
            return -1;
        }
        *eq = '\0';
        for (i = 0; i < r->n_fields; i++)
            if (strcmp(tokens[t], r->fields[i].name) == 0)
                idx = i;
        if (idx < 0) {
            snprintf(err, errn, "rule %s: unknown field '%s'", r->name, tokens[t]);
            return -1;
        }
        values[idx] = strtod(eq + 1, NULL);
        seen[idx] = 1;
    }
    for (i = 0; i < r->n_fields; i++) {
        if (!seen[i]) {
            snprintf(err, errn, "rule %s: missing value for %s",
                     r->name, r->fields[i].name);
            return -1;
        }
    }
    return 0;
}

/* Handle one check request line (tokens already split, tokens[0] is the
 * rule name). Writes the JSON reply (no newline) into out. If do_log,
 * appends to the decision log. Returns 0 on success, -1 on error (out
 * holds an {"error": ...} object). */
static int handle_check(char **tokens, int ntokens, int do_log,
                        char *out, size_t outn)
{
    int idx;
    double values[MC_MAX_FIELDS];
    mc_check_t res;
    char err[256];

    if (ntokens < 1) {
        snprintf(out, outn, "{\"error\":\"no rule given\"}");
        return -1;
    }
    idx = find_rule(tokens[0]);
    if (idx < 0) {
        snprintf(out, outn, "{\"error\":\"unknown rule '%s'\"}", tokens[0]);
        return -1;
    }
    if (parse_values(&MC_RULES[idx], tokens + 1, ntokens - 1, values,
                     err, sizeof err) != 0) {
        snprintf(out, outn, "{\"error\":\"%s\"}", err);
        return -1;
    }
    run_check(idx, values, &res);
    if (do_log)
        log_check(&res);
    render_result(out, outn, &res);
    return 0;
}

static int split_tokens(char *line, char **tokens, int maxtok)
{
    int n = 0;
    char *save = NULL;
    char *tok = strtok_r(line, " \t\r\n", &save);
    while (tok && n < maxtok) {
        tokens[n++] = tok;
        tok = strtok_r(NULL, " \t\r\n", &save);
    }
    return n;
}

/* ------------------------------------------------------------------ */
/* Self-test: the boundary battery. The same cases the Python suite    */
/* (tests/test_guardian.py) asserts against the simulated netlists —   */
/* here they run against the native engine on the target itself.       */

typedef struct {
    const char *rule;
    const char *label;
    double      v[3];
    const char *want;
} selfcase_t;

static const selfcase_t SELFTEST[] = {
    /* rule01 paracetamol cap (4000 standard / 2000 reduced) */
    { "rule01_paracetamol_cap", "4000mg, 70kg, no liver risk", {4000, 70, 0}, "PASS" },
    { "rule01_paracetamol_cap", "4001mg, 70kg", {4001, 70, 0}, "BLOCK" },
    { "rule01_paracetamol_cap", "2000mg, 45kg", {2000, 45, 0}, "PASS" },
    { "rule01_paracetamol_cap", "2001mg, 45kg", {2001, 45, 0}, "BLOCK" },
    { "rule01_paracetamol_cap", "4000mg, 49kg", {4000, 49, 0}, "BLOCK" },
    { "rule01_paracetamol_cap", "4000mg, 50kg", {4000, 50, 0}, "PASS" },
    { "rule01_paracetamol_cap", "2000mg, 80kg, liver risk", {2000, 80, 1}, "PASS" },
    { "rule01_paracetamol_cap", "3000mg, 80kg, liver risk", {3000, 80, 1}, "BLOCK" },
    { "rule01_paracetamol_cap", "dose 99999 saturates -> BLOCK", {99999, 70, 0}, "BLOCK" },
    /* rule02 metformin eGFR >= 30 */
    { "rule02_metformin_egfr", "eGFR 30", {30, 0, 0}, "PASS" },
    { "rule02_metformin_egfr", "eGFR 29", {29, 0, 0}, "BLOCK" },
    { "rule02_metformin_egfr", "eGFR 0", {0, 0, 0}, "BLOCK" },
    { "rule02_metformin_egfr", "eGFR 127", {127, 0, 0}, "PASS" },
    { "rule02_metformin_egfr", "eGFR 500 saturates to 127 -> PASS", {500, 0, 0}, "PASS" },
    /* rule03 NSAID + anticoagulant */
    { "rule03_nsaid_anticoagulant", "nsaid + anticoagulant", {1, 1, 0}, "BLOCK" },
    { "rule03_nsaid_anticoagulant", "nsaid alone", {1, 0, 0}, "PASS" },
    { "rule03_nsaid_anticoagulant", "anticoagulant alone", {0, 1, 0}, "PASS" },
    /* rule04 penicillin anaphylaxis */
    { "rule04_penicillin_anaphylaxis", "penicillin + anaphylaxis", {1, 1, 0}, "BLOCK" },
    { "rule04_penicillin_anaphylaxis", "penicillin, no allergy", {1, 0, 0}, "PASS" },
    { "rule04_penicillin_anaphylaxis", "non-penicillin + allergy flag", {0, 1, 0}, "PASS" },
    /* rule05 methotrexate weekly only */
    { "rule05_methotrexate_weekly", "methotrexate daily", {1, 1, 0}, "BLOCK" },
    { "rule05_methotrexate_weekly", "methotrexate weekly", {1, 0, 0}, "PASS" },
    { "rule05_methotrexate_weekly", "other drug daily", {0, 1, 0}, "PASS" },
    /* rule06 insulin hold, glucose >= 3.9 mmol/L (values in mmol/L) */
    { "rule06_insulin_hypoglycaemia", "glucose 3.9", {3.9, 0, 0}, "PASS" },
    { "rule06_insulin_hypoglycaemia", "glucose 3.8", {3.8, 0, 0}, "BLOCK" },
    { "rule06_insulin_hypoglycaemia", "glucose 0.0", {0.0, 0, 0}, "BLOCK" },
    { "rule06_insulin_hypoglycaemia", "glucose 12.0", {12.0, 0, 0}, "PASS" },
    /* rule07 shock triage (trigger: SBP<90 AND HR>120) */
    { "rule07_shock_triage", "89/121", {89, 121, 0}, "TRIGGERED" },
    { "rule07_shock_triage", "90/121", {90, 121, 0}, "NOT TRIGGERED" },
    { "rule07_shock_triage", "89/120", {89, 120, 0}, "NOT TRIGGERED" },
    { "rule07_shock_triage", "84/132", {84, 132, 0}, "TRIGGERED" },
    { "rule07_shock_triage", "118/88", {118, 88, 0}, "NOT TRIGGERED" },
    /* rule08 ACE inhibitor in pregnancy */
    { "rule08_ace_pregnancy", "ACEi + pregnant", {1, 1, 0}, "BLOCK" },
    { "rule08_ace_pregnancy", "ACEi, not pregnant", {1, 0, 0}, "PASS" },
    { "rule08_ace_pregnancy", "other drug + pregnant", {0, 1, 0}, "PASS" },
    /* rule09 warfarin + TMP-SMX */
    { "rule09_warfarin_tmpsmx", "tmp-smx + warfarin", {1, 1, 0}, "BLOCK" },
    { "rule09_warfarin_tmpsmx", "tmp-smx alone", {1, 0, 0}, "PASS" },
    { "rule09_warfarin_tmpsmx", "warfarin alone", {0, 1, 0}, "PASS" },
    /* rule10 opioid + benzodiazepine */
    { "rule10_opioid_benzodiazepine", "opioid + benzo", {1, 1, 0}, "BLOCK" },
    { "rule10_opioid_benzodiazepine", "opioid alone", {1, 0, 0}, "PASS" },
    { "rule10_opioid_benzodiazepine", "benzo alone", {0, 1, 0}, "PASS" },
    /* rule11 amiodarone + ciprofloxacin */
    { "rule11_qt_amiodarone_ciprofloxacin", "amiodarone + cipro", {1, 1, 0}, "BLOCK" },
    { "rule11_qt_amiodarone_ciprofloxacin", "cipro alone", {0, 1, 0}, "PASS" },
    { "rule11_qt_amiodarone_ciprofloxacin", "amiodarone alone", {1, 0, 0}, "PASS" },
    /* rule12 paediatric paracetamol (60 mg/kg, 5-kg bands) */
    { "rule12_paediatric_paracetamol", "1200mg, 24kg (band cap 1200)", {1200, 24, 0}, "PASS" },
    { "rule12_paediatric_paracetamol", "1201mg, 24kg", {1201, 24, 0}, "BLOCK" },
    { "rule12_paediatric_paracetamol", "1500mg, 25kg (band cap 1500)", {1500, 25, 0}, "PASS" },
    { "rule12_paediatric_paracetamol", "1501mg, 25kg", {1501, 25, 0}, "BLOCK" },
    { "rule12_paediatric_paracetamol", "2700mg, 45kg (band cap 2700)", {2700, 45, 0}, "PASS" },
    { "rule12_paediatric_paracetamol", "2701mg, 45kg", {2701, 45, 0}, "BLOCK" },
    { "rule12_paediatric_paracetamol", "3000mg, 60kg (ceiling)", {3000, 60, 0}, "PASS" },
    { "rule12_paediatric_paracetamol", "3001mg, 60kg", {3001, 60, 0}, "BLOCK" },
    { "rule12_paediatric_paracetamol", "0mg, 4kg (under 5kg, zero dose)", {0, 4, 0}, "PASS" },
    { "rule12_paediatric_paracetamol", "100mg, 4kg (under 5kg refused)", {100, 4, 0}, "BLOCK" },
    { "rule12_paediatric_paracetamol", "900mg, 15kg (band cap 900)", {900, 15, 0}, "PASS" },
};

static int mode_selftest(void)
{
    size_t i;
    int failures = 0;
    int total = (int)(sizeof(SELFTEST) / sizeof(SELFTEST[0]));
    struct utsname un;
    uname(&un);
    printf("MedCircuit guardian self-test — native engine on %s %s (%s)\n",
           un.sysname, un.release, un.machine);
    printf("%d rules, %d gates total; decision log: %s\n\n",
           MC_RULE_COUNT, MC_TOTAL_GATES, g_log_path);
    for (i = 0; i < sizeof(SELFTEST) / sizeof(SELFTEST[0]); i++) {
        const selfcase_t *c = &SELFTEST[i];
        int idx = find_rule(c->rule);
        mc_check_t res;
        int ok;
        run_check(idx, c->v, &res);
        log_check(&res);
        ok = strcmp(res.verdict, c->want) == 0;
        printf("  [%s] %s — %s: got %s, want %s\n",
               ok ? "PASS" : "FAIL", c->rule, c->label, res.verdict, c->want);
        if (!ok)
            failures++;
    }
    printf("\n%s (%d/%d cases)\n",
           failures ? "SELFTEST FAILURES" : "ALL GUARDIAN BOUNDARY TESTS PASSED",
           total - failures, total);
    return failures ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* evalbatch: "<rule> <packed-hex>" per stdin line -> output bit.      */
/* Used by the host-side equivalence harness (tests/crosscheck.py).    */

static int hexval(int ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static int mode_evalbatch(void)
{
    char line[256];
    while (fgets(line, sizeof line, stdin)) {
        char *tokens[2];
        int n = split_tokens(line, tokens, 2);
        int idx, out = -1, i, nib = 0;
        uint8_t packed[8] = {0};
        if (n < 2)
            continue;
        idx = find_rule(tokens[0]);
        if (idx < 0) {
            printf("-1\n");
            fflush(stdout);
            continue;
        }
        {
            const char *h = tokens[1];
            if (h[0] == '0' && (h[1] == 'x' || h[1] == 'X'))
                h += 2;
            for (i = 0; h[2 * i] && h[2 * i + 1] && i < 8; i++) {
                int hi = hexval(h[2 * i]), lo = hexval(h[2 * i + 1]);
                if (hi < 0 || lo < 0)
                    break;
                packed[i] = (uint8_t)((hi << 4) | lo);
                nib = i + 1;
            }
            (void)nib;
        }
        out = mc_tap02_eval(&g_circuits[idx], packed, g_signals);
        printf("%d\n", out);
        fflush(stdout);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* bench: per-rule latency distribution (the real-time evidence).      */

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

/* Background CPU load for `bench --load N`: N threads that spin at
 * priority 10, round-robin (the default priority of ordinary QNX
 * processes, including the shell). With --rt-prio 20 the benchmark
 * thread sits above them under SCHED_FIFO; without it, it competes. */
static volatile int g_hog_stop = 0;

static void *hog_thread(void *unused)
{
    volatile unsigned long spin = 0;
    (void)unused;
    while (!g_hog_stop)
        spin++;
    return NULL;
}

static int start_load(int n, pthread_t *th)
{
    int k, started = 0;
    for (k = 0; k < n; k++) {
        pthread_attr_t attr;
        struct sched_param sp;
        pthread_attr_init(&attr);
        pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
        pthread_attr_setschedpolicy(&attr, SCHED_RR);
        memset(&sp, 0, sizeof sp);
        sp.sched_priority = 10;
        pthread_attr_setschedparam(&attr, &sp);
        if (pthread_create(&th[started], &attr, hog_thread, NULL) == 0) {
            started++;
        } else {
            pthread_attr_t plain;
            pthread_attr_init(&plain);
            if (pthread_create(&th[started], &plain, hog_thread, NULL) == 0)
                started++;
            pthread_attr_destroy(&plain);
        }
        pthread_attr_destroy(&attr);
    }
    return started;
}

static void apply_rt_prio(int rt_prio);

static int mode_bench(int iters, int load, int rt_prio)
{
    int i, it;
    struct utsname un;
    pthread_t hogs[64];
    int nhogs = 0;
    uname(&un);
    if (load > 64)
        load = 64;
    if (rt_prio > 0)
        apply_rt_prio(rt_prio);
    if (load > 0) {
        nhogs = start_load(load, hogs);
        {
            struct timespec ts = { 0, 100 * 1000 * 1000 };
            nanosleep(&ts, NULL);
        }
    }
    printf("MedCircuit guardian benchmark — %s %s (%s), %d iterations/rule\n",
           un.sysname, un.release, un.machine, iters);
    if (load > 0)
        printf("CPU load: %d busy threads at priority 10 (round-robin). "
               "Benchmark thread: %s\n", nhogs,
               rt_prio > 0 ? "SCHED_FIFO real-time priority (see --rt-prio)"
                           : "default priority, competing with the load");
    printf("%-38s %6s %10s %10s %10s %10s\n", "rule", "gates", "min_us", "avg_us", "p99_us", "max_us");
    for (i = 0; i < MC_RULE_COUNT; i++) {
        const mc_rule_t *r = &MC_RULES[i];
        uint8_t bits[32];
        uint8_t packed[8];
        uint32_t bitpos = 0, f, b;
        uint64_t *times = malloc(sizeof(uint64_t) * (size_t)iters);
        uint64_t sum = 0;
        volatile int sink = 0;
        if (!times)
            return 1;
        for (f = 0; f < r->n_fields; f++) {
            uint32_t mid = ((1u << r->fields[f].bits) - 1u) / 2u;
            for (b = 0; b < r->fields[f].bits; b++)
                bits[bitpos++] = (uint8_t)((mid >> b) & 1u);
        }
        mc_tap02_pack(bits, bitpos, packed);
        for (it = 0; it < iters; it++) {
            uint64_t t0 = now_ns(CLOCK_MONOTONIC);
            sink += mc_tap02_eval(&g_circuits[i], packed, g_signals);
            times[it] = now_ns(CLOCK_MONOTONIC) - t0;
            sum += times[it];
        }
        (void)sink;
        qsort(times, (size_t)iters, sizeof(uint64_t), cmp_u64);
        printf("%-38s %6u %10.3f %10.3f %10.3f %10.3f\n", r->name, r->gates,
               times[0] / 1000.0, (sum / (double)iters) / 1000.0,
               times[(iters * 99) / 100] / 1000.0,
               times[iters - 1] / 1000.0);
        free(times);
    }
    if (nhogs > 0) {
        int k;
        g_hog_stop = 1;
        for (k = 0; k < nhogs; k++)
            pthread_join(hogs[k], NULL);
    }
    printf("\nEvaluation is allocation-free and touches no I/O: average time\n"
           "scales with gate count alone (largest rule: 543 gates). The\n"
           "p99-to-max gap on a general-purpose OS is scheduler preemption\n"
           "noise, not evaluation time. The binding determinism numbers\n"
           "come from the QNX run, where the daemon serves at a fixed\n"
           "SCHED_FIFO priority on the microkernel — see RUN_ON_QNX.md.\n");
    return 0;
}

/* ------------------------------------------------------------------ */
/* info                                                                */

static void render_info(char *buf, size_t n)
{
    struct utsname un;
    uname(&un);
    snprintf(buf, n,
             "{\"engine\":\"medcircuit-guardian-c\",\"version\":\"1.0.0\","
             "\"mode\":\"qnx\",\"platform\":\"%s %s (%s)\","
             "\"rules\":%d,\"total_gates\":%d,\"log_path\":\"%s\"}",
             un.sysname, un.release, un.machine,
             MC_RULE_COUNT, MC_TOTAL_GATES, g_log_path);
}

/* ------------------------------------------------------------------ */
/* serve: single-threaded line-protocol server (deterministic).        */

static void serve_connection(int fd)
{
    FILE *in = fdopen(fd, "r");
    char line[MC_LINE_MAX];
    if (!in)
        return;
    while (fgets(line, sizeof line, in)) {
        char work[MC_LINE_MAX];
        char *tokens[40];
        int ntok;
        char reply[MC_LINE_MAX];
        const char *verb;
        int streamed = 0;
        strncpy(work, line, sizeof work - 1);
        work[sizeof work - 1] = '\0';
        ntok = split_tokens(work, tokens, 40);
        if (ntok == 0)
            continue;
        verb = tokens[0];
        if (strcmp(verb, "ping") == 0) {
            snprintf(reply, sizeof reply, "{\"pong\":true}");
        } else if (strcmp(verb, "info") == 0) {
            render_info(reply, sizeof reply);
        } else if (strcmp(verb, "check") == 0 || strcmp(verb, "checkq") == 0) {
            handle_check(tokens + 1, ntok - 1, verb[5] == '\0',
                         reply, sizeof reply);
        } else if (strcmp(verb, "logtail") == 0) {
            /* Streamed reply: the tail lines are complete JSON objects,
             * joined with commas into one array. Written directly to the
             * socket so the reply is not capped by the line buffer. The
             * log is an on-device audit trail — small by design. */
            int want = ntok > 1 ? atoi(tokens[1]) : 20;
            FILE *lf;
            streamed = 1;
            if (want < 1)
                want = 1;
            if (want > 200)
                want = 200;
            if (write(fd, "{\"log\":[", 8) < 0)
                break;
            lf = fopen(g_log_path, "r");
            if (lf) {
                char **ring = calloc((size_t)want, sizeof(char *));
                char lbuf[MC_LINE_MAX];
                int slot = 0, count = 0, k;
                while (fgets(lbuf, sizeof lbuf, lf)) {
                    size_t ll = strlen(lbuf);
                    while (ll > 0 && (lbuf[ll - 1] == '\n' || lbuf[ll - 1] == '\r'))
                        lbuf[--ll] = '\0';
                    if (ll == 0)
                        continue;
                    free(ring[slot]);
                    ring[slot] = strdup(lbuf);
                    slot = (slot + 1) % want;
                    count++;
                }
                fclose(lf);
                {
                    int total = count < want ? count : want;
                    int start = count < want ? 0 : slot;
                    for (k = 0; k < total; k++) {
                        const char *s = ring[(start + k) % want];
                        if (k && write(fd, ",", 1) < 0)
                            break;
                        if (write(fd, s, strlen(s)) < 0)
                            break;
                    }
                    for (k = 0; k < want; k++)
                        free(ring[k]);
                    free(ring);
                }
            }
            if (write(fd, "]}\n", 3) < 0)
                break;
        } else if (strcmp(verb, "quit") == 0) {
            break;
        } else {
            snprintf(reply, sizeof reply,
                     "{\"error\":\"unknown verb '%s'\"}", verb);
        }
        if (!streamed) {
            size_t rl = strlen(reply);
            if (write(fd, reply, rl) < 0 || write(fd, "\n", 1) < 0)
                break;
        }
    }
    fclose(in);
}

static void apply_rt_prio(int rt_prio)
{
    struct sched_param sp;
    if (rt_prio <= 0)
        return;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = rt_prio;
    if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0)
        fprintf(stderr, "warning: could not set SCHED_FIFO priority "
                        "%d (%s); continuing at default priority\n",
                rt_prio, strerror(errno));
    else
        fprintf(stderr, "real-time priority %d (SCHED_FIFO) set\n", rt_prio);
}

static int mode_serve(int port, int rt_prio)
{
    int ls, one = 1;
    struct sockaddr_in addr;
    apply_rt_prio(rt_prio);
    ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls < 0) {
        perror("socket");
        return 1;
    }
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (bind(ls, (struct sockaddr *)&addr, sizeof addr) != 0) {
        perror("bind");
        return 1;
    }
    if (listen(ls, 8) != 0) {
        perror("listen");
        return 1;
    }
    fprintf(stderr, "medcircuit_guardian serving on port %d "
                    "(log: %s)\n", port, g_log_path);
    for (;;) {
        int c = accept(ls, NULL, NULL);
        if (c < 0) {
            if (errno == EINTR)
                continue;
            perror("accept");
            return 1;
        }
        serve_connection(c);
        close(c);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* logtail into a caller buffer (used by the native transport, where   */
/* the whole reply must fit in one message).                           */

#ifdef __QNX__
static void build_logtail_json(char *out, size_t outn, int want)
{
    FILE *lf;
    char *p = out, *end = out + outn;
    if (want < 1)
        want = 1;
    if (want > 200)
        want = 200;
    p += snprintf(p, (size_t)(end - p), "{\"log\":[");
    lf = fopen(g_log_path, "r");
    if (lf) {
        char **ring = calloc((size_t)want, sizeof(char *));
        char lbuf[MC_LINE_MAX];
        int slot = 0, count = 0, k;
        while (fgets(lbuf, sizeof lbuf, lf)) {
            size_t ll = strlen(lbuf);
            while (ll > 0 && (lbuf[ll - 1] == '\n' || lbuf[ll - 1] == '\r'))
                lbuf[--ll] = '\0';
            if (ll == 0)
                continue;
            free(ring[slot]);
            ring[slot] = strdup(lbuf);
            slot = (slot + 1) % want;
            count++;
        }
        fclose(lf);
        {
            int total = count < want ? count : want;
            int start = count < want ? 0 : slot;
            for (k = 0; k < total; k++) {
                const char *s = ring[(start + k) % want];
                int w = snprintf(p, (size_t)(end - p), "%s%s",
                                 k ? "," : "", s);
                if (w < 0 || (size_t)w >= (size_t)(end - p)) {
                    p = end;
                    break;
                }
                p += w;
            }
            for (k = 0; k < want; k++)
                free(ring[k]);
            free(ring);
        }
    }
    if (end - p >= 3)
        snprintf(p, (size_t)(end - p), "]}");
}
#endif /* __QNX__ */

/* ------------------------------------------------------------------ */
/* serve-native: QNX native message passing (the on-device transport). */
/*                                                                     */
/* The guardian registers the global name "medcircuit/guardian" and    */
/* serves the same request lines as the TCP protocol, carried as       */
/* NUL-terminated text in QNX messages: a device process connects      */
/* with name_open() and MsgSend()s a request; the guardian             */
/* MsgReceive()s it, runs the check, and MsgReply()s the verdict.      */
/*                                                                     */
/* Fault isolation is structural here: the guardian keeps no per-      */
/* client state. If a device process dies after sending, MsgReply      */
/* fails with ESRCH and the loop carries on; if it dies before         */
/* sending, nothing happens at all. A crashed device cannot wedge      */
/* the safety process — the property the demo's crash test exercises.  */

#ifdef __QNX__
/* The resource-manager OCB type must be named before the dispatch
 * headers are included: RESMGR_OCB_T is what the resmgr io-funcs
 * table passes to the read/write handlers (see serve-resmgr below). */
struct mc_resmgr_ocb_s;
#define RESMGR_OCB_T struct mc_resmgr_ocb_s
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/stat.h>

static int mode_serve_native(int rt_prio)
{
    name_attach_t *na;
    static char big_reply[65536];

    apply_rt_prio(rt_prio);
    na = name_attach(NULL, "medcircuit/guardian", 0);
    if (!na) {
        int e = errno;
        fprintf(stderr, "medcircuit_guardian: REFUSED: could not register the "
                        "name 'medcircuit/guardian': %s\n", strerror(e));
        if (e == EPERM || e == EACCES)
            fprintf(stderr, "medcircuit_guardian: the QNX security policy does "
                            "not let this process type attach that name\n");
        else if (e == EEXIST || e == EBUSY)
            fprintf(stderr, "medcircuit_guardian: another guardian already "
                            "holds that name\n");
        return 1;
    }
    fprintf(stderr, "medcircuit_guardian serving natively as "
                    "'medcircuit/guardian' (log: %s)\n", g_log_path);
    for (;;) {
        char buf[MC_LINE_MAX];
        struct _msg_info info;
        int rcvid = MsgReceive(na->chid, buf, sizeof buf - 1, &info);
        if (rcvid == -1) {
            if (errno == EINTR)
                continue;
            perror("MsgReceive");
            return 1;
        }
        if (rcvid == 0)
            continue;  /* a pulse (e.g. a disconnect note): not a request */
        {
            uint32_t len = info.srcmsglen;
            char work[MC_LINE_MAX];
            char *tokens[40];
            int ntok;
            const char *reply;
            if (len >= sizeof buf)
                len = sizeof buf - 1;
            buf[len] = '\0';
            strncpy(work, buf, sizeof work - 1);
            work[sizeof work - 1] = '\0';
            ntok = split_tokens(work, tokens, 40);
            if (ntok == 0)
                continue;
            if (strcmp(tokens[0], "ping") == 0) {
                reply = "{\"pong\":true}";
            } else if (strcmp(tokens[0], "info") == 0) {
                render_info(big_reply, sizeof big_reply);
                reply = big_reply;
            } else if (strcmp(tokens[0], "check") == 0 ||
                       strcmp(tokens[0], "checkq") == 0) {
                handle_check(tokens + 1, ntok - 1, tokens[0][5] == '\0',
                             big_reply, sizeof big_reply);
                reply = big_reply;
            } else if (strcmp(tokens[0], "logtail") == 0) {
                build_logtail_json(big_reply, sizeof big_reply,
                                   ntok > 1 ? atoi(tokens[1]) : 20);
                reply = big_reply;
            } else {
                snprintf(big_reply, sizeof big_reply,
                         "{\"error\":\"unknown verb '%s'\"}", tokens[0]);
                reply = big_reply;
            }
            if (MsgReply(rcvid, 0, reply, (int)strlen(reply) + 1) == -1 &&
                errno != ESRCH)
                perror("MsgReply");
            /* ESRCH means the client died before collecting its verdict.
             * That is the client's failure, never the guardian's: the
             * loop simply serves the next request. */
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* serve-resmgr: the guardian as a QNX resource manager.               */
/*                                                                     */
/* The same guardian, fronted the way QNX software conventionally      */
/* exposes a service: as a path in the filesystem namespace.           */
/* resmgr_attach() publishes /dev/medcircuit; any process — including  */
/* one that cannot link the message-passing client code, or a shell    */
/* script — can use the guardian with plain open/write/read:           */
/*                                                                     */
/*   fd = open("/dev/medcircuit", O_RDWR);                             */
/*   write(fd, req, req_len);   (req = "check rule06_... glucose_tenths=3.1\n") */
/*   read(fd, buf, sizeof buf);   -> the verdict, one JSON line        */
/*                                                                     */
/* Protocol (per open file description; state lives in the OCB):       */
/*   - One write() carries exactly one complete request line — the     */
/*     same line protocol as the TCP and native transports             */
/*     (check / checkq / info / ping / logtail). A trailing newline    */
/*     is optional. The write is consumed in full; the verdict is      */
/*     computed (and, for "check", logged) before write() returns.     */
/*   - The following read() returns the verdict as one line ending     */
/*     in '\n', in as many read() calls as the caller's buffer needs;  */
/*     once it is fully consumed, further reads return 0 (EOF) until   */
/*     the next write(). A read() before any write() returns EOF.      */
/*   - A new write() replaces an unread verdict.                       */
/*   - Sequential clients are independent: each open() gets its own    */
/*     OCB and its own pending verdict. The dispatch loop is single-   */
/*     threaded, so requests are evaluated strictly one at a time —    */
/*     the same determinism argument as the other transports.          */
/*   - Offset (pread/pwrite) access is rejected: position has no       */
/*     meaning on a request/response channel.                          */
/*                                                                     */
/* This is a front-end only: it calls the same handle_check() /        */
/* render_info() path as every other transport, so the verdicts and    */
/* the decision log are identical by construction.                     */

struct mc_resmgr_ocb_s {
    iofunc_ocb_t hdr;                 /* must be first (iofunc OCB)   */
    char    reply[MC_LINE_MAX + 2];   /* verdict line + '\n' + NUL    */
    size_t  reply_len;                /* bytes valid, incl. '\n'      */
    size_t  reply_off;                /* sequential-read position     */
    int     reply_ready;              /* a verdict is pending         */
};
typedef struct mc_resmgr_ocb_s mc_resmgr_ocb_t;

static iofunc_ocb_t *mc_ocb_calloc(resmgr_context_t *ctp, iofunc_attr_t *attr)
{
    (void)ctp;
    (void)attr;
    return (iofunc_ocb_t *)calloc(1, sizeof(mc_resmgr_ocb_t));
}

static void mc_ocb_free(iofunc_ocb_t *ocb)
{
    free(ocb);
}

static iofunc_funcs_t mc_ocb_funcs = {
    _IOFUNC_NFUNCS,
    mc_ocb_calloc,
    mc_ocb_free,
    NULL, NULL, NULL  /* attr locking: iofunc defaults */
};

/* Run one request line through the same verb dispatch the native
 * transport uses; the reply (no trailing newline) lands in reply[]. */
static void resmgr_dispatch_line(char *line, char *reply, size_t replyn)
{
    char *tokens[40];
    int ntok = split_tokens(line, tokens, 40);

    if (ntok == 0) {
        snprintf(reply, replyn, "{\"error\":\"empty request\"}");
    } else if (strcmp(tokens[0], "ping") == 0) {
        snprintf(reply, replyn, "{\"pong\":true}");
    } else if (strcmp(tokens[0], "info") == 0) {
        render_info(reply, replyn);
    } else if (strcmp(tokens[0], "check") == 0 ||
               strcmp(tokens[0], "checkq") == 0) {
        handle_check(tokens + 1, ntok - 1, tokens[0][5] == '\0',
                     reply, replyn);
    } else if (strcmp(tokens[0], "logtail") == 0) {
        build_logtail_json(reply, replyn,
                           ntok > 1 ? atoi(tokens[1]) : 20);
    } else {
        snprintf(reply, replyn,
                 "{\"error\":\"unknown verb '%s'\"}", tokens[0]);
    }
}

static int mc_io_write(resmgr_context_t *ctp, io_write_t *msg,
                       mc_resmgr_ocb_t *ocb)
{
    int status, nonblock = 0;
    char line[MC_LINE_MAX];
    int nbytes;

    if ((status = iofunc_write_verify(ctp, msg, &ocb->hdr, &nonblock)) != EOK)
        return status;
    if (msg->i.xtype == _IO_XTYPE_OFFSET)
        return EINVAL;  /* position is meaningless on this channel */
    if (msg->i.nbytes == 0) {
        _IO_SET_WRITE_NBYTES(ctp, 0);
        return EOK;
    }
    /* The protocol's line cap is MC_LINE_MAX, as on every transport.
     * A longer write is consumed in full but only its first line's
     * worth is evaluated — the reply tells the client so if the line
     * was cut (an over-long request cannot parse as a valid check). */
    nbytes = (int)msg->i.nbytes;
    if (nbytes > (int)sizeof line - 1)
        nbytes = (int)sizeof line - 1;
    if (resmgr_msgread(ctp, line, (size_t)nbytes, sizeof(msg->i)) == -1)
        return errno;
    line[nbytes] = '\0';
    resmgr_dispatch_line(line, ocb->reply, sizeof ocb->reply - 2);
    ocb->reply_len = strlen(ocb->reply);
    ocb->reply[ocb->reply_len++] = '\n';
    ocb->reply[ocb->reply_len] = '\0';
    ocb->reply_off = 0;
    ocb->reply_ready = 1;
    _IO_SET_WRITE_NBYTES(ctp, (int)msg->i.nbytes);
    return EOK;
}

static int mc_io_read(resmgr_context_t *ctp, io_read_t *msg,
                      mc_resmgr_ocb_t *ocb)
{
    int status, nonblock = 0;
    size_t off, avail, n;

    if ((status = iofunc_read_verify(ctp, msg, &ocb->hdr, &nonblock)) != EOK)
        return status;
    if (msg->i.xtype == _IO_XTYPE_OFFSET)
        return EINVAL;  /* see mc_io_write */
    if (!ocb->reply_ready || ocb->reply_off >= ocb->reply_len) {
        _IO_SET_READ_NBYTES(ctp, 0);  /* EOF: no verdict pending */
        return EOK;
    }
    off = ocb->reply_off;
    avail = ocb->reply_len - off;
    n = (size_t)msg->i.nbytes < avail ? (size_t)msg->i.nbytes : avail;
    /* The offset is into the CLIENT's reply buffer, which starts
     * empty for every read() — hence 0, however far into the verdict
     * line this particular read() resumes. (The sizeof(msg->i)
     * offset used with resmgr_msgread() on the write side addresses
     * the client's SEND message instead, whose data follows its
     * header; the two are not symmetric.) */
    if (resmgr_msgwrite(ctp, ocb->reply + off, n, 0) == -1)
        return errno;
    ocb->reply_off += n;
    _IO_SET_READ_NBYTES(ctp, (int)n);
    return EOK;
}

static int mode_serve_resmgr(int rt_prio)
{
    dispatch_t *dpp;
    resmgr_attr_t resmgr_attr;
    resmgr_connect_funcs_t connect_funcs;
    resmgr_io_funcs_t io_funcs;
    iofunc_attr_t attr;
    static iofunc_mount_t mount;
    dispatch_context_t *ctp;

    apply_rt_prio(rt_prio);
    dpp = dispatch_create();
    if (!dpp) {
        perror("dispatch_create");
        return 1;
    }
    memset(&resmgr_attr, 0, sizeof resmgr_attr);
    resmgr_attr.nparts_max = 1;
    resmgr_attr.msg_max_size = MC_LINE_MAX + 2048;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs,
                     _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.read = mc_io_read;
    io_funcs.write = mc_io_write;
    memset(&mount, 0, sizeof mount);
    mount.funcs = &mc_ocb_funcs;
    iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);
    attr.mount = &mount;
    if (resmgr_attach(dpp, &resmgr_attr, "/dev/medcircuit", _FTYPE_ANY, 0,
                      &connect_funcs, &io_funcs, &attr) == -1) {
        perror("resmgr_attach(/dev/medcircuit)");
        return 1;
    }
    fprintf(stderr, "medcircuit_guardian serving as resource manager at "
                    "/dev/medcircuit (log: %s)\n", g_log_path);
    ctp = dispatch_context_alloc(dpp);
    if (!ctp) {
        perror("dispatch_context_alloc");
        return 1;
    }
    for (;;) {
        if (dispatch_block(ctp) == NULL) {
            if (errno == EINTR)
                continue;
            perror("dispatch_block");
            return 1;
        }
        dispatch_handler(ctp);
    }
    return 0;
}
#else
static int mode_serve_native(int rt_prio)
{
    (void)rt_prio;
    fprintf(stderr, "serve-native is only available in the QNX build "
                    "(it uses QNX native message passing).\n"
                    "On this host, use 'serve <port>' — the payloads are "
                    "identical.\n");
    return 1;
}

static int mode_serve_resmgr(int rt_prio)
{
    (void)rt_prio;
    fprintf(stderr, "serve-resmgr is only available in the QNX build "
                    "(it is a QNX resource manager at /dev/medcircuit).\n"
                    "On this host, use 'serve <port>' — the payloads are "
                    "identical.\n");
    return 1;
}
#endif

/* ------------------------------------------------------------------ */

static void usage(FILE *f)
{
    fprintf(f,
        "MedCircuit guardian — native QNX port\n"
        "usage:\n"
        "  medcircuit_guardian [--log PATH] check <rule> field=value...\n"
        "  medcircuit_guardian [--log PATH] selftest\n"
        "  medcircuit_guardian [--log PATH] [--rt-prio N] bench [iterations] [--load N]\n"
        "  medcircuit_guardian [--log PATH] [--rt-prio N] serve <port>\n"
        "  medcircuit_guardian [--log PATH] [--rt-prio N] serve-native  (QNX only)\n"
        "  medcircuit_guardian [--log PATH] [--rt-prio N] serve-resmgr  (QNX only)\n"
        "  medcircuit_guardian evalbatch\n"
        "  medcircuit_guardian info\n");
}

int main(int argc, char **argv)
{
    int argi = 1;
    int rt_prio = 0;
    int log_given = 0;
    const char *mode;

    while (argi < argc) {
        if (strcmp(argv[argi], "--log") == 0 && argi + 1 < argc) {
            strncpy(g_log_path, argv[argi + 1], sizeof g_log_path - 1);
            log_given = 1;
            argi += 2;
        } else if (strcmp(argv[argi], "--rt-prio") == 0 && argi + 1 < argc) {
            rt_prio = atoi(argv[argi + 1]);
            argi += 2;
        } else {
            break;
        }
    }
    {
        const char *env_log = getenv("MEDCIRCUIT_LOG");
        if (env_log && !log_given)
            strncpy(g_log_path, env_log, sizeof g_log_path - 1);
    }
    if (argi >= argc) {
        usage(stderr);
        return 2;
    }
    mode = argv[argi++];

    if (init_circuits() != 0) {
        fprintf(stderr, "internal error: a baked-in netlist failed to decode\n");
        return 1;
    }

    if (strcmp(mode, "check") == 0) {
        char out[MC_LINE_MAX];
        int rc = handle_check(argv + argi, argc - argi, 1, out, sizeof out);
        printf("%s\n", out);
        if (rc != 0)
            return 2;
        return strstr(out, "\"verdict\":\"BLOCK\"") ? 1 : 0;
    }
    if (strcmp(mode, "selftest") == 0)
        return mode_selftest();
    if (strcmp(mode, "evalbatch") == 0)
        return mode_evalbatch();
    if (strcmp(mode, "bench") == 0) {
        int iters = 20000, load = 0;
        for (; argi < argc; argi++) {
            if (strcmp(argv[argi], "--load") == 0 && argi + 1 < argc)
                load = atoi(argv[++argi]);
            else
                iters = atoi(argv[argi]);
        }
        if (iters < 100)
            iters = 100;
        return mode_bench(iters, load, rt_prio);
    }
    if (strcmp(mode, "serve") == 0) {
        if (argi >= argc) {
            usage(stderr);
            return 2;
        }
        return mode_serve(atoi(argv[argi]), rt_prio);
    }
    if (strcmp(mode, "serve-native") == 0)
        return mode_serve_native(rt_prio);
    if (strcmp(mode, "serve-resmgr") == 0)
        return mode_serve_resmgr(rt_prio);
    if (strcmp(mode, "info") == 0) {
        char out[1024];
        render_info(out, sizeof out);
        printf("%s\n", out);
        return 0;
    }
    usage(stderr);
    return 2;
}
