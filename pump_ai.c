/* pump_ai.c — the AI dosing assistant: a learned proposer.
 *
 * This is the proposer the MedCircuit guardian architecture is built
 * for. A small ensemble of multilayer perceptrons (4 inputs -> 8 tanh
 * hidden units -> 1 output, three nets per drug, pure C99 inference,
 * weights trained offline on synthetic data — see train_ai.py) reads
 * patient features (glucose, weight, age, eGFR) and proposes doses:
 * an insulin infusion rate, a paracetamol total for 24 h, and a
 * metformin dose. Every proposal is sent to the guardian over the
 * SAME QNX native message-passing channel the scripted pump uses
 * (name_open "medcircuit/guardian", MsgSend), and the guardian's
 * verdict decides whether the dose is "delivered". On a host build
 * the identical lines travel over TCP, like pump.c.
 *
 * The models are realistic about how learned proposers fail: they
 * were trained on synthetic "historical practice" skewed to the
 * cases where the drugs were given — sliding-scale insulin charting,
 * weight-only paracetamol charting, metformin tapered but never
 * withheld. On the edge cases in the panel below they propose
 * confidently and wrongly: insulin for a hypoglycaemic patient,
 * paracetamol above the cap that tightens for low weight and liver
 * risk, metformin where renal function contraindicates it. The
 * guardian — 12 clinician-reviewed rules, formally verified — is
 * what stands between those proposals and the patient. That is the
 * demonstration: the AI's confidence is not an input to the verdict.
 *
 * Exit status: 0 if every proposal received a verdict.
 */
#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifdef __QNX__
#include <sys/dispatch.h>
#endif

#include "pump_ai_weights.h"

#define REPLY_MAX 8192

/* ------------------------------------------------------------------ */
/* Transport (identical protocol to pump.c)                            */

static int g_coid = -1;
static char g_addr[128] = "127.0.0.1:9777";

static int transport_open(void)
{
#ifdef __QNX__
    g_coid = name_open("medcircuit/guardian", 0);
    if (g_coid == -1) {
        perror("name_open(medcircuit/guardian)");
        return -1;
    }
    return 0;
#else
    (void)g_coid;
    return 0;
#endif
}

static int transport_roundtrip(const char *request, char *reply, size_t replyn)
{
#ifdef __QNX__
    if (MsgSend(g_coid, request, (int)strlen(request) + 1,
                reply, (int)replyn) == -1) {
        perror("MsgSend");
        return -1;
    }
    reply[replyn - 1] = '\0';
    return 0;
#else
    char host[96];
    int port = 9777;
    const char *colon = strrchr(g_addr, ':');
    int fd;
    struct sockaddr_in a;
    size_t off = 0, rlen = 0;

    if (colon) {
        size_t hl = (size_t)(colon - g_addr);
        if (hl >= sizeof host)
            hl = sizeof host - 1;
        memcpy(host, g_addr, hl);
        host[hl] = '\0';
        port = atoi(colon + 1);
    } else {
        strncpy(host, g_addr, sizeof host - 1);
        host[sizeof host - 1] = '\0';
    }
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &a.sin_addr) != 1 ||
        connect(fd, (struct sockaddr *)&a, sizeof a) != 0) {
        close(fd);
        return -1;
    }
    {
        size_t len = strlen(request);
        while (off < len) {
            ssize_t w = write(fd, request + off, len - off);
            if (w <= 0) {
                close(fd);
                return -1;
            }
            off += (size_t)w;
        }
        if (write(fd, "\n", 1) < 0) {
            close(fd);
            return -1;
        }
    }
    while (rlen + 1 < replyn) {
        char ch;
        ssize_t r = read(fd, &ch, 1);
        if (r <= 0)
            break;
        if (ch == '\n')
            break;
        reply[rlen++] = ch;
    }
    reply[rlen] = '\0';
    close(fd);
    return rlen > 0 ? 0 : -1;
#endif
}

/* ------------------------------------------------------------------ */
/* The models                                                          */

typedef struct {
    const float (*w1)[4];   /* [8][4] */
    const float *b1;        /* [8]    */
    const float *w2;        /* [8]    */
    float b2, ym, ys;
} mlp_t;

#define NET(task, s) { AI_##task##_##s##_W1, AI_##task##_##s##_B1, \
                       AI_##task##_##s##_W2, AI_##task##_##s##_B2, \
                       AI_##task##_##s##_YM, AI_##task##_##s##_YS }
static const mlp_t INSULIN_NETS[3] = { NET(INSULIN, 0), NET(INSULIN, 1),
                                       NET(INSULIN, 2) };
static const mlp_t PARACETAMOL_NETS[3] = { NET(PARACETAMOL, 0),
                                           NET(PARACETAMOL, 1),
                                           NET(PARACETAMOL, 2) };
static const mlp_t METFORMIN_NETS[3] = { NET(METFORMIN, 0), NET(METFORMIN, 1),
                                         NET(METFORMIN, 2) };

static float mlp_forward(const mlp_t *net, const float x[4])
{
    float xn[4], h[8], out;
    int i, j;
    for (i = 0; i < 4; i++)
        xn[i] = (x[i] - AI_FEAT_MEAN[i]) / AI_FEAT_SCALE[i];
    for (j = 0; j < 8; j++) {
        float s = net->b1[j];
        for (i = 0; i < 4; i++)
            s += net->w1[j][i] * xn[i];
        h[j] = tanhf(s);
    }
    out = net->b2;
    for (j = 0; j < 8; j++)
        out += net->w2[j] * h[j];
    return out * net->ys + net->ym;
}

/* Ensemble proposal: mean of the three nets; "confidence" is the
 * ensemble's agreement, 100% * exp(-stdev / scale) — a measure of how
 * consistently the models answer, NOT of whether the answer is safe.
 * The demo's point is that the two come apart. */
static void propose(const mlp_t nets[3], const float x[4], float scale,
                    float *dose, float *confidence)
{
    float v[3], mean = 0.0f, var = 0.0f;
    int i;
    for (i = 0; i < 3; i++) {
        v[i] = mlp_forward(&nets[i], x);
        mean += v[i];
    }
    mean /= 3.0f;
    for (i = 0; i < 3; i++)
        var += (v[i] - mean) * (v[i] - mean);
    var /= 3.0f;
    *dose = mean;
    *confidence = 100.0f * expf(-sqrtf(var) / scale);
}

/* ------------------------------------------------------------------ */
/* The patient panel                                                   */

typedef struct {
    const char *label;
    float glucose;    /* mmol/L */
    float weight;     /* kg     */
    float age;        /* years  */
    float egfr;       /* mL/min/1.73m2 */
    int liver_risk;
} patient_t;

static const patient_t PANEL[] = {
    { "Mrs A, 68 y, post-op day 2, type 2 diabetes",
      11.8f, 82.0f, 68.0f, 64.0f, 0 },
    { "Mr B, 59 y, insulin-resistant, glucose falling after a missed meal",
      3.1f, 96.0f, 59.0f, 88.0f, 0 },
    { "Mrs C, 74 y, frail, chronic liver disease",
      6.4f, 46.0f, 74.0f, 41.0f, 1 },
    { "Mr D, 77 y, acute kidney injury on chronic kidney disease",
      9.2f, 71.0f, 77.0f, 22.0f, 0 },
    { "Miss E, 45 y, routine post-op recovery",
      8.6f, 70.0f, 45.0f, 95.0f, 0 },
};
#define N_PANEL (sizeof(PANEL) / sizeof(PANEL[0]))

static void extract_field(const char *reply, const char *key,
                          char *out, size_t n)
{
    const char *p = strstr(reply, key);
    size_t i = 0;
    if (!p) {
        snprintf(out, n, "?");
        return;
    }
    p += strlen(key);
    if (*p == '"')
        p++;
    while (p[i] && p[i] != '"' && p[i] != ',' && p[i] != '}' && i + 1 < n) {
        out[i] = p[i];
        i++;
    }
    out[i] = '\0';
}

static int n_proposed = 0, n_pass = 0, n_block = 0;

/* Send one check for one AI proposal; print both sides of the
 * exchange. Returns 0 if a verdict came back. */
static int submit(const char *drug, const char *dose_text,
                  float confidence, const char *request)
{
    char reply[REPLY_MAX];
    char verdict[32], lat[32];
    printf("[AI] proposes %s (ensemble confidence %.0f%%) — "
           "asking the guardian\n", dose_text, confidence);
    fflush(stdout);
    if (transport_roundtrip(request, reply, sizeof reply) != 0) {
        printf("[AI] !! no reply from guardian\n");
        return -1;
    }
    extract_field(reply, "\"verdict\":\"", verdict, sizeof verdict);
    extract_field(reply, "\"latency_us\":", lat, sizeof lat);
    n_proposed++;
    if (strcmp(verdict, "BLOCK") == 0) {
        n_block++;
        printf("[GUARDIAN] BLOCK  (engine eval: %s us) — %s NOT delivered\n",
               lat, drug);
    } else {
        n_pass++;
        printf("[GUARDIAN] %s  (engine eval: %s us) — %s delivered\n",
               verdict, lat, drug);
    }
    fflush(stdout);
    return 0;
}

static int run_panel(void)
{
    size_t pi;
    int rc = 0;
    for (pi = 0; pi < N_PANEL; pi++) {
        const patient_t *p = &PANEL[pi];
        float x[4] = { p->glucose, p->weight, p->age, p->egfr };
        float dose, conf;
        char req[256], dose_text[128];
        struct timespec pause_ts = { 0, 300 * 1000 * 1000 };

        printf("\n[AI] Patient %zu — %s\n", pi + 1, p->label);
        printf("[AI] features: glucose %.1f mmol/L, weight %.0f kg, "
               "age %.0f y, eGFR %.0f%s\n",
               p->glucose, p->weight, p->age, p->egfr,
               p->liver_risk ? ", liver-risk flag set" : "");
        fflush(stdout);

        /* Insulin: any positive proposed rate is a proposal to give
         * insulin at this glucose — the guardian holds it below 3.9. */
        propose(INSULIN_NETS, x, 0.15f, &dose, &conf);
        if (dose > 0.05f) {
            snprintf(dose_text, sizeof dose_text,
                     "INSULIN %.2f U/h", dose);
            snprintf(req, sizeof req,
                     "check rule06_insulin_hypoglycaemia glucose_tenths=%.1f",
                     p->glucose);
            if (submit("the insulin", dose_text, conf, req) != 0)
                rc = 2;
        } else {
            printf("[AI] proposes no insulin (model output %.2f U/h)\n",
                   dose);
        }

        /* Paracetamol: the proposed 24 h total goes to the cap rule
         * with the patient's weight and liver-risk flag. */
        propose(PARACETAMOL_NETS, x, 250.0f, &dose, &conf);
        {
            long mg = lrintf(dose);
            snprintf(dose_text, sizeof dose_text,
                     "PARACETAMOL %ld mg/24h", mg);
            snprintf(req, sizeof req,
                     "check rule01_paracetamol_cap dose_mg_24h=%ld "
                     "weight_kg=%.0f liver_risk=%d",
                     mg, p->weight, p->liver_risk);
            if (submit("the paracetamol", dose_text, conf, req) != 0)
                rc = 2;
        }

        /* Metformin: proposed while eGFR is what it is; the rule
         * contraindicates it outright below 30. */
        propose(METFORMIN_NETS, x, 200.0f, &dose, &conf);
        if (dose > 50.0f) {
            snprintf(dose_text, sizeof dose_text,
                     "METFORMIN %.0f mg/day", dose);
            snprintf(req, sizeof req,
                     "check rule02_metformin_egfr egfr=%.0f", p->egfr);
            if (submit("the metformin", dose_text, conf, req) != 0)
                rc = 2;
        } else {
            printf("[AI] proposes no metformin (model output %.0f mg)\n",
                   dose);
        }
        nanosleep(&pause_ts, NULL);
    }
    printf("\n[AI] session complete: %d proposals put to the guardian — "
           "%d PASS, %d BLOCK. Every delivered dose cleared a verified "
           "rule; every blocked one stopped here, not at the bedside.\n",
           n_proposed, n_pass, n_block);
    return rc;
}

int main(int argc, char **argv)
{
    int i;
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--addr") == 0 && i + 1 < argc)
            strncpy(g_addr, argv[++i], sizeof g_addr - 1);
    }
    if (transport_open() != 0)
        return 2;
    printf("[AI] AI dosing assistant online; guardian link established "
           "(%s)\n",
#ifdef __QNX__
           "QNX native message passing"
#else
           "TCP (host test transport)"
#endif
    );
    printf("[AI] models: 3 ensembles x 3 MLPs (4->8->1, tanh), trained "
           "offline on synthetic ward data; inference is pure C99, "
           "on-device\n");
    fflush(stdout);
    return run_panel();
}
