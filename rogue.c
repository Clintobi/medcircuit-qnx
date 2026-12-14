/* rogue.c — the unprivileged prober: what the secpol policy is for.
 *
 * A minimal process whose only job is to reach the guardian the way
 * any process on the system could: name_open("medcircuit/guardian")
 * and MsgSend() one dose check (insulin at glucose 3.1 mmol/L — a
 * proposal the guardian will BLOCK on clinical grounds if it is
 * ever evaluated).
 *
 * Run it three ways and compare:
 *   1. No policy pushed: it connects and gets a verdict. Without a
 *      security policy, ANY process on the device can talk to the
 *      safety process — the guardian's rules still protect the
 *      patient, but nothing protects the guardian's channel.
 *   2. Policy pushed, rogue launched as type rogue_t (a type the
 *      policy grants no channel access): name_open fails — the
 *      kernel denies the connection before any message exists.
 *   3. Policy pushed, the real device processes launched as pump_t /
 *      ai_t: they connect and are served exactly as before (see
 *      evidence 10's pump_ai run).
 *
 * Exit status: 0 if a verdict was received; 3 if the connection was
 * refused; 2 on other errors.
 */
#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#ifdef __QNX__
#include <sys/dispatch.h>
#endif

static const char *REQUEST =
    "check rule06_insulin_hypoglycaemia glucose_tenths=3.1";

int main(int argc, char **argv)
{
    char reply[4096];
    (void)argc;
    (void)argv;
#ifdef __QNX__
    {
        int coid = name_open("medcircuit/guardian", 0);
        if (coid == -1) {
            printf("[ROGUE] name_open(medcircuit/guardian) FAILED: "
                   "errno=%d (%s) — the connection was refused before "
                   "any message was sent\n", errno, strerror(errno));
            return 3;
        }
        if (MsgSend(coid, REQUEST, (int)strlen(REQUEST) + 1,
                    reply, (int)sizeof reply) == -1) {
            printf("[ROGUE] MsgSend FAILED: errno=%d (%s)\n",
                   errno, strerror(errno));
            return 3;
        }
        reply[sizeof reply - 1] = '\0';
        printf("[ROGUE] connected and received a verdict: %s\n", reply);
        return 0;
    }
#else
    /* Host build: the same request over the TCP test transport. */
    {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a;
        size_t rlen = 0;
        if (fd < 0)
            return 2;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_port = htons(9777);
        if (inet_pton(AF_INET, "127.0.0.1", &a.sin_addr) != 1 ||
            connect(fd, (struct sockaddr *)&a, sizeof a) != 0) {
            printf("[ROGUE] connect FAILED: errno=%d (%s)\n",
                   errno, strerror(errno));
            close(fd);
            return 3;
        }
        if (write(fd, REQUEST, strlen(REQUEST)) < 0 ||
            write(fd, "\n", 1) < 0) {
            close(fd);
            return 2;
        }
        while (rlen + 1 < sizeof reply) {
            char ch;
            ssize_t r = read(fd, &ch, 1);
            if (r <= 0 || ch == '\n')
                break;
            reply[rlen++] = ch;
        }
        reply[rlen] = '\0';
        close(fd);
        printf("[ROGUE] connected and received a verdict: %s\n", reply);
        return 0;
    }
#endif
}
