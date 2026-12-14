/*
 * iperf_probe.c — --max-rtt용 RTT 프로브 (부하 중 왕복 지연 측정)
 *
 * iperf3의 UDP 데이터는 한 방향으로만 가므로 왕복 시간을 잴 수 없다.
 * 그래서 데이터와 별도로 작은 UDP 요청을 주기적으로 보내고 서버가 그대로 돌려보내게 한다.
 * 요청은 데이터와 같은 경로·같은 병목 큐를 지나므로, 부하로 큐가 차면 RTT도 함께 늘어난다.
 * 원형: qos-auto/probe.c (이주형). 요청 형식·간격·응답 기한·응답률 기준을 그대로 따른다.
 *
 * 요청 형식 (12바이트, network byte order 32비트 3개)
 *   [PROBE_MAGIC][token][seq]
 *   token : 시험마다 다른 값. 이전 시험의 늦은 응답을 걸러낸다
 *   seq   : 요청 번호. 보낸 시각은 클라이언트가 기억한다 (서버 시계 불필요)
 *
 * 포트: 서버 포트 + 1 (기본 5202). 서버는 클라이언트가 --max-rtt를 쓴 시험 동안만 열고,
 *       제어 연결의 클라이언트 IP가 보낸 요청에만 응답한다.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "iperf_config.h"

/* iperf.h는 FILE 등 표준 type을 쓰므로 표준 헤더를 먼저 include */
#include "iperf.h"
#include "iperf_api.h"
#include "iperf_probe.h"

/* <stdatomic.h>가 없는 환경: 종료 플래그 하나뿐이라 volatile int로 대신한다 (iperf_api.h와 같은 방침) */
#ifndef HAVE_STDATOMIC_H
typedef volatile int atomic_int;
#define atomic_init(p, v)  (*(p) = (v))
#define atomic_load(p)     (*(p))
#define atomic_store(p, v) (*(p) = (v))
#endif

#define PROBE_MAGIC        0x49505231u /* "IPR1" */
#define PROBE_LEN          12          /* 요청 크기 (바이트) */
#define PROBE_INTERVAL_MS  75          /* 요청 간격 */
#define PROBE_TIMEOUT_MS   500         /* 이보다 늦은 응답은 버림 (끝날 때도 이만큼만 기다림) */
#define PROBE_WARMUP_MS    750         /* 시작 직후는 큐가 아직 안 찼으므로 p95에서 뺀다 */
#define PROBE_WARMUP_FRAC  0.15        /* 짧은 시험(-t 1 등)은 워밍업을 시험 시간의 15%로 줄인다 */
#define PROBE_MAX          4096        /* 저장할 요청 수 상한 (75 ms 간격이면 약 5분) */
#define PROBE_MIN_MEASURED 10          /* p95를 내기 위한 최소 측정 요청 수 */
#define PROBE_MIN_REPLY_PCT 95         /* 측정 요청 중 응답 비율이 이보다 낮으면 p95를 믿지 않음 (-1) */
#define PROBE_POLL_MS      50          /* 서버 thread가 종료 요청을 확인하는 주기 */

/*
 *   프로브 상태 (test->probe). 클라이언트·서버가 같은 구조체를 쓴다.
 *   fd       : 프로브 UDP 소켓
 *   thr      : 송신(클라이언트) 또는 응답(서버) thread
 *   stop     : 메인 thread가 1로 바꾸면 thread가 끝난다 (atomic)
 *   peer     : 서버 측에서 응답을 허락할 클라이언트 주소 (제어 연결의 상대)
 *   token    : 클라이언트가 이번 시험에 쓰는 값
 *   warmup   : 이 시각(ms) 이전에 보낸 요청은 p95에서 뺀다
 *   sent_ms  : 요청별 보낸 시각 (ms, monotonic)
 *   rtt_ms   : 요청별 RTT (ms). 응답 없으면 -1
 *   nsent    : 보낸 요청 수
 *   replies  : 받은 응답 수 (워밍업 포함, 서버가 살아 있는지 판단용)
 */
struct iperf_probe {
    int              fd;
    pthread_t        thr;
    atomic_int       stop;
    struct sockaddr_storage peer;
    uint32_t         token;
    double           warmup;
    double           sent_ms[PROBE_MAX];
    double           rtt_ms[PROBE_MAX];
    int              nsent;
    int              replies;
};

static double
probe_now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

/* 포트 번호를 바꾼 주소 복사본 (IPv4·IPv6 모두) */
static void
probe_set_port(struct sockaddr_storage *ss, int port)
{
    if (ss->ss_family == AF_INET)
        ((struct sockaddr_in *) ss)->sin_port = htons(port);
    else if (ss->ss_family == AF_INET6)
        ((struct sockaddr_in6 *) ss)->sin6_port = htons(port);
}

static socklen_t
probe_addrlen(const struct sockaddr_storage *ss)
{
    return ss->ss_family == AF_INET6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
}

/* 두 주소의 IP가 같은지 (포트는 무시) */
static int
probe_same_ip(const struct sockaddr_storage *a, const struct sockaddr_storage *b)
{
    if (a->ss_family != b->ss_family)
        return 0;
    if (a->ss_family == AF_INET)
        return ((const struct sockaddr_in *) a)->sin_addr.s_addr ==
               ((const struct sockaddr_in *) b)->sin_addr.s_addr;
    if (a->ss_family == AF_INET6)
        return memcmp(&((const struct sockaddr_in6 *) a)->sin6_addr,
                      &((const struct sockaddr_in6 *) b)->sin6_addr, sizeof(struct in6_addr)) == 0;
    return 0;
}

/*
 *   UDP 소켓을 만들고 local 주소(제어 연결과 같은 IP)에 bind한다.
 *   local_port : 서버는 서버 포트 + 1, 클라이언트는 0 (아무 포트)
 *   return     : fd, 실패하면 -1
 */
static int
probe_socket(struct iperf_test *test, int local_port, struct sockaddr_storage *local)
{
    socklen_t len = sizeof(*local);
    int fd;

    if (getsockname(test->ctrl_sck, (struct sockaddr *) local, &len) < 0)
        return -1;
    probe_set_port(local, local_port);
    if ((fd = socket(local->ss_family, SOCK_DGRAM, 0)) < 0)
        return -1;
    if (bind(fd, (struct sockaddr *) local, probe_addrlen(local)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* thread 종료 요청 → join → 소켓 닫기 → free. 서버·클라이언트 공통, 결과는 채우지 않음 */
void
iperf_probe_discard(struct iperf_test *test)
{
    struct iperf_probe *p = test->probe;

    if (p == NULL)
        return;
    atomic_store(&p->stop, 1);
    pthread_join(p->thr, NULL);
    close(p->fd);
    free(p);
    test->probe = NULL;
}

/* ---------------------------------------------------------------- 서버 측 */

/*
 *   응답 thread: 허락된 클라이언트 IP가 보낸 12바이트 요청만 그대로 돌려보낸다.
 *   poll 주기마다 stop을 확인하므로 종료 요청 후 PROBE_POLL_MS 안에 끝난다.
 */
static void *
probe_server_thread(void *arg)
{
    struct iperf_probe *p = arg;
    uint32_t buf[4];   /* 12바이트보다 큰 패킷을 알아보려고 한 칸 여유 */
    struct sockaddr_storage from;
    socklen_t len;
    struct pollfd pfd;
    ssize_t n;

    while (!atomic_load(&p->stop)) {
        pfd.fd = p->fd;
        pfd.events = POLLIN;
        if (poll(&pfd, 1, PROBE_POLL_MS) <= 0)
            continue;
        len = sizeof(from);
        n = recvfrom(p->fd, buf, sizeof(buf), 0, (struct sockaddr *) &from, &len);
        if (n == PROBE_LEN && ntohl(buf[0]) == PROBE_MAGIC && probe_same_ip(&from, &p->peer))
            (void) sendto(p->fd, buf, PROBE_LEN, 0, (struct sockaddr *) &from, len);
    }
    return NULL;
}

void
iperf_probe_server_start(struct iperf_test *test)
{
    struct iperf_probe *p;
    struct sockaddr_storage local;
    socklen_t len;

    if (test->max_rtt < 0 || test->probe != NULL)
        return;
    if ((p = calloc(1, sizeof(*p))) == NULL)
        return;
    len = sizeof(p->peer);
    if (getpeername(test->ctrl_sck, (struct sockaddr *) &p->peer, &len) < 0 ||
        (p->fd = probe_socket(test, test->server_port + 1, &local)) < 0) {
        /* 시험은 계속한다. 클라이언트는 응답 0을 보고 IERTTPROBE로 알린다 */
        iperf_err(test, "--max-rtt probe: cannot open UDP port %d - %s",
                  test->server_port + 1, strerror(errno));
        free(p);
        return;
    }
    atomic_init(&p->stop, 0);
    if (pthread_create(&p->thr, NULL, probe_server_thread, p) != 0) {
        close(p->fd);
        free(p);
        return;
    }
    test->probe = p;
    if (test->debug_level >= DEBUG_LEVEL_INFO)
        iperf_printf(test, "RTT probe echo listening on UDP port %d\n", test->server_port + 1);
}

/* ---------------------------------------------------------------- 클라이언트 측 */

/*
 *   송신 thread: PROBE_INTERVAL_MS마다 요청을 보내고 응답이 오면 RTT를 기록한다.
 *   stop 이후에는 더 보내지 않고, 마지막 요청의 응답 기한까지만 기다린다.
 *   늦게 깨어났을 때 밀린 요청을 몰아 보내지 않는다 (몰아 보내면 RTT가 왜곡됨).
 */
static void *
probe_client_thread(void *arg)
{
    struct iperf_probe *p = arg;
    double start = probe_now_ms(), next = start, now, wait, deadline = 0;
    uint32_t msg[4];
    struct pollfd pfd;
    ssize_t n;
    uint32_t seq;

    for (;;) {
        now = probe_now_ms();
        if (!atomic_load(&p->stop)) {
            if (now >= next && p->nsent < PROBE_MAX) {
                msg[0] = htonl(PROBE_MAGIC);
                msg[1] = htonl(p->token);
                msg[2] = htonl((uint32_t) p->nsent);
                p->sent_ms[p->nsent] = now;
                p->rtt_ms[p->nsent] = -1;
                if (send(p->fd, msg, PROBE_LEN, 0) == PROBE_LEN)
                    p->nsent++;
                next += PROBE_INTERVAL_MS;
                if (next < now)            /* 밀렸으면 몰아 보내지 않고 지금부터 다시 */
                    next = now + PROBE_INTERVAL_MS;
            }
            wait = next - probe_now_ms();
        } else {
            /* 종료: 마지막 요청의 응답 기한까지만 기다린다 */
            if (deadline == 0)
                deadline = p->nsent ? p->sent_ms[p->nsent - 1] + PROBE_TIMEOUT_MS : now;
            if (now >= deadline)
                break;
            wait = deadline - now;
        }
        pfd.fd = p->fd;
        pfd.events = POLLIN;
        if (wait < 0)
            wait = 0;
        if (wait > PROBE_POLL_MS)
            wait = PROBE_POLL_MS;
        if (poll(&pfd, 1, (int) wait + 1) <= 0)
            continue;
        n = recv(p->fd, msg, sizeof(msg), 0);
        now = probe_now_ms();
        if (n != PROBE_LEN || ntohl(msg[0]) != PROBE_MAGIC || ntohl(msg[1]) != p->token)
            continue;
        seq = ntohl(msg[2]);
        if (seq < (uint32_t) p->nsent && p->rtt_ms[seq] < 0 &&
            now - p->sent_ms[seq] <= PROBE_TIMEOUT_MS) {
            p->rtt_ms[seq] = now - p->sent_ms[seq];
            p->replies++;
        }
    }
    return NULL;
}

void
iperf_probe_client_start(struct iperf_test *test)
{
    struct iperf_probe *p;
    struct sockaddr_storage local;
    socklen_t len;
    double warm;

    if (test->max_rtt < 0 || test->probe != NULL)
        return;
    if ((p = calloc(1, sizeof(*p))) == NULL)
        return;
    /* 서버 주소 = 제어 연결의 상대 주소, 포트만 서버 포트 + 1 */
    len = sizeof(p->peer);
    if (getpeername(test->ctrl_sck, (struct sockaddr *) &p->peer, &len) < 0 ||
        (p->fd = probe_socket(test, 0, &local)) < 0) {
        free(p);
        return;   /* 응답 0 → 판정 쪽에서 IERTTPROBE */
    }
    probe_set_port(&p->peer, test->server_port + 1);
    if (connect(p->fd, (struct sockaddr *) &p->peer, probe_addrlen(&p->peer)) < 0) {
        close(p->fd);
        free(p);
        return;
    }
    p->token = (uint32_t) (probe_now_ms() * 1000) ^ (uint32_t) getpid();
    warm = test->duration > 0 ? test->duration * 1000.0 * PROBE_WARMUP_FRAC : PROBE_WARMUP_MS;
    p->warmup = probe_now_ms() + (warm < PROBE_WARMUP_MS ? warm : PROBE_WARMUP_MS);
    atomic_init(&p->stop, 0);
    if (pthread_create(&p->thr, NULL, probe_client_thread, p) != 0) {
        close(p->fd);
        free(p);
        return;
    }
    test->probe = p;
}

void
iperf_probe_client_end_load(struct iperf_test *test)
{
    if (test->probe != NULL)
        atomic_store(&test->probe->stop, 1);
}

static int
probe_cmp(const void *a, const void *b)
{
    double x = *(const double *) a, y = *(const double *) b;
    return (x > y) - (x < y);
}

void
iperf_probe_client_stop(struct iperf_test *test)
{
    struct iperf_probe *p = test->probe;
    double *v;
    int i, measured = 0, got = 0;

    if (p == NULL)
        return;
    atomic_store(&p->stop, 1);
    pthread_join(p->thr, NULL);

    /*
     *   p95 계산 (워밍업 뒤에 보낸 요청만)
     *   measured : 워밍업 뒤 보낸 요청 수,  got : 그중 응답 받은 수
     *   요청이 너무 적거나 응답률이 PROBE_MIN_REPLY_PCT 미만이면 p95를 믿지 않고 -1
     *   (판정 쪽에서 HOLD). 인덱스는 qos-auto와 같은 올림 방식: ceil(0.95 × got) − 1
     */
    test->rtt_replies = p->replies;
    test->rtt_p95 = -1;
    if ((v = malloc(sizeof(double) * (p->nsent ? p->nsent : 1))) != NULL) {
        for (i = 0; i < p->nsent; i++) {
            if (p->sent_ms[i] < p->warmup)
                continue;
            measured++;
            if (p->rtt_ms[i] >= 0)
                v[got++] = p->rtt_ms[i];
        }
        if (measured >= PROBE_MIN_MEASURED && 100 * got >= PROBE_MIN_REPLY_PCT * measured) {
            qsort(v, got, sizeof(double), probe_cmp);
            test->rtt_p95 = v[(95 * got + 99) / 100 - 1];
        }
        free(v);
    }
    if (test->debug_level >= DEBUG_LEVEL_INFO)
        iperf_printf(test, "RTT probe: sent %d, replies %d, measured %d/%d, p95 %.3f ms\n",
                     p->nsent, p->replies, got, measured, test->rtt_p95);

    close(p->fd);
    free(p);
    test->probe = NULL;
}
