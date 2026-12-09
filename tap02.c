/* tap02.c — see tap02.h for the format and semantics. */
#include "tap02.h"

static uint32_t rd_u24(const uint8_t *p)
{
    return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | (uint32_t)p[2];
}

int mc_tap02_decode(const uint8_t *data, uint32_t len, uint8_t n_in,
                    uint8_t n_out, mc_element_t *elements,
                    uint32_t max_elements, mc_circuit_t *out)
{
    uint32_t p = 0, count = 0, gates = 0;
    uint32_t next_signal = 2u + n_in;

    while (p < len) {
        uint8_t op = data[p++];
        if (count >= max_elements)
            return -1;
        if (op == MC_TAP02_NAND) {
            uint32_t a, b;
            if (p + 6 > len)
                return -1;
            a = rd_u24(data + p);
            b = rd_u24(data + p + 3);
            p += 6;
            /* A NAND may only reference signals that already exist
             * (index < its own first output), as in tap02.load(). */
            if (a >= next_signal || b >= next_signal)
                return -1;
            elements[count].op = op;
            elements[count].in0 = a;
            elements[count].in1 = b;
            count++;
            gates++;
            next_signal += 1;
        } else if (op == MC_TAP02_LATCH) {
            /* Stateful circuits are out of scope: tap02.evaluate()
             * refuses them, and so do we. */
            return -1;
        } else {
            /* REF (0x02) and unknown opcodes are rejected, matching the
             * reference implementation's supported subset. */
            return -1;
        }
    }
    if (next_signal - 2u - n_in < n_out)
        return -1;  /* too few signals for the declared outputs */
    out->n_in = n_in;
    out->n_out = n_out;
    out->n_elements = count;
    out->n_signals = next_signal;
    out->n_gates = gates;
    out->elements = elements;
    return 0;
}

int mc_tap02_eval(const mc_circuit_t *c, const uint8_t *packed_inputs,
                  uint8_t *signals)
{
    uint32_t i;
    uint32_t n_packed_bytes = ((uint32_t)c->n_in + 7u) / 8u;

    signals[0] = 0;
    signals[1] = 1;
    for (i = 0; i < c->n_in; i++) {
        uint32_t byte = i >> 3;
        int bit = 0;
        if (byte < n_packed_bytes)
            bit = (packed_inputs[byte] >> (i & 7)) & 1;
        signals[2 + i] = (uint8_t)bit;
    }
    for (i = 0; i < c->n_elements; i++) {
        const mc_element_t *e = &c->elements[i];
        /* Only NAND can be present: decode rejects everything else. */
        signals[2u + c->n_in + i] =
            (uint8_t)(1 - (signals[e->in0] & signals[e->in1]));
    }
    return signals[c->n_signals - c->n_out];
}

void mc_tap02_pack(const uint8_t *bits, uint32_t n_bits, uint8_t *out)
{
    uint32_t i;
    uint32_t n_bytes = (n_bits + 7u) / 8u;
    for (i = 0; i < n_bytes; i++)
        out[i] = 0;
    for (i = 0; i < n_bits; i++) {
        if (bits[i])
            out[i >> 3] |= (uint8_t)(1u << (i & 7));
    }
}
