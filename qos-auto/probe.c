#include "qos.h"
#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Three network-order words. Only echo exact requests from the chosen peer. */
enum { MAGIC = IPERF_ECHO_MAGIC };
double now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) die("monotonic clock unavailable");
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}
void sleep_ms(int ms)
{
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}
int address_ok(const char *ip)
{
    struct in_addr a;
    return inet_pton(AF_INET, ip, &a) == 1 && a.s_addr != INADDR_ANY &&
           a.s_addr != INADDR_BROADCAST && !IN_MULTICAST(ntohl(a.s_addr));
}
static struct sockaddr_in address(const char *ip, int port)
{
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (!address_ok(ip) || inet_pton(AF_INET, ip, &a.sin_addr) != 1)
        die("expected a unicast IPv4 address");
    return a;
}
static int udp_connect(const char *server, const char *bind_ip)
{
    struct sockaddr_in to = address(server, ECHO_PORT);
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    if (bind_ip) {
        struct sockaddr_in local = address(bind_ip, 0);
        if (bind(fd, (struct sockaddr *)&local, sizeof(local)) < 0) goto fail;
    }
    if (!connect(fd, (struct sockaddr *)&to, sizeof(to))) return fd;
fail:
    close(fd);
    return -1;
}
int source_address(const char *server, char *out)
{
    int fd = udp_connect(server, NULL);
    if (fd < 0) return -1;
    struct sockaddr_in local;
    socklen_t len = sizeof(local);
    int ok = getsockname(fd, (struct sockaddr *)&local, &len) == 0 &&
             inet_ntop(AF_INET, &local.sin_addr, out, INET_ADDRSTRLEN);
    close(fd);
    return ok ? 0 : -1;
}
void echo_server(const char *bind_ip, const char *peer)
{
    struct sockaddr_in local = address(bind_ip, ECHO_PORT), allowed = address(peer, 0);
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0 || bind(fd, (struct sockaddr *)&local, sizeof(local)) < 0) {
        perror("echo bind"); die("check local IPv4 address and UDP port 5202");
    }
    printf("UDP echo %s:%d, client %s\n", bind_ip, ECHO_PORT, peer);
    for (;;) {
        uint32_t words[4]; /* Room to detect oversized packets. */
        struct sockaddr_in from;
        socklen_t size = sizeof(from);
        ssize_t n = recvfrom(fd, words, sizeof(words), 0, (struct sockaddr *)&from, &size);
        if (n < 0) {
            if (errno == EINTR) continue;
            perror("recvfrom"); die("echo receive failed");
        }
        if (n == 12 && from.sin_addr.s_addr == allowed.sin_addr.s_addr &&
            ntohl(words[0]) == MAGIC)
            (void)sendto(fd, words, 12, 0, (struct sockaddr *)&from, size);
    }
}
static void report_echo(double ms, int seq)
{
    cJSON *value = cJSON_CreateNumber(ms);
    if (value) publish("echo", value, seq);
    cJSON_Delete(value);
}

void probe(const Plan *p, double anchor, Rtt *out)
{
    int fd = udp_connect(p->server, p->client);
    out->ok = iperf_echo_sample(fd, anchor + WARMUP_MS, PROBE_INTERVAL_MS, out->ms,
                                getenv("QOS_TERMINAL") ? report_echo : NULL);
    if (fd >= 0) close(fd);
}
