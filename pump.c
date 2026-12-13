/* pump.c — simulated infusion pump: the "device" process.
 *
 * This program plays the role of a medical device — an infusion pump
 * whose control software proposes dose and schedule changes. Before any
 * proposal takes effect, the pump must clear it with the MedCircuit
 * guardian, a separate process. On QNX the two processes talk over
 * QNX native message passing (the pump connects to the guardian's
 * global name "medcircuit/guardian" with name_open() and MsgSend()s
 * each proposal; the guardian MsgReply()s the verdict). On a host
 * build the identical request lines travel over a local TCP socket so
 * the whole scenario can be exercised before the QNX run.
 *
 * The demo script walks through realistic proposals — safe ones pass,
 * dangerous ones are blocked — and can inject a device fault:
 *
 *   --crash-at N    after proposal N completes, the pump process
 *                   deliberately crashes (abort). Run under
 *                   --supervise, a supervisor restarts the pump at the
 *                   next proposal; the guardian is never restarted and
 *                   never notices, beyond one failed reply.
 *   --crash-mid N   during proposal N, the pump sends its request and
 *                   crashes BEFORE reading the verdict — the hardest
 *                   case for the server. The guardian's reply simply
 *                   has nowhere to go (ESRCH on QNX) and it keeps
 *                   serving.
 *   --resmgr        talk to the guardian through its QNX resource
 *                   manager at /dev/medcircuit instead of native
 *                   message passing: open the device, write one
 *                   request line, read the verdict line back. The
 *                   payloads are identical; only the transport (a
 *                   filesystem path, usable from any language or a
 *                   shell) differs.
 *   --supervise     supervise a child pump process; restart it after a
 *                   crash, resuming at the next proposal. (Legacy demo
 *                   supervisor; the boot image uses QNX's System Launch
 *                   and Monitor, slm, instead: see --service.)
 *   --service       run as a long-lived device service, the way the boot
 *                   image launches it under slm. The pump waits for the
 *                   guardian, then for commands from `pumpctl` (a command
 *                   file), and never changes a dose without a verdict:
 *                   if the guardian is unreachable it holds and retries
 *                   (fail-closed). Faults are armed one-shot through a
 *                   fault file, so when slm restarts the crashed pump
 *                   with the same arguments it does not crash again; an
 *                   interrupted programming run resumes at the proposal
 *                   that was in flight.
 *   --console PATH  (service mode) append all output to PATH as well, so
 *                   a shell can follow it with `tail -f`.
 *
 * In the boot image, slm plays the supervisor's role for both
 * processes: it restarts the pump after a device crash, and restarts
 * the guardian itself if the guardian is ever killed.
 *
 * Exit status: 0 if every proposal's verdict matched its expectation.
 */
#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef __QNX__
#include <sys/dispatch.h>
#endif

#define REPLY_MAX 8192

/* ------------------------------------------------------------------ */
/* Transport                                                           */

static int g_coid = -1;          /* QNX connection id (native mode)   */
static char g_addr[128] = "127.0.0.1:9777";  /* host TCP mode        */
static int g_use_resmgr = 0;     /* talk via /dev/medcircuit instead  */
static int g_resmgr_fd = -1;     /* open fd for /dev/medcircuit       */

static int transport_open(void)
{
    if (g_use_resmgr) {
        g_resmgr_fd = open("/dev/medcircuit", O_RDWR);
        if (g_resmgr_fd < 0) {
            perror("open(/dev/medcircuit)");
            return -1;
        }
        return 0;
    }
#ifdef __QNX__
    g_coid = name_open("medcircuit/guardian", 0);
    if (g_coid == -1) {
        perror("name_open(medcircuit/guardian)");
        return -1;
    }
    return 0;
#else
    (void)g_coid;
    return 0;  /* TCP connects per request below */
#endif
}

static void transport_close(void)
{
    if (g_use_resmgr) {
        if (g_resmgr_fd >= 0)
            close(g_resmgr_fd);
        g_resmgr_fd = -1;
        return;
    }
#ifdef __QNX__
    if (g_coid != -1)
        name_close(g_coid);
    g_coid = -1;
#endif
}

/* Resource-manager transport: write the request line, read the
 * verdict line. Mirrors the /dev/medcircuit protocol documented in
 * guardian.c (one write = one request; reads return that request's
 * verdict line, then EOF). The request and its terminating newline
 * must go out in ONE write() — on this transport every write() is a
 * complete request, so a separate "\n" write would be a second,
 * empty request and would replace the verdict. Plain POSIX file
 * I/O — compiles on any host, but the device node only exists
 * where the guardian runs serve-resmgr (QNX). */
static int resmgr_roundtrip(const char *request, char *reply, size_t replyn)
{
    char line[REPLY_MAX];
    const char *p;
    size_t left, rlen = 0;
    int llen = snprintf(line, sizeof line, "%s\n", request);

    if (llen < 0 || llen >= (int)sizeof line)
        return -1;
    p = line;
    left = (size_t)llen;
    while (left > 0) {
        ssize_t w = write(g_resmgr_fd, p, left);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            perror("write(/dev/medcircuit)");
            return -1;
        }
        p += (size_t)w;
        left -= (size_t)w;
    }
    while (rlen + 1 < replyn) {
        char ch;
        ssize_t r = read(g_resmgr_fd, &ch, 1);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            perror("read(/dev/medcircuit)");
            return -1;
        }
        if (r == 0 || ch == '\n')
            break;
        reply[rlen++] = ch;
    }
    reply[rlen] = '\0';
    return rlen > 0 ? 0 : -1;
}

/* Send one request line, read one reply line (NUL-terminated, no
 * trailing newline in the reply buffer). Returns 0 or -1. */
static int transport_roundtrip(const char *request, char *reply, size_t replyn)
{
    if (g_use_resmgr)
        return resmgr_roundtrip(request, reply, replyn);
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
/* Fail-closed round trip (service mode)                               */

static int g_service = 0;
static int g_color = 0;

/* Verdict as shown on screen: red BLOCK, green PASS when --color. */
static const char *paint(const char *verdict, char *buf, size_t n)
{
    if (!g_color)
        return verdict;
    if (strcmp(verdict, "BLOCK") == 0)
        snprintf(buf, n, "\033[1;31mBLOCK\033[0m");
    else if (strcmp(verdict, "PASS") == 0)
        snprintf(buf, n, "\033[1;32mPASS\033[0m");
    else
        return verdict;
    return buf;
}
static const char *g_fault_path = "/tmp/medcircuit_pump.fault";

static void sleep_ms(long ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

/* Keep asking until a verdict arrives. While there is no verdict the
 * pump changes nothing: it prints HOLD once a second and reconnects to
 * the guardian's name, which reappears when slm restarts the guardian. */
static int failclosed_roundtrip(const char *request, char *reply, size_t replyn)
{
    int held = 0;
    for (;;) {
        if (transport_roundtrip(request, reply, replyn) == 0) {
            if (held) {
                printf("[PUMP] guardian link restored after %d s on hold; "
                       "the dose change was never applied without a verdict\n",
                       held);
                fflush(stdout);
            }
            return 0;
        }
        held++;
        printf("[PUMP] HOLD: no verdict from the guardian. Dose not changed "
               "(fail-closed). Retrying (%d s)\n", held);
        fflush(stdout);
        transport_close();
        sleep_ms(1000);
        (void)transport_open();
    }
}

/* One-shot fault injection: the fault file holds "at N" or "mid N".
 * It is deleted the moment it fires, so a restarted pump (same
 * arguments under slm) runs clean. Returns 'a', 'm' or 0. */
static int take_fault(int num)
{
    FILE *f = fopen(g_fault_path, "r");
    char kind[16];
    int n = 0;
    int hit = 0;
    if (!f)
        return 0;
    if (fscanf(f, "%15s %d", kind, &n) == 2 && n == num) {
        if (strcmp(kind, "at") == 0)
            hit = 'a';
        else if (strcmp(kind, "mid") == 0)
            hit = 'm';
    }
    fclose(f);
    if (hit)
        unlink(g_fault_path);
    return hit;
}

/* ------------------------------------------------------------------ */
/* Scenarios                                                           */

typedef struct {
    const char *device_says;
    const char *request;
    const char *expect;   /* verdict substring expected in the reply */
} step_t;

static const step_t STEPS[] = {
    { "Insulin infusion: nurse programmes a rate increase. Bedside glucose is 3.1 mmol/L.",
      "check rule06_insulin_hypoglycaemia glucose_tenths=3.1", "BLOCK" },
    { "Same increase re-programmed once glucose has recovered to 5.6 mmol/L.",
      "check rule06_insulin_hypoglycaemia glucose_tenths=5.6", "PASS" },
    { "IV paracetamol infusion: 6,000 mg/24h programmed for a 70 kg adult.",
      "check rule01_paracetamol_cap dose_mg_24h=6000 weight_kg=70 liver_risk=0", "BLOCK" },
    { "Paracetamol corrected to 3,000 mg/24h.",
      "check rule01_paracetamol_cap dose_mg_24h=3000 weight_kg=70 liver_risk=0", "PASS" },
    { "Paediatric IV paracetamol: 2,400 mg/24h programmed for a 24 kg child.",
      "check rule12_paediatric_paracetamol dose_mg_24h=2400 weight_kg=24", "BLOCK" },
    { "Methotrexate infusion accidentally set to a DAILY schedule.",
      "check rule05_methotrexate_weekly methotrexate=1 schedule_daily=1", "BLOCK" },
    { "Methotrexate reset to the correct WEEKLY schedule.",
      "check rule05_methotrexate_weekly methotrexate=1 schedule_daily=0", "PASS" },
    { "Morphine infusion started while benzodiazepine sedation is running.",
      "check rule10_opioid_benzodiazepine opioid_prescribed=1 benzodiazepine_prescribed=1", "BLOCK" },
    { "Morphine continued after sedation has been stopped.",
      "check rule10_opioid_benzodiazepine opioid_prescribed=1 benzodiazepine_prescribed=0", "PASS" },
    { "Final probe after everything above: the original unsafe insulin proposal, once more.",
      "check rule06_insulin_hypoglycaemia glucose_tenths=3.1", "BLOCK" },
};
#define N_STEPS (sizeof(STEPS) / sizeof(STEPS[0]))

/* Sender thread for the crash-mid fault injection. */
static const char *g_inflight_request = NULL;
static void *inflight_thread(void *unused)
{
    char tmp[REPLY_MAX];
    (void)unused;
    (void)transport_roundtrip(g_inflight_request, tmp, sizeof tmp);
    return NULL;
}

static void extract_verdict(const char *reply, char *out, size_t n)
{
    const char *p = strstr(reply, "\"verdict\":\"");
    size_t i = 0;
    if (!p) {
        snprintf(out, n, "?");
        return;
    }
    p += strlen("\"verdict\":\"");
    while (p[i] && p[i] != '"' && i + 1 < n) {
        out[i] = p[i];
        i++;
    }
    out[i] = '\0';
}

static void extract_latency(const char *reply, char *out, size_t n)
{
    const char *p = strstr(reply, "\"latency_us\":");
    size_t i = 0;
    if (!p) {
        snprintf(out, n, "-");
        return;
    }
    p += strlen("\"latency_us\":");
    while (p[i] && (p[i] >= '0' && p[i] <= '9') && i + 1 < n) {
        out[i] = p[i];
        i++;
    }
    out[i] = '\0';
}

/* State file: "<last completed proposal> <run in progress 0|1>". */
static int g_running_flag = 0;

static void write_state(const char *path, int step_done)
{
    FILE *f = fopen(path, "w");
    if (f) {
        fprintf(f, "%d %d\n", step_done, g_running_flag);
        fclose(f);
    } else {
        fprintf(stderr, "[PUMP] warning: cannot write state file %s (%s)\n",
                path, strerror(errno));
    }
}

static int read_state_full(const char *path, int *running)
{
    FILE *f = fopen(path, "r");
    int v = 0, r = 0;
    if (f) {
        int got = fscanf(f, "%d %d", &v, &r);
        if (got < 1)
            v = 0;
        if (got < 2)
            r = 0;
        fclose(f);
    }
    if (running)
        *running = r;
    return v;
}

static int read_state(const char *path)
{
    return read_state_full(path, NULL);
}

/* Run proposals [from_step, N_STEPS). crash_at / crash_mid are 1-based
 * proposal numbers (matching the printed numbering), 0 = disabled. */
static int run_steps(int from_step, int crash_at, int crash_mid,
                     const char *state_path)
{
    int i;
    int mismatches = 0;
    for (i = from_step; i < (int)N_STEPS; i++) {
        const step_t *s = &STEPS[i];
        char reply[REPLY_MAX];
        char verdict[32], lat[32];
        int num = i + 1;
        int fault = g_service ? take_fault(num) : 0;
        if (fault == 'm')
            crash_mid = num;
        if (fault == 'a')
            crash_at = num;
        printf("[PUMP %d/%d] %s\n", num, (int)N_STEPS, s->device_says);
        fflush(stdout);
        if (crash_mid == num) {
            /* Die with a check in flight: a sender thread issues the
             * request while the main thread crashes the process. The
             * guardian computes (and logs) the verdict; the device never
             * acts on it; the supervisor restarts the device and the
             * step is re-run. On QNX, if the guardian had not yet
             * replied, its MsgReply fails with ESRCH — either way the
             * safety process is untouched. */
            pthread_t th;
            printf("[PUMP] !! device fault injected with a check in flight — process crashing now\n");
            fflush(stdout);
            g_inflight_request = s->request;
            if (pthread_create(&th, NULL, inflight_thread, NULL) == 0)
                pthread_detach(th);
            {
                struct timespec ts = { 0, 200 * 1000 * 1000 };
                nanosleep(&ts, NULL);
            }
            abort();
        }
        if (g_service) {
            (void)failclosed_roundtrip(s->request, reply, sizeof reply);
        } else if (transport_roundtrip(s->request, reply, sizeof reply) != 0) {
            printf("[PUMP] !! no reply from guardian\n");
            return 2;
        }
        extract_verdict(reply, verdict, sizeof verdict);
        extract_latency(reply, lat, sizeof lat);
        {
            char pb[48];
            printf("[GUARDIAN] %s  (engine eval: %s us)\n",
                   paint(verdict, pb, sizeof pb), lat);
        }
        if (strcmp(verdict, s->expect) != 0) {
            printf("[PUMP] !! verdict mismatch: expected %s\n", s->expect);
            mismatches++;
        }
        fflush(stdout);
        if (state_path)
            write_state(state_path, num);
        if (crash_at == num) {
            printf("[PUMP] !! device fault injected — process crashing now\n");
            fflush(stdout);
            abort();
        }
        {
            struct timespec pause_ts = { 0, 300 * 1000 * 1000 };
            nanosleep(&pause_ts, NULL);
        }
    }
    return mismatches ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* Service mode: the pump as a long-lived device process under slm.    */

static const char *g_cmd_path = "/tmp/medcircuit_pump.cmd";

static int take_command(char *out, size_t n)
{
    FILE *f = fopen(g_cmd_path, "r");
    size_t l;
    if (!f)
        return 0;
    if (!fgets(out, (int)n, f))
        out[0] = '\0';
    fclose(f);
    unlink(g_cmd_path);
    l = strlen(out);
    while (l > 0 && (out[l - 1] == '\n' || out[l - 1] == '\r' || out[l - 1] == ' '))
        out[--l] = '\0';
    return 1;
}

static void service_run(const char *state_path, int resume)
{
    int running = 0;
    int done = read_state_full(state_path, &running);
    int rc;
    if (!resume || done >= (int)N_STEPS)
        done = 0;
    g_running_flag = 1;
    write_state(state_path, done);
    if (resume)
        printf("[PUMP] resuming the interrupted programming run at proposal %d\n",
               done + 1);
    else
        printf("[PUMP] programming run: %d proposals, each must clear the guardian\n",
               (int)N_STEPS);
    fflush(stdout);
    rc = run_steps(done, 0, 0, state_path);
    g_running_flag = 0;
    write_state(state_path, (int)N_STEPS);
    printf("[PUMP] programming run complete (%s)\n",
           rc == 0 ? "every verdict as expected" : "VERDICT MISMATCH");
    fflush(stdout);
}

/* Re-check the standing order once a second, N times: the visible
 * heartbeat used to show what the pump does while the guardian is
 * down (it holds) and when it comes back (it resumes). */
static void service_watch(int n)
{
    static const char *req = "check rule06_insulin_hypoglycaemia glucose_tenths=3.1";
    int k;
    printf("[PUMP] watch: re-checking the standing insulin order once a second (%d checks)\n", n);
    fflush(stdout);
    for (k = 1; k <= n; k++) {
        char reply[REPLY_MAX], verdict[32], lat[32];
        (void)failclosed_roundtrip(req, reply, sizeof reply);
        extract_verdict(reply, verdict, sizeof verdict);
        extract_latency(reply, lat, sizeof lat);
        {
            char pb[48];
            printf("[PUMP watch %d/%d] insulin increase at glucose 3.1 -> [GUARDIAN] %s  (engine eval: %s us)\n",
                   k, n, paint(verdict, pb, sizeof pb), lat);
        }
        fflush(stdout);
        sleep_ms(1000);
    }
    printf("[PUMP] watch complete\n");
    fflush(stdout);
}

static int service_main(const char *state_path)
{
    int running = 0;
    int waited = 0;
    char cmd[128];

    printf("[PUMP] device service started (pid %d); connecting to the guardian\n",
           (int)getpid());
    fflush(stdout);
    while (transport_open() != 0) {
        waited++;
        printf("[PUMP] HOLD: guardian not available. No dose changes until it is (%d s)\n",
               waited);
        fflush(stdout);
        sleep_ms(1000);
    }
    printf("[PUMP] infusion pump online; guardian link established (%s)\n",
           g_use_resmgr ? "/dev/medcircuit resource manager" :
#ifdef __QNX__
           "QNX native message passing"
#else
           "TCP (host test transport)"
#endif
    );
    fflush(stdout);

    (void)read_state_full(state_path, &running);
    if (running)
        service_run(state_path, 1);
    printf("[PUMP] ready for programming (pumpctl run | watch N | crash-at N | crash-mid N)\n");
    fflush(stdout);

    for (;;) {
        if (take_command(cmd, sizeof cmd)) {
            if (strcmp(cmd, "run") == 0) {
                service_run(state_path, 0);
            } else if (strncmp(cmd, "watch", 5) == 0) {
                int n = atoi(cmd + 5);
                service_watch(n > 0 ? n : 10);
            } else if (strcmp(cmd, "reset") == 0) {
                g_running_flag = 0;
                write_state(state_path, 0);
                printf("[PUMP] state reset\n");
                fflush(stdout);
            } else if (cmd[0]) {
                printf("[PUMP] unknown command '%s'\n", cmd);
                fflush(stdout);
            }
        }
        sleep_ms(200);
    }
    return 0;
}

int main(int argc, char **argv)
{
    int crash_at = 0, crash_mid = 0, supervise = 0, service = 0;
    const char *console_path = NULL;
    int from_step = 0;
    const char *state_path = "pump_state.txt";
    int i;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--crash-at") == 0 && i + 1 < argc)
            crash_at = atoi(argv[++i]);
        else if (strcmp(argv[i], "--crash-mid") == 0 && i + 1 < argc)
            crash_mid = atoi(argv[++i]);
        else if (strcmp(argv[i], "--supervise") == 0)
            supervise = 1;
        else if (strcmp(argv[i], "--resmgr") == 0)
            g_use_resmgr = 1;
        else if (strcmp(argv[i], "--from-step") == 0 && i + 1 < argc)
            from_step = atoi(argv[++i]) - 1;
        else if (strcmp(argv[i], "--addr") == 0 && i + 1 < argc) {
            strncpy(g_addr, argv[++i], sizeof g_addr - 1);
        } else if (strcmp(argv[i], "--state") == 0 && i + 1 < argc)
            state_path = argv[++i];
        else if (strcmp(argv[i], "--service") == 0)
            service = 1;
        else if (strcmp(argv[i], "--color") == 0)
            g_color = 1;
        else if (strcmp(argv[i], "--no-color") == 0)
            g_color = -1;
        else if (strcmp(argv[i], "--console") == 0 && i + 1 < argc)
            console_path = argv[++i];
        else if (strcmp(argv[i], "--cmd") == 0 && i + 1 < argc)
            g_cmd_path = argv[++i];
        else if (strcmp(argv[i], "--fault") == 0 && i + 1 < argc)
            g_fault_path = argv[++i];
    }
    if (service) {
        g_service = 1;
        g_color = g_color < 0 ? 0 : 1;   /* service output is for a live screen */
        if (strcmp(state_path, "pump_state.txt") == 0)
            state_path = "/tmp/medcircuit_pump.state";
        if (console_path) {
            if (!freopen(console_path, "a", stdout))
                perror("freopen(--console)");
        }
        setvbuf(stdout, NULL, _IOLBF, 0);
        signal(SIGPIPE, SIG_IGN);
        return service_main(state_path);
    }
    if (from_step < 0)
        from_step = 0;
    if (g_color < 0)
        g_color = 0;

    if (supervise) {
        /* Supervisor: run the pump as a child; if it crashes, restart
         * it at the next proposal. The guardian process is never
         * touched — that separation is the point of the demo. */
        int done = read_state(state_path);
        int first = 1;
        for (;;) {
            pid_t pid = fork();
            int status = 0;
            if (pid == 0) {
                char frombuf[16], cabuf[16], cmbuf[16];
                char *cargv[20];
                int ci = 0;
                snprintf(frombuf, sizeof frombuf, "%d", done + 1);
                snprintf(cabuf, sizeof cabuf, "%d", first ? crash_at : 0);
                snprintf(cmbuf, sizeof cmbuf, "%d", first ? crash_mid : 0);
                cargv[ci++] = argv[0];
                cargv[ci++] = "--from-step";
                cargv[ci++] = frombuf;
                cargv[ci++] = "--crash-at";
                cargv[ci++] = cabuf;
                cargv[ci++] = "--crash-mid";
                cargv[ci++] = cmbuf;
                cargv[ci++] = "--state";
                cargv[ci++] = (char *)state_path;
                cargv[ci++] = "--addr";
                cargv[ci++] = g_addr;
                if (g_use_resmgr)
                    cargv[ci++] = "--resmgr";
                cargv[ci] = NULL;
                execv(argv[0], cargv);
                _exit(127);
            }
            if (pid < 0) {
                perror("fork");
                return 2;
            }
            first = 0;
            waitpid(pid, &status, 0);
            done = read_state(state_path);
            if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
                printf("[SUPERVISOR] device completed all proposals.\n");
                fflush(stdout);
                return 0;
            }
            if (WIFSIGNALED(status)) {
                printf("[SUPERVISOR] device process died (signal %d) after "
                       "proposal %d. The guardian was not restarted and is "
                       "still enforcing. Restarting device at proposal %d.\n",
                       WTERMSIG(status), done, done + 1);
                fflush(stdout);
                if (done >= (int)N_STEPS)
                    return 0;
                crash_at = 0;
                crash_mid = 0;
                continue;
            }
            printf("[SUPERVISOR] device exited abnormally (status %d).\n",
                   WEXITSTATUS(status));
            return 1;
        }
    }

    if (transport_open() != 0)
        return 2;
    printf("[PUMP] infusion pump online; guardian link established "
           "(%s)\n",
           g_use_resmgr ? "/dev/medcircuit resource manager" :
#ifdef __QNX__
           "QNX native message passing"
#else
           "TCP (host test transport)"
#endif
    );
    return run_steps(from_step, crash_at, crash_mid, state_path);
}
