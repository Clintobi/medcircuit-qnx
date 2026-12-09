/* tap02.h — TAP-02 netlist evaluator in portable C99.
 *
 * A line-for-line port of the semantics in compiler/tap02.py (the repo's
 * reference implementation of the TapeOut TAP-02 "Circuit Netlist Format
 * and Evaluation Semantics"):
 *
 *   signals 0 = constant 0, 1 = constant 1, 2..2+n_in-1 = circuit inputs
 *   (multi-bit values LSB-first), then element outputs in element order;
 *   the circuit outputs are the LAST n_out signals.
 *
 *   element records (byte packed, integers big-endian):
 *     NAND  0x00, two 3-byte signal indices            (7 bytes)
 *     LATCH 0x01, one 3-byte signal index              (4 bytes)
 *     REF   0x02, ...                                  (rejected, as in
 *                                                       the reference)
 *
 * MedCircuit's compiler emits NAND only; LATCH-bearing (stateful)
 * netlists are rejected at load, exactly as tap02.evaluate() refuses
 * them. No dynamic allocation happens inside evaluation: the caller
 * supplies the signal buffer, so worst-case execution time is a pure
 * function of the gate count — the property a real-time target needs.
 */
#ifndef MEDCIRCUIT_TAP02_H
#define MEDCIRCUIT_TAP02_H

#include <stdint.h>
#include <stddef.h>

#define MC_TAP02_NAND  0x00
#define MC_TAP02_LATCH 0x01
#define MC_TAP02_REF   0x02

/* One decoded element. For NAND, in0/in1 are the operand signal indices. */
typedef struct {
    uint8_t  op;
    uint32_t in0;
    uint32_t in1;
} mc_element_t;

/* A decoded circuit. elements[] and the signal buffer are caller-owned. */
typedef struct {
    uint8_t  n_in;
    uint8_t  n_out;
    uint32_t n_elements;
    uint32_t n_signals;   /* 2 + n_in + sum(element outputs) */
    uint32_t n_gates;     /* NAND count */
    const mc_element_t *elements;
} mc_circuit_t;

/* Rule metadata shared with the generated rules table (rules_data.h). */
typedef struct {
    const char *name;
    uint8_t     bits;
    int32_t     scale;
} mc_field_t;

typedef struct {
    const char   *name;
    const char   *title;
    int           is_trigger;   /* 0: output 1 = PASS; 1: output 1 = TRIGGERED */
    const uint8_t *netlist;
    uint32_t      netlist_len;
    uint8_t       n_in;
    uint8_t       n_out;
    uint16_t      gates;
    const mc_field_t *fields;
    uint8_t       n_fields;
} mc_rule_t;

/* Decode a netlist into caller-provided element storage.
 * Returns 0 on success, -1 on an ill-formed netlist (truncated record,
 * unknown opcode, REF element, forward reference, or a LATCH — stateful
 * circuits are out of scope for this evaluator, as in the reference).
 * max_elements caps the storage; decoding stops with -1 if exceeded. */
int mc_tap02_decode(const uint8_t *data, uint32_t len, uint8_t n_in,
                    uint8_t n_out, mc_element_t *elements,
                    uint32_t max_elements, mc_circuit_t *out);

/* Evaluate a decoded circuit on packed input bytes (LSB-first packing,
 * exactly as tap02.pack produces; missing bytes read as 0, extra bytes
 * ignored — the deployed evaluator's convention). signals is a scratch
 * buffer of at least circuit->n_signals bytes. Returns the first output
 * bit (all MedCircuit rules have n_out == 1). */
int mc_tap02_eval(const mc_circuit_t *c, const uint8_t *packed_inputs,
                  uint8_t *signals);

/* Pack a bit array LSB-first into bytes (tap02.pack). */
void mc_tap02_pack(const uint8_t *bits, uint32_t n_bits, uint8_t *out);

#endif /* MEDCIRCUIT_TAP02_H */
