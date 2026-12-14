/*
 * iperf_search.c — --search (허용 손실률 기준 UDP 최적 속도 탐색)
 *
 * 목표 속도를 바꿔 가며 시험을 여러 번 실행하고, --max-loss를 만족하는
 * 가장 높은 속도를 고른다 (RFC 2544 처리량 시험 절차).
 * 서버는 시험마다 새 연결을 받는 일반 UDP 시험으로 처리하므로 서버 수정이 필요 없다.
 *
 * 절차
 *   1. 후보      : --max-bitrate의 25·50·75·100%를 각 SEARCH_RUNS회 시험
 *   2. 경계 보강 : 합격 최고 속도와 그 위 불합격 속도 사이를 이분 탐색.
 *                  두 값의 차이가 상한의 5% 이하가 되면 멈춘다
 *                  (25%부터 실패하면 0~25% 사이를 탐색)
 *   3. 판정      : SEARCH_RUNS회 모두 아래 두 검사를 통과하면 PASS.
 *                  손실 검사   : receiver 손실 <= --max-loss
 *                  수신률 검사 : 수신 처리량 >= 송신률 × (1 − 손실률) × 0.95
 *                  실제 송신률이 목표의 ±5% 밖이면 HOLD (속도를 못 냈으니 판정 보류)
 *                  시험 중 CPU steal이 5%를 넘으면 그 시험을 최대 2번 다시 하고,
 *                  그래도 높으면 HOLD (VM이 멈췄다 몰아 보내 손실이 생길 수 있어 판정 보류)
 *   4. 선택      : PASS 후보 중 수신 처리량 중앙값이 가장 큰 것.
 *                  100% 후보까지 합격하면 한계가 상한보다 위일 수 있으므로
 *                  --max-bitrate를 올려 다시 하라고 안내한다
 */
#include <stdio.h>
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <time.h>
#include <math.h>
#include <sys/ioctl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "iperf_config.h"

/* iperf.h는 FILE 등 표준 type을 쓰므로 표준 헤더를 먼저 include */
#include "iperf.h"
#include "iperf_api.h"
#include "iperf_search.h"
#include "cjson.h"

#define SEARCH_RUNS       3     /* 후보 하나당 시험 횟수 */
#define SEARCH_MAX_CANDS  12    /* 후보 4개 + 이분 탐색 여유 (보통 3단계면 끝남) */
#define SEARCH_RATE_TOL   0.05  /* 송신률·수신률 허용 오차 5% */
#define SEARCH_STOP_FRAC  0.05  /* 이분 탐색 종료: 합격·불합격 차이 <= 상한의 5% */
#define SEARCH_PAUSE_SEC  1     /* 시험 사이 대기: 이전 시험의 큐·서버 정리가 끝나게 (RFC 2544도 대기 권장) */
#define SEARCH_RETRIES    2     /* 시험 실패(연결 오류 등) 시 재시도 횟수 */
#define SEARCH_STEAL_MAX  0.05  /* 시험 중 CPU steal 비율 상한. 50회 실험에서 5% 넘은 시험은 모두 손실 발생 */
#define SEARCH_STEAL_RETRIES 2  /* steal이 높은 시험을 다시 하는 횟수 */

enum { VERDICT_PASS, VERDICT_FAIL, VERDICT_HOLD };
/*
 *   FAIL·HOLD 이유
 *   loss  : 손실률 초과 (FAIL)
 *   rate  : 손실로 설명 안 되게 수신이 모자람, 큐에 쌓임 (FAIL)
 *   steal : 시험 중 VM이 CPU를 빼앗겨 측정을 믿을 수 없음 (HOLD)
 */
enum { REASON_NONE, REASON_LOSS, REASON_RATE, REASON_STEAL,
       REASON_ECHO, REASON_RTT, REASON_JITTER, REASON_UP, REASON_DOWN,
       REASON_DATA, REASON_DOWN_LOSS, REASON_DOWN_RATE, REASON_COUNT };

/*
 *   후보 속도 하나의 시험 결과
 *   target   : 목표 송신률 (bit/s, 전체 스트림 합)
 *   runs     : 실제로 실행한 시험 수 (FAIL/HOLD면 그 시점에서 멈춤)
 *   sent     : 시험별 실제 송신률 (bit/s)
 *   received : 시험별 수신 처리량 (bit/s)
 *   loss     : 시험별 receiver 손실률 (%)
 *   verdict  : PASS / FAIL / HOLD
 *   steal    : 시험별 CPU steal 비율 (0~1, 읽을 수 없으면 0)
 *   reason   : FAIL·HOLD 이유 (REASON_LOSS / REASON_RATE / REASON_STEAL)
 *   median   : received의 중앙값 (PASS일 때만 의미 있음)
 */
struct search_cand {
    double target;
    int    runs;
    double sent[SEARCH_RUNS];
    double received[SEARCH_RUNS];
    double loss[SEARCH_RUNS];
    double jitter[SEARCH_RUNS], rtt[SEARCH_RUNS];
    double down[SEARCH_RUNS], down_sent[SEARCH_RUNS], down_loss[SEARCH_RUNS], down_jitter[SEARCH_RUNS];
    int replies[SEARCH_RUNS];
    double steal[SEARCH_RUNS];
    int    verdict;
    int    reason;
    double median;
    /* 선택된 후보의 실제 UDP 연결 주소를 후속 측정에 재사용한다. */
    char   local_host[INET6_ADDRSTRLEN];
    char   remote_host[INET6_ADDRSTRLEN];
};

static const char *search_verdict[] = { "PASS", "FAIL", "HOLD" };

/* Each trial uses a new iperf_test. Keep the rolling trace across trials
 * in the enclosing search, not in global state or a separate process. */
enum { SEARCH_HISTORY = 120 };
struct search_view {
    struct iperf_test *test;
    const struct search_cand *candidates;
    const struct search_cand *current;
    int completed, trial, count;
    double rate[SEARCH_HISTORY];
    double elapsed;
};

static void search_draw(struct search_view *view, const char *status, int best);

/* The optional viewer reads a separate log. Keep -J stdout a single document. */
static int
search_event(const char *type, const cJSON *data)
{
    FILE *out = fopen(getenv("QOS_EVENTS"), "a");
    char *json;
    int ok;
    if (!out) {
        perror("QOS_EVENTS");
        return -1;
    }
    json = cJSON_PrintUnformatted(data);
    ok = json && fprintf(out, "{\"type\":\"%s\",\"stage\":0,\"data\":%s}\n", type, json) >= 0;
    cJSON_free(json);
    if (fclose(out) || !ok)
        return -1;
    return 0;
}

static int
search_progress(struct iperf_test *test, const struct search_cand *c, int finished)
{
    const char *limit = getenv("QOS_RTT_LIMIT");
    cJSON *data;
    int rc;
    if (!getenv("QOS_EVENTS"))
        return 0;
    data = cJSON_CreateObject();
    cJSON_AddNumberToObject(data, "target_bps", c->target);
    if (test->max_loss >= 0)
        cJSON_AddNumberToObject(data, "loss_limit_pct", test->max_loss);
    if (test->profile && test->profile->rtt_ms)
        cJSON_AddNumberToObject(data, "p95_limit_ms", test->profile->rtt_ms);
    else if (limit)
        cJSON_AddNumberToObject(data, "p95_limit_ms", strtod(limit, NULL));
    if (finished) {
        cJSON_AddStringToObject(data, "verdict", search_verdict[c->verdict]);
        cJSON_AddItemToObject(data, "loss_pct", cJSON_CreateDoubleArray(c->loss, c->runs));
    }
    rc = search_event(finished ? "candidate" : "testing", data);
    cJSON_Delete(data);
    return rc;
}

static void
search_json_callback(struct iperf_test *t, char *json)
{
    cJSON *event, *sum;
    const char *name;
    if (!t->json_stream)
        return;
    event = cJSON_Parse(json);
    name = cJSON_GetStringValue(cJSON_GetObjectItem(event, "event"));
    if (name && !strcmp(name, "interval")) {
        sum = cJSON_GetObjectItem(cJSON_GetObjectItem(event, "data"), "sum");
        if (sum && getenv("QOS_EVENTS"))
            search_event("interval", sum);
        if (sum && t->search_view) {
            struct search_view *view = t->search_view;
            double bps = cJSON_GetNumberValue(cJSON_GetObjectItem(sum, "bits_per_second"));
            if (isfinite(bps) && bps >= 0) {
                if (view->count == SEARCH_HISTORY) {
                    memmove(view->rate, view->rate + 1, (SEARCH_HISTORY - 1) * sizeof(double));
                    view->count--;
                }
                view->rate[view->count++] = bps / 1e6;
                view->elapsed = cJSON_GetNumberValue(cJSON_GetObjectItem(sum, "end"));
                search_draw(view, cJSON_IsTrue(cJSON_GetObjectItem(sum, "omitted")) ?
                            "WARMUP" : "LIVE", -1);
            }
        }
    }
    cJSON_Delete(event);
}

static int
cmp_double(const void *a, const void *b)
{
    double x = *(const double *) a, y = *(const double *) b;
    return (x > y) - (x < y);
}

static double
median3(const double *v, int n)
{
    double s[SEARCH_RUNS];

    memcpy(s, v, n * sizeof(double));
    qsort(s, n, sizeof(double), cmp_double);
    return (n % 2) ? s[n / 2] : (s[n / 2 - 1] + s[n / 2]) / 2;
}

static double
echo_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

int
iperf_echo_sample(int fd, double first, double interval, double *samples,
                  void (*notify)(double, int))
{
    double sent[IPERF_ECHO_COUNT];
    uint32_t token = (uint32_t)(uint64_t)(first * 1000) ^ (uint32_t)getpid();
    int next = 0;
    for (int i = 0; i < IPERF_ECHO_COUNT; i++) samples[i] = -1;
    if (fd < 0) return 0;
    for (;;) {
        double now = echo_ms();
        if (next < IPERF_ECHO_COUNT && now >= first + next * interval) {
            /* A stalled sender must not catch up by emitting a burst. */
            if (now - (first + next * interval) >= interval) break;
            uint32_t msg[3] = {htonl(IPERF_ECHO_MAGIC), htonl(token), htonl((uint32_t)next)};
            sent[next] = echo_ms();
            if (send(fd, msg, sizeof(msg), 0) != sizeof(msg)) { perror("probe send"); break; }
            next++;
        }
        double wake = next < IPERF_ECHO_COUNT ? first + next * interval :
                                      sent[IPERF_ECHO_COUNT - 1] + IPERF_ECHO_TIMEOUT;
        if (next == IPERF_ECHO_COUNT && echo_ms() >= wake) return 1;
        struct pollfd pollfd = {fd, POLLIN, 0};
        int ready = poll(&pollfd, 1, (int)ceil(fmax(0, wake - echo_ms())));
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) { perror("probe poll"); break; }
        if (ready > 0) {
            uint32_t msg[4];
            ssize_t len = recv(fd, msg, sizeof(msg), 0);
            double received = echo_ms();
            if (len < 0) { perror("probe receive"); break; }
            if (len != 12 || ntohl(msg[0]) != IPERF_ECHO_MAGIC || ntohl(msg[1]) != token) continue;
            uint32_t seq = ntohl(msg[2]);
            if (seq < (uint32_t)next && samples[seq] < 0 &&
                received - sent[seq] <= IPERF_ECHO_TIMEOUT) {
                samples[seq] = received - sent[seq];
                if (notify) notify(samples[seq], (int)seq);
            }
        }
    }
    return 0;
}

struct search_echo {
    pthread_t thread;
    int started, fd, replies;
    double first, interval, p95;
};

static void *
search_sample(void *arg)
{
    struct search_echo *echo = arg;
    double samples[IPERF_ECHO_COUNT];
    if (iperf_echo_sample(echo->fd, echo->first, echo->interval, samples, NULL)) {
        for (int k = 0; k < IPERF_ECHO_COUNT; k++)
            if (samples[k] >= 0)
                samples[echo->replies++] = samples[k];
        if (echo->replies) {
            qsort(samples, echo->replies, sizeof(double), cmp_double);
            echo->p95 = samples[(95 * echo->replies + 99) / 100 - 1];
        }
    }
    close(echo->fd);
    return NULL;
}

/* Use the actual data path, including -B, rather than resolving the host again. */
static void
search_start_echo(struct iperf_test *t)
{
    struct search_echo *echo = t->search_echo;
    struct iperf_stream *sp = SLIST_FIRST(&t->streams);
    struct sockaddr_in local, remote;
    socklen_t len = sizeof(local);
    iperf_on_test_start(t);
    if (!sp || getsockname(sp->socket, (struct sockaddr *)&local, &len) ||
        local.sin_family != AF_INET) return;
    len = sizeof(remote);
    if (getpeername(sp->socket, (struct sockaddr *)&remote, &len) ||
        remote.sin_family != AF_INET) return;
    local.sin_port = 0;
    remote.sin_port = htons(IPERF_ECHO_PORT);
    echo->fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (echo->fd < 0) return;
    /* Spread probes across the measured load, leaving time for late replies. */
    double window = t->duration * 1000.0 - IPERF_ECHO_TIMEOUT;
    echo->first = echo_ms() + t->omit * 1000.0 + window * 0.1;
    echo->interval = window * 0.8 / IPERF_ECHO_COUNT;
    if (bind(echo->fd, (struct sockaddr *)&local, sizeof(local)) ||
        connect(echo->fd, (struct sockaddr *)&remote, sizeof(remote)) ||
        pthread_create(&echo->thread, NULL, search_sample, echo)) {
        close(echo->fd);
        return;
    }
    echo->started = 1;
}

/*
 *   목표 속도 target으로 일반 UDP 시험을 1회 실행하고 결과를 읽는다.
 *   test 구조체는 시험 1회용이라(서버용 iperf_reset_test는 클라이언트 설정까지 지움)
 *   매번 새 test를 만들고 같은 argv로 옵션을 다시 파싱한다.
 *   argc, argv : main()이 받은 명령줄 그대로
 *   c, i : 후보와 회차. iperf 자체 JSON 요약(end.sum_sent / sum_received)에서 읽는다.
 *                  sum_received는 수신 측 값이라 -R이어도 손실 기준이 맞다.
 *   return : 성공 0, 실패 -1 (i_errno 설정)
 */
static int
search_run_once(int argc, char **argv, struct search_cand *c, int i, struct search_view *view)
{
    struct iperf_test *t;
    cJSON *top, *end, *s, *r, *v;
    int rc = -1;
    struct search_echo echo = { .p95 = NAN };

    if ((t = iperf_new_test()) == NULL)
        return -1;
    iperf_defaults(t);
    if (iperf_parse_arguments(t, argc, argv) < 0)
        goto out;

    /* -b는 스트림 하나의 속도이므로, 목표(합계)를 -P 스트림 수로 나눈다 */
    t->settings->rate = (iperf_size_t) (c->target / t->num_streams);
    t->search = 0;
    /* 결과를 JSON으로 받기 위해 켜고, 화면 출력은 callback으로 막는다 */
    t->json_output = 1;
    t->search_view = view;
    t->json_stream = view != NULL || getenv("QOS_EVENTS") != NULL;
    if (t->json_stream) {
        iperf_set_test_json_stream_full_output(t, 1);
        iperf_set_test_stats_interval(t, 0.2);
        iperf_set_test_reporter_interval(t, 0.2);
    }
    iperf_set_test_json_callback(t, search_json_callback);

    if (t->profile && t->profile->rtt_ms) {
        t->search_echo = &echo;
        t->on_test_start = search_start_echo;
    }
    int result = iperf_run_client(t);
    if (echo.started)
        pthread_join(echo.thread, NULL);
    if (result < 0)
        goto out;

    top = cJSON_Parse(t->json_output_string ? t->json_output_string : "");
    end = top ? cJSON_GetObjectItem(top, "end") : NULL;
    s = end ? cJSON_GetObjectItem(end, "sum_sent") : NULL;
    r = end ? cJSON_GetObjectItem(end, "sum_received") : NULL;
    if (s && r && (v = cJSON_GetObjectItem(s, "bits_per_second")) != NULL) {
        c->sent[i] = v->valuedouble;
        if ((v = cJSON_GetObjectItem(r, "bits_per_second")) != NULL) {
            c->received[i] = v->valuedouble;
            if ((v = cJSON_GetObjectItem(r, "lost_percent")) != NULL) {
                c->loss[i] = v->valuedouble;
                rc = 0;
            }
        }
    }
    if (rc == 0 && t->profile) {
        if (!cJSON_IsNumber(cJSON_GetObjectItem(s, "bits_per_second")) ||
            !cJSON_IsNumber(cJSON_GetObjectItem(r, "bits_per_second")) ||
            !cJSON_IsNumber(cJSON_GetObjectItem(r, "lost_percent")))
            rc = -1;
        c->jitter[i] = cJSON_GetNumberValue(cJSON_GetObjectItem(r, "jitter_ms"));
        c->rtt[i] = echo.p95;
        c->replies[i] = echo.replies;
        if (t->bidirectional) {
            cJSON *down = cJSON_GetObjectItem(end, "sum_received_bidir_reverse");
            cJSON *sender = cJSON_GetObjectItem(end, "sum_sent_bidir_reverse");
            c->down[i] = cJSON_GetNumberValue(cJSON_GetObjectItem(down, "bits_per_second"));
            c->down_sent[i] = cJSON_GetNumberValue(cJSON_GetObjectItem(sender, "bits_per_second"));
            c->down_loss[i] = cJSON_GetNumberValue(cJSON_GetObjectItem(down, "lost_percent"));
            c->down_jitter[i] = cJSON_GetNumberValue(cJSON_GetObjectItem(down, "jitter_ms"));
        }
    }
    if (rc == 0) {
        cJSON *start = cJSON_GetObjectItem(top, "start");
        cJSON *conn = cJSON_GetArrayItem(cJSON_GetObjectItem(start, "connected"), 0);
        const char *local = cJSON_GetStringValue(cJSON_GetObjectItem(conn, "local_host"));
        const char *remote = cJSON_GetStringValue(cJSON_GetObjectItem(conn, "remote_host"));
        /* 경로가 달라진 후보는 하나의 측정 계획으로 변환할 수 없다. */
        if (!local || !remote || (i && (strcmp(c->local_host, local) ||
                                        strcmp(c->remote_host, remote)))) {
            c->local_host[0] = c->remote_host[0] = '\0';
        } else {
            snprintf(c->local_host, sizeof(c->local_host), "%s", local);
            snprintf(c->remote_host, sizeof(c->remote_host), "%s", remote);
        }
    }
    if (rc < 0)
        i_errno = IERECVRESULTS;   /* 요약이 없으면 결과 수신 실패로 본다 */
    cJSON_Delete(top);

  out:
    iperf_free_test(t);
    return rc;
}

/*
 *   /proc/stat 첫 줄(전체 CPU 합계)에서 steal 틱과 전체 틱을 읽는다.
 *   steal : 하이퍼바이저가 다른 VM에 CPU를 줘서 이 VM이 기다린 시간
 *   return : 성공 0, 읽을 수 없으면 -1 (리눅스가 아니면 항상 -1 → steal 검사 생략)
 */
static int
search_cpu_ticks(unsigned long long *steal, unsigned long long *total)
{
#ifdef __linux__
    unsigned long long v[8];   /* user nice system idle iowait irq softirq steal */
    FILE *f;
    int n, k;

    if ((f = fopen("/proc/stat", "r")) == NULL)
        return -1;
    n = fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
               &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]);
    fclose(f);
    if (n != 8)
        return -1;
    *steal = v[7];
    for (*total = 0, k = 0; k < 8; k++)
        *total += v[k];
    return 0;
#else
    (void) steal;
    (void) total;
    return -1;
#endif
}

/*
 *   시험 1회를 실행하되, 실패하면 잠시 쉬고 SEARCH_RETRIES번까지 다시 시도한다.
 *   steal에는 시험 구간의 CPU steal 비율(0~1)을 돌려준다.
 *   병목 아래에서 연속으로 연결하면 가끔 연결 단계 오류가 나는데,
 *   탐색 전체를 멈추기보다 그 시험만 다시 하는 편이 낫다.
 *   두 번째 시험부터는 시작 전에 SEARCH_PAUSE_SEC초 쉰다.
 */
static int
search_run_retry(struct iperf_test *test, int argc, char **argv, struct search_cand *c, int i,
                 struct search_view *view)
{
    static int first = 1;
    int attempt, have;
    unsigned long long st0, tot0, st1, tot1;

    for (attempt = 0; ; attempt++) {
        if (!first)
            sleep(SEARCH_PAUSE_SEC);
        first = 0;
        if (view) {
            view->trial = i + 1;
            view->elapsed = 0;
            search_draw(view, attempt ? "RETRY" : "CONNECT", -1);
        }
        /* steal은 대기 시간을 빼고 시험 구간만 잰다 */
        have = (search_cpu_ticks(&st0, &tot0) == 0);
        if (search_run_once(argc, argv, c, i, view) == 0) {
            c->steal[i] = 0;
            if (have && search_cpu_ticks(&st1, &tot1) == 0 && tot1 > tot0)
                c->steal[i] = (double) (st1 - st0) / (double) (tot1 - tot0);
            return 0;
        }
        if (attempt >= SEARCH_RETRIES)
            return -1;
        iperf_err(test, "search trial at %.2f Mbit/s failed (%s), retrying",
                  c->target / 1e6, iperf_strerror(i_errno));
    }
}

static const char *search_reason(const struct search_cand *c);

static int
profile_reason(const struct iperf_test *t, const struct search_cand *c, int i)
{
    const struct search_profile *p = t->profile;
    if (p->rtt_ms) {
        if (100 * c->replies[i] < IPERF_ECHO_MIN_PCT * IPERF_ECHO_COUNT || !isfinite(c->rtt[i]))
            return REASON_ECHO;
        if (c->rtt[i] > p->rtt_ms || (p->strict_rtt && c->rtt[i] == p->rtt_ms))
            return REASON_RTT;
    }
    if (t->bidirectional) {
        if (!isfinite(c->down_sent[i]) || !isfinite(c->down[i]) ||
            !isfinite(c->down_loss[i]) || !isfinite(c->down_jitter[i]) ||
            !isfinite(c->jitter[i]))
            return REASON_DATA;
        if (c->down_loss[i] > t->max_loss)
            return REASON_DOWN_LOSS;
        if (c->down[i] < c->down_sent[i] * (1 - c->down_loss[i]/100) * (1 - SEARCH_RATE_TOL))
            return REASON_DOWN_RATE;
        if (fmax(c->jitter[i], c->down_jitter[i]) > p->jitter_ms)
            return REASON_JITTER;
    }
    if (p->min_up && c->received[i] < p->min_up)
        return REASON_UP;
    if (p->min_down && (t->reverse ? c->received[i] : c->down[i]) < p->min_down)
        return REASON_DOWN;
    return REASON_NONE;
}

static const char *
profile_direction(const struct iperf_test *t)
{
    return t->bidirectional ? "up+down" : t->reverse ? "down" : "up";
}

static void
profile_summary(const struct iperf_test *t, char *buf, size_t size)
{
    const struct search_profile *p = t->profile;
    if (t->bidirectional)
        snprintf(buf, size, "%s up/down >=%g/%gM  RTT95 <=%gms  jitter <=%gms",
                 p->name, p->min_up/1e6, p->min_down/1e6, p->rtt_ms, p->jitter_ms);
    else if (t->reverse)
        snprintf(buf, size, "%s down >=%gM  RTT95 <%gms", p->name, p->min_down/1e6, p->rtt_ms);
    else
        snprintf(buf, size, "%s up >=%gM (YouTube H.264 1080p60)", p->name, p->min_up/1e6);
}

/*
 *   후보 c->target을 최대 SEARCH_RUNS회 시험하고 판정한다.
 *   FAIL·HOLD가 나오면 나머지 시험은 판정을 바꾸지 못하므로 바로 멈춘다.
 */
static int
search_test_cand(struct iperf_test *test, int argc, char **argv, struct search_cand *c,
                 struct search_view *view)
{
    int i, s;

    if (search_progress(test, c, 0) < 0)
        return -1;
    if (view)
        view->current = c;
    c->verdict = VERDICT_PASS;
    for (i = 0; i < SEARCH_RUNS; i++) {
        /* steal이 높았던 시험은 결과를 버리고 SEARCH_STEAL_RETRIES번까지 다시 한다 */
        for (s = 0; ; s++) {
            if (search_run_retry(test, argc, argv, c, i, view) < 0)
                return -1;
            if (c->steal[i] <= SEARCH_STEAL_MAX || s >= SEARCH_STEAL_RETRIES)
                break;
            if (view)
                search_draw(view, "STEAL", -1);
            else if (!test->json_output)
                iperf_printf(test, "target %7.2f Mbit/s  %d/%d  CPU steal %.1f%% > %d%%, repeating\n",
                             c->target / 1e6, i + 1, SEARCH_RUNS, c->steal[i] * 100,
                             (int) (SEARCH_STEAL_MAX * 100));
        }
        c->runs = i + 1;
        if (!test->json_output && !view)
            iperf_printf(test, "target %7.2f Mbit/s  %d/%d  sent %7.2f  received %7.2f  loss %.2f%%\n",
                         c->target / 1e6, i + 1, SEARCH_RUNS,
                         c->sent[i] / 1e6, c->received[i] / 1e6, c->loss[i]);
        if (test->profile && !test->json_output && !view && test->profile->rtt_ms) {
            iperf_printf(test, "  Echo %d/%d  RTT p95 %.3f ms\n",
                         c->replies[i], IPERF_ECHO_COUNT, c->rtt[i]);
            if (test->bidirectional)
                iperf_printf(test, "  down %.3f Mbps  loss %.3f%%  jitter up/down %.3f/%.3f ms\n",
                             c->down[i]/1e6, c->down_loss[i], c->jitter[i], c->down_jitter[i]);
        }
        if (c->sent[i] < c->target * (1 - SEARCH_RATE_TOL) ||
            c->sent[i] > c->target * (1 + SEARCH_RATE_TOL)) {
            c->verdict = VERDICT_HOLD;
            break;
        }
        if (c->steal[i] > SEARCH_STEAL_MAX) {
            c->verdict = VERDICT_HOLD;
            c->reason = REASON_STEAL;
            break;
        }
        if (test->bidirectional && isfinite(c->down_sent[i]) &&
            fabs(c->down_sent[i] - c->target) > SEARCH_RATE_TOL * c->target) {
            c->verdict = VERDICT_HOLD;
            break;
        }
        if (test->max_loss >= 0 && c->loss[i] > test->max_loss) {
            c->verdict = VERDICT_FAIL;
            c->reason = REASON_LOSS;
            break;
        }
        /*
         *   수신률 검사: 손실이 p%면 수신은 송신 × (1 − p/100) 근처여야 정상.
         *   그보다 5% 넘게 모자라면, 버려지지 않은 초과분이 병목 큐에 쌓여
         *   늦게 도착했다는 뜻이다 (짧은 시험에서 손실 0%로 보이는 오판정 방지).
         */
        if (c->received[i] < c->sent[i] * (1 - c->loss[i] / 100) * (1 - SEARCH_RATE_TOL)) {
            c->verdict = VERDICT_FAIL;
            c->reason = REASON_RATE;
            break;
        }
        if (test->profile && (c->reason = profile_reason(test, c, i)) != REASON_NONE) {
            c->verdict = c->reason == REASON_ECHO || c->reason == REASON_DATA ?
                         VERDICT_HOLD : VERDICT_FAIL;
            break;
        }
        if (view && i + 1 < SEARCH_RUNS)
            search_draw(view, "WAIT", -1);
    }
    if (c->verdict == VERDICT_PASS)
        c->median = median3(c->received, c->runs);
    if (search_progress(test, c, 1) < 0)
        return -1;

    if (view) {
        view->completed++;
        search_draw(view, search_verdict[c->verdict], -1);
    } else if (!test->json_output) {
        if (c->verdict == VERDICT_PASS)
            iperf_printf(test, "  PASS  median received %.2f Mbit/s\n", c->median / 1e6);
        else if (test->profile)
            iperf_printf(test, "  %s  %s\n", search_verdict[c->verdict], search_reason(c));
        else if (c->reason == REASON_LOSS)
            iperf_printf(test, "  FAIL  loss %.2f%% > %g%% (loss)\n", c->loss[c->runs - 1], test->max_loss);
        else if (c->reason == REASON_RATE)
            iperf_printf(test, "  FAIL  received %.2f Mbit/s, below sent minus loss by more than %d%% (rate)\n",
                         c->received[c->runs - 1] / 1e6, (int) (SEARCH_RATE_TOL * 100));
        else if (c->reason == REASON_STEAL)
            iperf_printf(test, "  HOLD  CPU steal %.1f%% > %d%% in every attempt (steal)\n",
                         c->steal[c->runs - 1] * 100, (int) (SEARCH_STEAL_MAX * 100));
        else
            iperf_printf(test, "  HOLD  sent rate not within %d%% of target\n", (int) (SEARCH_RATE_TOL * 100));
        iflush(test);
    }
    return 0;
}

/* One cell per block. Insert the loss limit between cells so it never
 * hides a sample, including at a 0% limit. */
enum {
    SEARCH_BAR_WIDTH = 14,
    SEARCH_BAR_SIZE = SEARCH_BAR_WIDTH * (sizeof("█") - 1) + 2
};

static int
search_cells(double value, double scale)
{
    if (!(value > 0) || !(scale > 0))
        return 0;
    if (value >= scale)
        return SEARCH_BAR_WIDTH;
    return (int) (value / scale * SEARCH_BAR_WIDTH + 0.5);
}

static void
search_bar(char *out, int filled, int limit)
{
    int i;
    for (i = 0; i <= SEARCH_BAR_WIDTH; ++i) {
        if (i == limit)
            *out++ = '|';
        if (i < SEARCH_BAR_WIDTH) {
            if (i < filled) {
                memcpy(out, "█", sizeof("█") - 1);
                out += sizeof("█") - 1;
            } else
                *out++ = '.';
        }
    }
    *out = '\0';
}

/* Only completed candidates have final verdicts and medians. */
static void
search_print_chart(struct iperf_test *test, const struct search_cand *c, int n, int best)
{
    static const char *colors[] = { "\033[32m", "\033[31m", "\033[33m" };
    const char *term = getenv("TERM");
    int color = !getenv("NO_COLOR") && term && strcmp(term, "dumb");
    const char *reset = color ? "\033[0m" : "";
    double peak[SEARCH_MAX_CANDS] = {0};
    double scale = test->max_loss;
    char loss_label[32];
    int i, k, limit;

    for (i = 0; i < n; ++i) {
        for (k = 0; k < c[i].runs; ++k)
            if (c[i].loss[k] > peak[i])
                peak[i] = c[i].loss[k];
        if (peak[i] > scale)
            scale = peak[i];
    }
    limit = search_cells(test->max_loss, scale);
    snprintf(loss_label, sizeof(loss_label), "Loss (0-%g%%)", scale);
    iperf_printf(test, "\nUDP search   %d B   cap %g Mbps   | loss limit %g%%   * selected\n",
                 test->settings->blksize, test->max_bitrate / 1e6, test->max_loss);
    iperf_printf(test, " #    Target        RX  RX (Mbps)       Max loss  %-15s  Result\n",
                 loss_label);
    for (i = 0; i < n; ++i) {
        char rx_bar[SEARCH_BAR_SIZE], loss_bar[SEARCH_BAR_SIZE];
        double rx = c[i].verdict == VERDICT_PASS ? c[i].median : c[i].received[c[i].runs - 1];
        const char *status = color ? colors[c[i].verdict] : "";
        search_bar(rx_bar, search_cells(rx, test->max_bitrate), -1);
        search_bar(loss_bar, search_cells(peak[i], scale), limit);
        iperf_printf(test, "%2d %9.3f %9.3f  %s%s%s %8.3f%%  %s%s%s  %s%s%s%s\n",
                     i + 1, c[i].target / 1e6, rx / 1e6,
                     color ? "\033[36m" : "", rx_bar, reset, peak[i],
                     status, loss_bar, reset, status, search_verdict[c[i].verdict], reset,
                     i == best ? " *" : "");
    }
    iperf_printf(test, "RX = median for PASS, last trial for FAIL/HOLD.\n\n");
}

static int
search_best(const struct search_cand *c, int n)
{
    int i, best = -1;
    for (i = 0; i < n; i++)
        if (c[i].verdict == VERDICT_PASS && (best < 0 || c[i].median > c[best].median))
            best = i;
    return best;
}

static const char *
search_reason(const struct search_cand *c)
{
    if (c->verdict == VERDICT_PASS) return "";
    if (c->reason == REASON_LOSS) return "loss > limit";
    if (c->reason == REASON_RATE) return "RX too low";
    if (c->reason == REASON_STEAL) return "CPU steal";
    if (c->reason == REASON_ECHO) return "echo missing";
    if (c->reason == REASON_RTT) return "RTT p95";
    if (c->reason == REASON_JITTER) return "jitter";
    if (c->reason == REASON_UP) return "upload low";
    if (c->reason == REASON_DOWN) return "download low";
    if (c->reason == REASON_DATA) return "missing data";
    if (c->reason == REASON_DOWN_LOSS) return "down loss";
    if (c->reason == REASON_DOWN_RATE) return "down RX low";
    return "TX deviation";
}

/* Only committed trials count, including during a retry. */
static void
search_trials(const struct search_view *view, int cols, int available, int best, int color)
{
    static const char *colors[] = { "\033[32m", "\033[31m", "\033[33m" };
    FILE *out = view->test->outfile;
    int n = (int)(view->current - view->candidates) + 1;
    int detail = cols >= 80, bars = cols >= 100;
    int i, k, first = n >= available ? n - available + 1 : 0;
    double scale = fmax(0, view->test->max_loss);

    if (available < 2 || cols < 40) return;
    if (bars) {
        for (i = 0; i < n; ++i)
            for (k = 0; k < view->candidates[i].runs; ++k)
                scale = fmax(scale, view->candidates[i].loss[k]);
    }
    fputs(" #   Target", out);
    if (detail) fputs("       RX1       RX2       RX3    Median  MaxLoss", out);
    if (cols >= 116) fputs("  RX / cap      ", out);
    if (bars) {
        char label[32];
        snprintf(label, sizeof(label), "Loss (0-%g%%)", scale);
        fprintf(out, "  %-15s", label);
    }
    fputs("  Result / reason\033[K\n", out);
    for (i = first; i < n; ++i) {
        const struct search_cand *item = &view->candidates[i];
        int done = i < view->completed;
        double loss = 0;
        fprintf(out, "%2d %8.3f", i + 1, item->target / 1e6);
        if (detail) {
            for (k = 0; k < SEARCH_RUNS; ++k) {
                if (k < item->runs) {
                    fprintf(out, " %9.3f", item->received[k] / 1e6);
                    loss = fmax(loss, item->loss[k]);
                } else fputs("        --", out);
            }
            if (done && item->verdict == VERDICT_PASS)
                fprintf(out, " %9.3f", item->median / 1e6);
            else fputs("        --", out);
            if (item->runs) fprintf(out, " %7.3f%%", loss);
            else fputs("       --", out);
            if (bars) {
                char bar[SEARCH_BAR_SIZE];
                if (cols >= 116) {
                    double rx = done && item->verdict == VERDICT_PASS ? item->median :
                        (item->runs ? item->received[item->runs - 1] : 0);
                    search_bar(bar, search_cells(rx, view->test->max_bitrate), -1);
                    fprintf(out, "  %s", bar);
                }
                search_bar(bar, search_cells(loss, scale), view->test->max_loss < 0 ? -1 : search_cells(view->test->max_loss, scale));
                fprintf(out, "  %s", bar);
            }
        }
        if (done)
            fprintf(out, "  %s%s%s%s %s", color ? colors[item->verdict] : "",
                    search_verdict[item->verdict], color ? "\033[0m" : "",
                    i == best ? " *" : "", search_reason(item));
        else
            fprintf(out, "  %d/%d complete", item->runs, SEARCH_RUNS);
        fputs("\033[K\n", out);
    }
}

/* Redraw in place. Never change the cursor visibility or terminal mode,
 * so interrupting a test requires no terminal cleanup. */
static void
search_draw(struct search_view *view, const char *status, int best)
{
    static const char *blocks[] = {" ", "▁", "▂", "▃", "▄", "▅", "▆", "▇", "█"};
    struct iperf_test *test = view->test;
    const struct search_cand *c = view->current;
    const struct search_cand *last = c->runs ? c : (c > view->candidates ? c - 1 : NULL);
    FILE *out = test->outfile;
    struct winsize size = {0};
    int cols = 80, rows = 24, width, height, start, x, y;
    int color = !getenv("NO_COLOR");
    int index = (int)(c - view->candidates);
    int leader = search_best(view->candidates, view->completed);
    double peak = 0, low, high, padding;

    if (ioctl(fileno(out), TIOCGWINSZ, &size) == 0) {
        if (size.ws_col) cols = size.ws_col;
        if (size.ws_row) rows = size.ws_row;
    }
    width = cols > SEARCH_HISTORY + 12 ? SEARCH_HISTORY : cols - 12;
    if (width < 1) width = 1;
    height = rows >= 24 ? 5 : rows >= 16 ? 3 : 1;
    start = view->count > width ? view->count - width : 0;
    low = view->count ? view->rate[start] : 0;
    for (x = start; x < view->count; ++x) {
        peak = fmax(peak, view->rate[x]);
        low = fmin(low, view->rate[x]);
    }
    /* Label both bounds. A small margin keeps a steady stream visible
     * without magnifying sub-percent fluctuations to the full height. */
    padding = fmax(peak * 0.005, (peak - low) * 0.08);
    low = height == 1 ? 0 : fmax(0, low - padding);
    high = peak + padding;

    fprintf(out, "\033[H%s%-7s%s  #%d  %.3f Mbps  Trial %d/%d",
            color ? "\033[1;36m" : "", status, color ? "\033[0m" : "",
            (int)(c - view->candidates) + 1, c->target / 1e6, view->trial, SEARCH_RUNS);
    if (test->profile && cols >= 72) {
        if (test->max_loss >= 0) fprintf(out, "  loss <=%g%%", test->max_loss);
        fprintf(out, "  %d B", test->settings->blksize);
    } else if (cols >= 72 && isfinite(view->elapsed))
        fprintf(out, "  %.1fs   max loss %g%%   %d B", view->elapsed, test->max_loss,
                test->settings->blksize);
    fputs("\033[K\n", out);
    if (!strcmp(status, "DONE")) fputs("Finished", out);
    else if (index < 4) fprintf(out, "Sweep %d/4", index + 1);
    else fprintf(out, "Refine #%d", index - 3);
    if (cols >= 72) fprintf(out, "  %d complete", view->completed);
    if (leader >= 0) {
        const struct search_cand *pick = &view->candidates[leader];
        fprintf(out, "  Best #%d %.3f Mbps", leader + 1, pick->target / 1e6);
        if (cols >= 72) fprintf(out, "  RX median %.3f Mbps", pick->median / 1e6);
    } else fputs("  Best --", out);
    fprintf(out, "\033[K\n%s / 0.2s   ", test->reverse ? "RX" : "TX");
    if (view->count && view->elapsed != 0)
        fprintf(out, "%.3f Mbps", view->rate[view->count - 1]);
    else
        fputs("--", out);
    if (cols >= 72)
        fprintf(out, "    peak %.3f Mbps    auto scale", peak);
    fputs("\033[K\n", out);
    for (y = height - 1; y >= 0; --y) {
        if (y == height - 1) fprintf(out, "%8.5g ", high);
        else if (y == 0) fprintf(out, "%8.5g ", low);
        else fputs("         ", out);
        fputs(color ? "│\033[36m" : "│", out);
        for (x = start; x < start + width; ++x) {
            int level = x < view->count && high > low ?
                (int)ceil((view->rate[x] - low) / (high - low) * 8 * height) - 8 * y : 0;
            fputs(blocks[level < 0 ? 0 : level > 8 ? 8 : level], out);
        }
        fputs(color ? "\033[0m│\033[K\n" : "│\033[K\n", out);
    }
    /* Forward UDP reports remote RX/loss only at the end of each trial. */
    if (last) {
        int k = last->runs - 1;
        fprintf(out, "Last #%d.%d  RX %.3f Mbps  loss %.3f%%",
                (int)(last - view->candidates) + 1, last->runs,
                last->received[k] / 1e6, last->loss[k]);
    } else
        fputs("Waiting for first trial result", out);
    fputs("\033[K\n", out);
    if (test->profile && cols >= 72) {
        char summary[128];
        profile_summary(test, summary, sizeof(summary));
        fprintf(out, "%s\033[K\n", summary);
        if (last && test->profile->rtt_ms) {
            int k = last->runs - 1;
            fprintf(out, "RTT95 %.2fms (%d/%d)", last->rtt[k], last->replies[k], IPERF_ECHO_COUNT);
            if (test->bidirectional)
                fprintf(out, " down %.2fM loss %.2f%% Jmax %.2fms", last->down[k]/1e6,
                        last->down_loss[k], fmax(last->jitter[k], last->down_jitter[k]));
            fputs("\033[K\n", out);
        }
    }
    search_trials(view, cols, rows - height - 5 - (test->profile ? 2 : 0) - (!strcmp(status, "DONE") ? 4 : 0),
                  best, color);
    fputs("\033[J", out);
    fflush(out);
}

/* Keep the evidence and suggested experiment identical in text and JSON. */
static void
profile_note(cJSON *notes, const char *code, int index,
             const char *finding, const char *action)
{
    if (notes) {
        cJSON *note = cJSON_CreateObject();
        cJSON_AddStringToObject(note, "code", code);
        if (index >= 0)
            cJSON_AddNumberToObject(note, "candidate", index + 1);
        cJSON_AddStringToObject(note, "finding", finding);
        cJSON_AddStringToObject(note, "action", action);
        cJSON_AddItemToArray(notes, note);
    }
}

static void
profile_guidance(struct iperf_test *t, const struct search_cand *c, int n,
                 int best, cJSON *json)
{
    const struct search_profile *p = t->profile;
    const double minimum = fmax(p->min_up, p->min_down);
    cJSON *notes = cJSON_AddArrayToObject(json, "recommendations");
    char finding[192];
    int held = 0, highest = 0;

    for (int i = 0; i < n; i++) {
        if (c[i].verdict == VERDICT_HOLD) held++;
        if (c[i].target > c[highest].target) highest = i;
    }
    const char *status = best >= 0 ? "PASS" : held ? "HOLD" : "NO_PASS";
    cJSON_AddStringToObject(json, "status", status);

    if (best >= 0) {
        snprintf(finding, sizeof(finding), "%.3f Mbps per direction passed all %d trials.",
                 c[best].target / 1e6, c[best].runs);
        profile_note(notes, "qualified", best, finding,
                     t->reverse ? "Check the same connection with GeForce NOW's network test." :
                     t->bidirectional ? "Verify both directions during a Zoom test call with video on." :
                     "Check upload headroom for audio and overhead before trying 17 Mbps video.");
    } else if (t->max_bitrate < minimum) {
        snprintf(finding, sizeof(finding), "Search cap %g Mbps is below the %g Mbps requirement.",
                 t->max_bitrate / 1e6, minimum / 1e6);
        profile_note(notes, "cap_low", -1, finding,
                     "Raise --max-bitrate above the requirement and repeat the test.");
    }

    /* Report one example per cause. Ignore low sweep steps that a higher
     * candidate cleared, and keep HOLD separate from network failures. */
    int example[REASON_COUNT];
    for (int r = 0; r < REASON_COUNT; r++) example[r] = -1;
    for (int i = 0; i < n; i++) {
        const struct search_cand *a = &c[i];
        int r = a->reason, prev = example[r];
        int low = r == REASON_UP || r == REASON_DOWN;
        if (a->verdict == VERDICT_PASS || !a->runs) continue;
        if (low && (best >= 0 || t->max_bitrate < minimum ||
                    (a->target < minimum && i != highest))) continue;
        if (best >= 0 && a->verdict == VERDICT_FAIL && a->target <= c[best].target)
            continue;
        if (prev < 0 || (low ? a->target > c[prev].target : a->target < c[prev].target))
            example[r] = i;
    }
    for (int reason = 0; reason < REASON_COUNT; reason++) {
        int i = example[reason];
        if (i < 0) continue;
        const struct search_cand *a = &c[i];
        int k = a->runs - 1;
        const char *code, *action;
        switch (reason) {
        case REASON_RTT:
            code = "rtt";
            snprintf(finding, sizeof(finding), "RTT p95 %.3f ms (need %s%g ms).",
                     a->rtt[k], p->strict_rtt ? "<" : "<=", p->rtt_ms);
            action = "Pause other transfers and compare RTT at the same load over Ethernet.";
            break;
        case REASON_JITTER:
            code = "jitter";
            snprintf(finding, sizeof(finding), "Jitter up/down %.3f/%.3f ms (limit %g ms).",
                     a->jitter[k], a->down_jitter[k], p->jitter_ms);
            action = "Pause background uploads and repeat the bidirectional test.";
            break;
        case REASON_LOSS:
        case REASON_DOWN_LOSS:
            code = "loss";
            snprintf(finding, sizeof(finding), "%s loss %.4f%% (limit %g%%).",
                     t->reverse || reason == REASON_DOWN_LOSS ? "Download" : "Upload",
                     reason == REASON_DOWN_LOSS ? a->down_loss[k] : a->loss[k], t->max_loss);
            action = "Compare loss at a lower load and on a wired connection.";
            break;
        case REASON_UP:
        case REASON_DOWN:
            code = reason == REASON_UP ? "upload" : "download";
            snprintf(finding, sizeof(finding), "%s %.4f Mbps (need >=%g Mbps).",
                     reason == REASON_UP ? "Upload" : "Download",
                     (reason == REASON_DOWN && t->bidirectional ? a->down[k] : a->received[k])/1e6,
                     (reason == REASON_UP ? p->min_up : p->min_down)/1e6);
            action = t->reverse ? "Pause downloads and try a lower cloud gaming resolution." :
                     t->bidirectional ? "Pause other transfers and retest. Try a lower Zoom video resolution." :
                     "Pause other uploads or lower the encoder resolution and bitrate.";
            break;
        case REASON_RATE:
        case REASON_DOWN_RATE:
            code = "delivery";
            snprintf(finding, sizeof(finding), "%s delivery below the loss-adjusted rate.",
                     t->reverse || reason == REASON_DOWN_RATE ? "Download" : "Upload");
            action = "Repeat with a longer -t and compare sender and receiver rates.";
            break;
        case REASON_ECHO:
            code = "echo";
            snprintf(finding, sizeof(finding), "Echo replies %d/%d (need at least %d%%).",
                     a->replies[k], IPERF_ECHO_COUNT, IPERF_ECHO_MIN_PCT);
            action = "Check UDP 5202 and run qos echo SERVER_IPV4 CLIENT_IPV4 on the server.";
            break;
        case REASON_STEAL:
            code = "cpu";
            snprintf(finding, sizeof(finding), "CPU steal %.2f%% after retries.", a->steal[k]*100);
            action = "Repeat on a less busy VM before judging network quality.";
            break;
        case REASON_DATA:
            code = "missing_data";
            snprintf(finding, sizeof(finding), "Incomplete bidirectional statistics.");
            action = "Check both iperf3 versions and repeat with -J.";
            break;
        default:
            code = "sender";
            snprintf(finding, sizeof(finding), "Sender missed the %.3f Mbps target.", a->target/1e6);
            action = "Check sender CPU load and pacing before repeating the test.";
        }
        char evidence[256];
        snprintf(evidence, sizeof(evidence), "%s at %.3f Mbps, trial %d: %s",
                 search_verdict[a->verdict], a->target/1e6, k+1, finding);
        profile_note(notes, code, i, evidence, action);
    }
}

static double
report_peak(const double *values, int n)
{
    double peak = values[0];
    for (int i = 1; i < n; i++)
        peak = fmax(peak, values[i]);
    return peak;
}

enum report_rule { AT_LEAST, AT_MOST, BELOW };

static void
report_metric(struct iperf_test *t, const char *label, double value,
              const char *unit, enum report_rule rule, double limit)
{
    char text[48], required[48];
    int pass = rule == AT_LEAST ? value >= limit :
               rule == BELOW ? value < limit : value <= limit;
    snprintf(required, sizeof(required), "%s%g %s",
             rule == AT_LEAST ? ">=" : rule == BELOW ? "<" : "<=", limit, unit);
    if (isfinite(value))
        snprintf(text, sizeof(text), "%.3f %s", value, unit);
    else
        snprintf(text, sizeof(text), "--");
    iperf_printf(t, "%-18s%-16s%-15s%s\n", label, text, required,
                 !isfinite(value) ? "HOLD" : pass ? "PASS" : "FAIL");
}

static int
report_loopback(const char *host)
{
    struct in_addr v4;
    struct in6_addr v6;
    if (!host) return 0;
    if (inet_pton(AF_INET, host, &v4) == 1)
        return (ntohl(v4.s_addr) >> 24) == 127;
    if (inet_pton(AF_INET6, host, &v6) == 1)
        return IN6_IS_ADDR_LOOPBACK(&v6) ||
               (IN6_IS_ADDR_V4MAPPED(&v6) && v6.s6_addr[12] == 127);
    return !strcmp(host, "localhost");
}

static void
report_settings(struct iperf_test *t, int passed, int uncertain, double upload)
{
    iperf_printf(t, "\n[Recommended Settings]\n");
    if (uncertain) {
        iperf_printf(t, "- Repeat the test before choosing a quality setting.\n");
    } else if (t->bidirectional) {
        iperf_printf(t, "- Video Quality     : %s\n",
                     passed ? "Full HD (1080p), if available" : "Try a call with HD off");
    } else if (t->reverse) {
        if (passed)
            iperf_printf(t, "- Resolution        : 1920 x 1080\n- Frame Rate        : 60 FPS\n");
        else
            iperf_printf(t, "- Try automatic quality and repeat the in-app test.\n");
    } else if (passed || (upload >= 8e6 && upload < t->profile->min_up)) {
        if (!passed)
            iperf_printf(t, "- Lower-quality option to test (not verified)\n");
        iperf_printf(t, "- Resolution        : %s\n- Frame Rate        : 60 FPS\n"
                        "- Video Bitrate     : %s Kbps\n- Video Codec       : H.264\n",
                     passed ? "1920 x 1080" : "1280 x 720", passed ? "17,000" : "8,000");
    } else {
        iperf_printf(t, "- Retest at a lower bitrate before streaming live.\n");
    }
}

/* Use one candidate throughout. For a failed search show the trial that
 * stopped the highest tested load, never a mixture of unrelated trials. */
static void
profile_report(struct iperf_test *t, const struct search_cand *c, int n, int best, int at_max)
{
    const struct search_profile *p = t->profile;
    const char *line = "======================================================";
    const char *name = t->reverse ? "Gaming" : t->bidirectional ? "Meeting" : "Streaming";
    const char *service = t->reverse ? "NVIDIA GeForce NOW" : t->bidirectional ? "Zoom" : "YouTube Live";
    cJSON *summary = cJSON_CreateObject(), *note;
    if (!summary) return;
    profile_guidance(t, c, n, best, summary);
    cJSON *notes = cJSON_GetObjectItem(summary, "recommendations");
    int idx = best;
    if (idx < 0) {
        idx = 0;
        for (int i = 1; i < n; i++)
            if (c[i].target > c[idx].target) idx = i;
    }
    const struct search_cand *a = &c[idx];
    int k = a->runs - 1;
    const char *status = cJSON_GetStringValue(cJSON_GetObjectItem(summary, "status"));
    int held = status && !strcmp(status, "HOLD");
    int capped = t->max_bitrate < fmax(p->min_up, p->min_down);
    const char *result = best >= 0 ? "SUITABLE" : held || capped ? "INCONCLUSIVE" : "UNSUITABLE";
    double rx = best >= 0 ? a->median : a->received[k];
    double down = t->reverse ? rx : best >= 0 ? median3(a->down, a->runs) : a->down[k];
    double rtt = best >= 0 ? report_peak(a->rtt, a->runs) : a->rtt[k];
    int valid = best >= 0 || 100 * a->replies[k] >= IPERF_ECHO_MIN_PCT * IPERF_ECHO_COUNT;
    const char *quality = t->reverse ? "1080p / 60 FPS" :
                          t->bidirectional ? "1080p HD" : "1080p / 60 FPS / H.264";
    const char *host = a->remote_host[0] ? a->remote_host : t->server_hostname;
    int local = report_loopback(host);
    int uncertain = best < 0 && (held || capped);
    iperf_printf(t, "\n%s\n              NETWORK PERFORMANCE REPORT\n%s\n\n", line, line);
    iperf_printf(t, "%-21s%s\n%-21s%s\n%-21s%s\n", "Profile", name, "Service", service,
                 "Target Quality", quality);
    iperf_printf(t, "%-21s%s%s\n", "Test Server", host ? host : "Unknown",
                 local ? " (loopback)" : "");
    iperf_printf(t, "\n[Performance]\n%-18s%-16s%-15s%s\n", "", "Measured", "Required", "Status");
    if (p->min_up)
        report_metric(t, "Upload", rx / 1e6, "Mbps", AT_LEAST, p->min_up / 1e6);
    if (p->min_down)
        report_metric(t, "Download", down / 1e6, "Mbps", AT_LEAST, p->min_down / 1e6);
    if (p->rtt_ms)
        report_metric(t, "RTT p95", valid ? rtt : NAN, "ms",
                      p->strict_rtt ? BELOW : AT_MOST, p->rtt_ms);
    if (p->jitter_ms) {
        double up = best >= 0 ? report_peak(a->jitter, a->runs) : a->jitter[k];
        double dn = best >= 0 ? report_peak(a->down_jitter, a->runs) : a->down_jitter[k];
        report_metric(t, "Upload jitter", up, "ms", AT_MOST, p->jitter_ms);
        report_metric(t, "Download jitter", dn, "ms", AT_MOST, p->jitter_ms);
    }
    if (t->max_loss >= 0) {
        double loss = best >= 0 ? report_peak(a->loss, a->runs) : a->loss[k];
        report_metric(t, t->reverse ? "Download loss" : "Upload loss", loss, "%", AT_MOST, t->max_loss);
        if (t->bidirectional) {
            loss = best >= 0 ? report_peak(a->down_loss, a->runs) : a->down_loss[k];
            report_metric(t, "Download loss", loss, "%", AT_MOST, t->max_loss);
        }
    }
    iperf_printf(t, "\n%-21s%s\n\n[Analysis]\n", "Overall Result", result);
    if (local)
        iperf_printf(t, "- Local test only. Internet performance was not measured.\n");
    if (best >= 0) {
        iperf_printf(t, "- The tested path met the %s targets for %s.\n", service, quality);
        if (!t->reverse && !t->bidirectional)
            iperf_printf(t, "- Median upload was %.2fx the recommended video bitrate.\n", rx / p->min_up);
        else {
            if (p->min_up)
                iperf_printf(t, "- Upload margin above the minimum: %.3f Mbps.\n", (rx-p->min_up)/1e6);
            iperf_printf(t, "- Download margin above the minimum: %.3f Mbps.\n", (down-p->min_down)/1e6);
            iperf_printf(t, "- RTT p95 margin at the worst trial: %.3f ms.\n", p->rtt_ms-rtt);
        }
        if (!at_max || a->target != t->max_bitrate)
            iperf_printf(t, "- The selected test load was %.3f Mbps%s (candidate #%d).\n",
                         a->target/1e6, t->bidirectional ? " per direction" : "", idx+1);
    } else {
        iperf_printf(t, "- Showing the highest tested load, %.3f Mbps (trial %d).\n",
                     a->target/1e6, a->runs);
        if (!uncertain && p->min_up && rx < p->min_up)
            iperf_printf(t, "- Upload fell short by %.3f Mbps.\n", (p->min_up-rx)/1e6);
        if (!uncertain && p->min_down && down < p->min_down)
            iperf_printf(t, "- Download fell short by %.3f Mbps.\n", (p->min_down-down)/1e6);
        if (p->rtt_ms && valid && rtt > p->rtt_ms)
            iperf_printf(t, "- RTT p95 exceeds the %g ms limit by %.3f ms.\n", p->rtt_ms, rtt-p->rtt_ms);
    }
    if (at_max)
        iperf_printf(t, "- All %d trials at the %g Mbps cap passed. Capacity may be higher.\n",
                     SEARCH_RUNS, t->max_bitrate/1e6);
    cJSON_ArrayForEach(note, notes) {
        const char *code = cJSON_GetStringValue(cJSON_GetObjectItem(note, "code"));
        const char *finding = cJSON_GetStringValue(cJSON_GetObjectItem(note, "finding"));
        if (code && finding && strcmp(code, "qualified") &&
            !(valid && rtt > p->rtt_ms && !strcmp(code, "rtt") &&
              cJSON_GetNumberValue(cJSON_GetObjectItem(note, "candidate")) == idx + 1))
            iperf_printf(t, "- %s\n", finding);
    }
    report_settings(t, best >= 0, uncertain, rx);
    iperf_printf(t, "\n[Recommendation]\n");
    if (local)
        iperf_printf(t, "- Retest with a remote server before using these settings.\n");
    if (best >= 0 && !t->reverse && !t->bidirectional)
        iperf_printf(t, "- Use the video bitrate above, not the test load.\n"
                        "- Other devices sharing the connection can affect stability.\n");
    cJSON_ArrayForEach(note, notes) {
        const char *action = cJSON_GetStringValue(cJSON_GetObjectItem(note, "action"));
        if (action) iperf_printf(t, "- %s\n", action);
    }
    if (p->rtt_ms && valid && (rtt > p->rtt_ms || (p->strict_rtt && rtt == p->rtt_ms))) {
        iperf_printf(t, "- Check router QoS settings.\n- Compare with a closer test server.\n");
    }
    iperf_printf(t, "%s\n", line);
    cJSON_Delete(summary);
}

/*
 *   -J일 때 최종 결과를 하나의 JSON 객체로 출력
 *   at_max : 100% 후보까지 합격했으면 1 (max_bitrate_reached로 출력)
 */
static void
search_print_json(struct iperf_test *test, struct search_cand *c, int n, int best, int at_max)
{
    cJSON *top = cJSON_CreateObject(), *srch = cJSON_CreateObject();
    cJSON *cands = cJSON_CreateArray();
    char *str;
    int i, k;

    if (test->profile) {
        const struct search_profile *p = test->profile;
        cJSON_AddStringToObject(srch, "profile", p->name);
        cJSON_AddStringToObject(srch, "direction", profile_direction(test));
        profile_guidance(test, c, n, best, srch);
        if (p->min_up) cJSON_AddNumberToObject(srch, "min_upload_bps", p->min_up);
        if (p->min_down) cJSON_AddNumberToObject(srch, "min_download_bps", p->min_down);
        if (p->rtt_ms) {
            cJSON_AddNumberToObject(srch, "max_rtt_p95_ms", p->rtt_ms);
            cJSON_AddBoolToObject(srch, "strict_rtt", p->strict_rtt);
            cJSON_AddNumberToObject(srch, "echo_requests", IPERF_ECHO_COUNT);
        }
        if (p->jitter_ms) cJSON_AddNumberToObject(srch, "max_jitter_ms", p->jitter_ms);
    }
    if (test->max_loss >= 0)
        cJSON_AddNumberToObject(srch, "max_loss", test->max_loss);
    else
        cJSON_AddNullToObject(srch, "max_loss");
    cJSON_AddNumberToObject(srch, "max_bitrate", (double) test->max_bitrate);
    cJSON_AddNumberToObject(srch, "payload_bytes", test->settings->blksize);
    for (i = 0; i < n; i++) {
        cJSON *jc = cJSON_CreateObject(), *runs = cJSON_CreateArray();
        cJSON_AddNumberToObject(jc, "target_bits_per_second", c[i].target);
        cJSON_AddStringToObject(jc, "verdict", search_verdict[c[i].verdict]);
        if (test->profile && c[i].verdict != VERDICT_PASS)
            cJSON_AddStringToObject(jc, c[i].verdict == VERDICT_FAIL ? "fail_reason" : "hold_reason",
                                    search_reason(&c[i]));
        else if (c[i].verdict == VERDICT_FAIL)
            cJSON_AddStringToObject(jc, "fail_reason", c[i].reason == REASON_LOSS ? "loss" : "rate");
        else if (c[i].verdict == VERDICT_HOLD)
            cJSON_AddStringToObject(jc, "hold_reason", c[i].reason == REASON_STEAL ? "steal" : "sent_rate");
        for (k = 0; k < c[i].runs; k++) {
            cJSON *jr = cJSON_CreateObject();
            cJSON_AddNumberToObject(jr, "sent_bits_per_second", c[i].sent[k]);
            cJSON_AddNumberToObject(jr, "received_bits_per_second", c[i].received[k]);
            cJSON_AddNumberToObject(jr, "lost_percent", c[i].loss[k]);
            cJSON_AddNumberToObject(jr, "steal_percent", c[i].steal[k] * 100);
            if (test->profile) {
                cJSON_AddNumberToObject(jr, "jitter_ms", c[i].jitter[k]);
                if (test->profile->rtt_ms) {
                    cJSON_AddNumberToObject(jr, "rtt_p95_ms", c[i].rtt[k]);
                    cJSON_AddNumberToObject(jr, "echo_replies", c[i].replies[k]);
                }
                if (test->bidirectional) {
                    cJSON_AddNumberToObject(jr, "download_sent_bps", c[i].down_sent[k]);
                    cJSON_AddNumberToObject(jr, "download_received_bps", c[i].down[k]);
                    cJSON_AddNumberToObject(jr, "download_jitter_ms", c[i].down_jitter[k]);
                    cJSON_AddNumberToObject(jr, "download_lost_percent", c[i].down_loss[k]);
                }
            }
            cJSON_AddItemToArray(runs, jr);
        }
        cJSON_AddItemToObject(jc, "runs", runs);
        if (c[i].verdict == VERDICT_PASS)
            cJSON_AddNumberToObject(jc, "median_received_bits_per_second", c[i].median);
        cJSON_AddItemToArray(cands, jc);
    }
    cJSON_AddItemToObject(srch, "candidates", cands);
    if (best >= 0) {
        if (c[best].local_host[0] && c[best].remote_host[0]) {
            cJSON_AddStringToObject(srch, "local_host", c[best].local_host);
            cJSON_AddStringToObject(srch, "remote_host", c[best].remote_host);
        }
        cJSON_AddNumberToObject(srch, "server_port", test->server_port);
        cJSON_AddNumberToObject(srch, "streams", test->num_streams);
        cJSON_AddBoolToObject(srch, "reverse", test->reverse);
        if (test->bidirectional)
            cJSON_AddNumberToObject(srch, "selected_median_download_bps", median3(c[best].down, c[best].runs));
        cJSON_AddNumberToObject(srch, "selected_target_bits_per_second", c[best].target);
        cJSON_AddNumberToObject(srch, "selected_median_received_bits_per_second", c[best].median);
    } else
        cJSON_AddNullToObject(srch, "selected_target_bits_per_second");
    cJSON_AddBoolToObject(srch, "max_bitrate_reached", at_max);
    cJSON_AddItemToObject(top, "search", srch);

    if ((str = cJSON_Print(top)) != NULL) {
        fprintf(test->outfile, "%s\n", str);
        cJSON_free(str);
    }
    cJSON_Delete(top);
    iflush(test);
}

int
iperf_search_run(struct iperf_test *test, int argc, char **argv)
{
    struct search_cand c[SEARCH_MAX_CANDS];
    struct search_view display = { .test = test, .candidates = c };
    struct search_view *view = NULL;
    const char *term = getenv("TERM");
    int n = 0, i, best = -1, at_max;
    double max = (double) test->max_bitrate;
    double lo, hi;

    memset(c, 0, sizeof(c));
    if (!test->json_output && !test->logfile && !test->debug &&
        !test->title && !test->timestamps && isatty(fileno(test->outfile)) &&
        (!term || strcmp(term, "dumb"))) {
        view = &display;
        fputs("\033[2J", test->outfile);
    }

    if (test->profile && !view && !test->json_output) {
        char summary[128];
        profile_summary(test, summary, sizeof(summary));
        iperf_printf(test, "%s\n", summary);
    }
    /* 1. 후보: 상한의 25·50·75·100% */
    for (i = 1; i <= 4; i++) {
        c[n].target = max * i / 4;
        if (search_test_cand(test, argc, argv, &c[n], view) < 0)
            return -1;
        n++;
        if (c[n-1].reason == REASON_ECHO && !c[n-1].replies[c[n-1].runs - 1])
            break;
    }

    /* A candidate below the service minimum is a lower bound, not congestion.
     * Refine more closely for small minimums such as Zoom on a 100M sweep. */
    lo = 0;
    hi = max;
    double resolution = max * SEARCH_STOP_FRAC;
    if (test->profile)
        resolution = fmin(resolution, SEARCH_STOP_FRAC *
                          fmax(test->profile->min_up, test->profile->min_down));
    for (i = 0; i < n; i++) {
        if (c[i].verdict == VERDICT_PASS || c[i].reason == REASON_UP || c[i].reason == REASON_DOWN)
            lo = c[i].target;
    }
    for (i = 0; i < n; i++)
        if (c[i].target > lo) {
            hi = c[i].target;
            break;
        }
    while (hi - lo > resolution && n < SEARCH_MAX_CANDS &&
           !(c[n-1].reason == REASON_ECHO && !c[n-1].replies[c[n-1].runs - 1])) {
        c[n].target = (lo + hi) / 2;
        if (search_test_cand(test, argc, argv, &c[n], view) < 0)
            return -1;
        if (c[n].verdict == VERDICT_PASS || c[n].reason == REASON_UP || c[n].reason == REASON_DOWN)
            lo = c[n].target;
        else
            hi = c[n].target;
        n++;
    }

    /* 3. 선택: PASS 후보 중 수신 처리량 중앙값 최대 */
    best = search_best(c, n);

    /*
     *   상한 도달: 100% 후보(--max-bitrate)까지 합격하면 실제 한계는 상한보다 위일 수 있다.
     *   선택값이 상한일 때 그것을 회선 한계로 오해하지 않게 안내한다.
     */
    at_max = (n >= 4 && c[3].verdict == VERDICT_PASS);

    if (test->json_output)
        search_print_json(test, c, n, best, at_max);
    else {
        if (view)
            search_draw(view, "DONE", best);
        else if (!test->profile && isatty(fileno(test->outfile)))
            search_print_chart(test, c, n, best);
        if (test->profile) {
            profile_report(test, c, n, best, at_max);
        } else if (best >= 0)
            iperf_printf(test, "Selected target %.2f Mbit/s; median received %.2f Mbit/s (loss <= %g%%)\n",
                         c[best].target / 1e6, c[best].median / 1e6, test->max_loss);
        else
            iperf_printf(test, "No bitrate up to %.2f Mbit/s met loss <= %g%%\n",
                         max / 1e6, test->max_loss);
        if (at_max && !test->profile)
            iperf_printf(test, "Note: --max-bitrate %.2f Mbit/s passed; the limit may be higher. "
                         "Rerun with a larger --max-bitrate\n", max / 1e6);
    }
    iflush(test);
    return 0;
}
