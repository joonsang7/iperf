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
 *                  두 값의 차이가 불합격 속도의 5% 이하가 되면 멈춘다
 *                  (25%부터 실패하면 합격이 나올 때까지 반씩 내려간다.
 *                   종료 기준이 경계 근처 속도에 비례하므로, 실제 한계가
 *                   상한보다 훨씬 낮아도 같은 정밀도로 찾는다)
 *   3. 판정      : SEARCH_RUNS회 모두 아래 두 검사를 통과하면 PASS.
 *                  손실 검사   : receiver 손실 <= --max-loss
 *                  수신률 검사 : 수신 처리량 >= 송신률 × (1 − 손실률) × 0.98
 *                  RTT 검사    : --max-rtt를 줬을 때만. 부하 중 RTT p95 <= --max-rtt
 *                                (프로브 응답이 모자라면 HOLD, 하나도 없으면 탐색 오류)
 *                  실제 송신률이 목표의 ±5% 밖이면 HOLD (속도를 못 냈으니 판정 보류)
 *                  시험 중 CPU steal이 5%를 넘으면 그 시험을 최대 2번 다시 하고,
 *                  그래도 높으면 HOLD (VM이 멈췄다 몰아 보내 손실이 생길 수 있어 판정 보류)
 *   4. 선택      : PASS 후보 중 수신 처리량 중앙값이 가장 큰 것.
 *                  100% 후보까지 합격하면 한계가 상한보다 위일 수 있으므로
 *                  --max-bitrate를 올려 다시 하라고 안내한다
 */
#include <stdio.h>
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
#define SEARCH_MAX_CANDS  24    /* 후보 4개 + 이분 탐색 여유 (보통 4단계면 끝남, 한계가 상한보다 훨씬 낮으면 더 필요) */
#define SEARCH_RATE_TOL   0.05  /* 송신률 허용 오차 5% (목표 속도를 냈는지) */
/*
 *   SEARCH_RECV_TOL : 수신률 허용 오차 2%. 놓칠 수 있는 과부하 크기와 같다
 *                     (5%면 큰 큐에서 실제 한계보다 3% 높은 속도가 통과했다).
 *   주의            : 정상 속도도 받는 쪽 측정 구간이 조금 길어 수신률이 낮게 나온다.
 *                     기본 5초 시험은 받은/보낸 약 0.998이라 여유가 있지만,
 *                     -t 2 이하로 직접 주면 실제 네트워크에서 약 0.96까지 내려가
 *                     정상 속도가 FAIL (rate)로 나올 수 있다 (12/12 측정).
 */
#define SEARCH_RECV_TOL   0.02
#define SEARCH_STOP_FRAC  0.05  /* 이분 탐색 종료: 합격·불합격 차이 <= 불합격 속도(hi)의 5% */
#define SEARCH_MIN_BITRATE 100000.0 /* 합격이 없을 때 반씩 내려가는 하한 (100 Kbit/s). 더 낮으면 5초 시험의 패킷 수가 너무 적다 */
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
 *   rtt   : 부하 중 RTT p95 초과 (FAIL), 또는 프로브 응답이 모자라 판정 불가 (HOLD)
 */
enum { REASON_NONE, REASON_LOSS, REASON_RATE, REASON_STEAL, REASON_RTT };

/*
 *   후보 속도 하나의 시험 결과
 *   target   : 목표 송신률 (bit/s, 전체 스트림 합)
 *   runs     : 실제로 실행한 시험 수 (FAIL/HOLD면 그 시점에서 멈춤)
 *   sent     : 시험별 실제 송신률 (bit/s)
 *   received : 시험별 수신 처리량 (bit/s)
 *   loss     : 시험별 receiver 손실률 (%)
 *   verdict  : PASS / FAIL / HOLD
 *   steal    : 시험별 CPU steal 비율 (0~1, 읽을 수 없으면 0)
 *   rtt      : 시험별 부하 중 RTT p95 (ms, --max-rtt 없거나 측정 못 했으면 -1)
 *   replies  : 시험별 RTT 프로브 응답 수
 *   reason   : FAIL·HOLD 이유 (REASON_LOSS / REASON_RATE / REASON_STEAL)
 *   median   : received의 중앙값 (PASS일 때만 의미 있음)
 */
struct search_cand {
    double target;
    int    runs;
    double sent[SEARCH_RUNS];
    double received[SEARCH_RUNS];
    double loss[SEARCH_RUNS];
    double steal[SEARCH_RUNS];
    double rtt[SEARCH_RUNS];
    int    replies[SEARCH_RUNS];
    int    verdict;
    int    reason;
    double median;
};

/* 시험용 test의 JSON을 화면에 찍지 않게 하는 callback (결과는 json_output_string에 남음) */
static void
search_json_quiet(struct iperf_test *t, char *json)
{
    (void) t;
    (void) json;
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

/*
 *   목표 속도 target으로 일반 UDP 시험을 1회 실행하고 결과를 읽는다.
 *   test 구조체는 시험 1회용이라(서버용 iperf_reset_test는 클라이언트 설정까지 지움)
 *   매번 새 test를 만들고 같은 argv로 옵션을 다시 파싱한다.
 *   argc, argv : main()이 받은 명령줄 그대로
 *   sent, received, loss : 출력. iperf 자체 JSON 요약(end.sum_sent / sum_received)에서 읽는다.
 *                  sum_received는 수신 측 값이라 -R이어도 손실 기준이 맞다.
 *   rtt, replies : 출력. 프로브 결과(iperf_get_test_rtt_p95/replies). test를 free하기 전에 읽는다.
 *   return : 성공 0, 실패 -1 (i_errno 설정)
 */
static int
search_run_once(int argc, char **argv, double target,
                double *sent, double *received, double *loss,
                double *rtt, int *replies)
{
    struct iperf_test *t;
    cJSON *top, *end, *s, *r, *v;
    int rc = -1;

    if ((t = iperf_new_test()) == NULL)
        return -1;
    iperf_defaults(t);
    if (iperf_parse_arguments(t, argc, argv) < 0)
        goto out;

    /* -b는 스트림 하나의 속도이므로, 목표(합계)를 -P 스트림 수로 나눈다 */
    t->settings->rate = (iperf_size_t) (target / t->num_streams);
    t->search = 0;
    /* 결과를 JSON으로 받기 위해 켜고, 화면 출력은 callback으로 막는다 */
    t->json_output = 1;
    t->json_stream = 0;
    iperf_set_test_json_callback(t, search_json_quiet);

    if (iperf_run_client(t) < 0)
        goto out;
    *rtt = iperf_get_test_rtt_p95(t);
    *replies = iperf_get_test_rtt_replies(t);

    top = cJSON_Parse(t->json_output_string ? t->json_output_string : "");
    end = top ? cJSON_GetObjectItem(top, "end") : NULL;
    s = end ? cJSON_GetObjectItem(end, "sum_sent") : NULL;
    r = end ? cJSON_GetObjectItem(end, "sum_received") : NULL;
    if (s && r && (v = cJSON_GetObjectItem(s, "bits_per_second")) != NULL) {
        *sent = v->valuedouble;
        if ((v = cJSON_GetObjectItem(r, "bits_per_second")) != NULL) {
            *received = v->valuedouble;
            if ((v = cJSON_GetObjectItem(r, "lost_percent")) != NULL) {
                *loss = v->valuedouble;
                rc = 0;
            }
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
search_run_retry(struct iperf_test *test, int argc, char **argv, double target,
                 double *sent, double *received, double *loss, double *steal,
                 double *rtt, int *replies)
{
    static int first = 1;
    int attempt, have;
    unsigned long long st0, tot0, st1, tot1;

    for (attempt = 0; ; attempt++) {
        if (!first)
            sleep(SEARCH_PAUSE_SEC);
        first = 0;
        /* steal은 대기 시간을 빼고 시험 구간만 잰다 */
        have = (search_cpu_ticks(&st0, &tot0) == 0);
        if (search_run_once(argc, argv, target, sent, received, loss, rtt, replies) == 0) {
            *steal = 0;
            if (have && search_cpu_ticks(&st1, &tot1) == 0 && tot1 > tot0)
                *steal = (double) (st1 - st0) / (double) (tot1 - tot0);
            return 0;
        }
        if (attempt >= SEARCH_RETRIES)
            return -1;
        iperf_err(test, "search trial at %.2f Mbit/s failed (%s), retrying",
                  target / 1e6, iperf_strerror(i_errno));
    }
}

/*
 *   후보 c->target을 최대 SEARCH_RUNS회 시험하고 판정한다.
 *   FAIL·HOLD가 나오면 나머지 시험은 판정을 바꾸지 못하므로 바로 멈춘다.
 */
static int
search_test_cand(struct iperf_test *test, int argc, char **argv, struct search_cand *c)
{
    int i, s;

    c->verdict = VERDICT_PASS;
    for (i = 0; i < SEARCH_RUNS; i++) {
        /* steal이 높았던 시험은 결과를 버리고 SEARCH_STEAL_RETRIES번까지 다시 한다 */
        for (s = 0; ; s++) {
            if (search_run_retry(test, argc, argv, c->target, &c->sent[i],
                                 &c->received[i], &c->loss[i], &c->steal[i],
                                 &c->rtt[i], &c->replies[i]) < 0)
                return -1;
            if (c->steal[i] <= SEARCH_STEAL_MAX || s >= SEARCH_STEAL_RETRIES)
                break;
            if (!test->json_output)
                iperf_printf(test, "target %7.2f Mbit/s  %d/%d  CPU steal %.1f%% > %d%%, repeating\n",
                             c->target / 1e6, i + 1, SEARCH_RUNS, c->steal[i] * 100,
                             (int) (SEARCH_STEAL_MAX * 100));
        }
        c->runs = i + 1;
        /* --max-rtt를 안 쓰면 출력은 원래 형식 그대로 */
        if (!test->json_output && test->max_rtt < 0)
            iperf_printf(test, "target %7.2f Mbit/s  %d/%d  sent %7.2f  received %7.2f  loss %.2f%%\n",
                         c->target / 1e6, i + 1, SEARCH_RUNS,
                         c->sent[i] / 1e6, c->received[i] / 1e6, c->loss[i]);
        else if (!test->json_output) {
            char rtt[32];   /* 측정 못 했으면 "N/A" */
            if (c->rtt[i] < 0)
                snprintf(rtt, sizeof(rtt), "N/A");
            else
                snprintf(rtt, sizeof(rtt), "%.2f ms", c->rtt[i]);
            iperf_printf(test, "target %7.2f Mbit/s  %d/%d  sent %7.2f  received %7.2f  loss %.2f%%  rtt p95 %s\n",
                         c->target / 1e6, i + 1, SEARCH_RUNS,
                         c->sent[i] / 1e6, c->received[i] / 1e6, c->loss[i], rtt);
        }
        /*
         *   응답 0 = 서버가 프로브에 응답하지 않음 (구버전 서버, UDP 포트 막힘).
         *   다른 속도에서도 같으므로 후보를 넘기지 않고 탐색 전체를 멈춘다.
         */
        if (test->max_rtt >= 0 && c->replies[i] == 0) {
            iflush(test);   /* 위 시험 줄이 오류 문구보다 먼저 나오게 */
            i_errno = IERTTPROBE;
            return -1;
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
        if (c->loss[i] > test->max_loss) {
            c->verdict = VERDICT_FAIL;
            c->reason = REASON_LOSS;
            break;
        }
        /*
         *   수신률 검사: 손실이 p%면 수신은 송신 × (1 − p/100) 근처여야 정상.
         *   그보다 2%(SEARCH_RECV_TOL) 넘게 모자라면, 버려지지 않은 초과분이 병목 큐에 쌓여
         *   늦게 도착했다는 뜻이다 (짧은 시험에서 손실 0%로 보이는 오판정 방지).
         */
        if (c->received[i] < c->sent[i] * (1 - c->loss[i] / 100) * (1 - SEARCH_RECV_TOL)) {
            c->verdict = VERDICT_FAIL;
            c->reason = REASON_RATE;
            break;
        }
        /*
         *   RTT 검사 (--max-rtt를 줬을 때만): 큰 큐는 넘친 패킷을 버리지 않고 쌓아
         *   손실·수신률이 정상이어도 지연이 커진다. 실시간 서비스가 끊기는 원인이라 따로 본다.
         *   rtt < 0 : 응답이 일부만 와서 p95를 믿을 수 없음 → 판정 보류
         */
        if (test->max_rtt >= 0 && c->rtt[i] < 0) {
            c->verdict = VERDICT_HOLD;
            c->reason = REASON_RTT;
            break;
        }
        if (test->max_rtt >= 0 && c->rtt[i] > test->max_rtt) {
            c->verdict = VERDICT_FAIL;
            c->reason = REASON_RTT;
            break;
        }
    }
    if (c->verdict == VERDICT_PASS)
        c->median = median3(c->received, c->runs);

    if (!test->json_output) {
        if (c->verdict == VERDICT_PASS)
            iperf_printf(test, "  PASS  median received %.2f Mbit/s\n", c->median / 1e6);
        else if (c->reason == REASON_LOSS)
            iperf_printf(test, "  FAIL  loss %.2f%% > %g%% (loss)\n", c->loss[c->runs - 1], test->max_loss);
        else if (c->reason == REASON_RATE)
            iperf_printf(test, "  FAIL  received %.2f Mbit/s, below sent minus loss by more than %d%% (rate)\n",
                         c->received[c->runs - 1] / 1e6, (int) (SEARCH_RECV_TOL * 100));
        else if (c->verdict == VERDICT_FAIL && c->reason == REASON_RTT)
            iperf_printf(test, "  FAIL  RTT p95 %.2f ms > %g ms (rtt)\n", c->rtt[c->runs - 1], test->max_rtt);
        else if (c->reason == REASON_RTT)
            iperf_printf(test, "  HOLD  too few RTT probe replies (%d) to judge RTT (rtt)\n", c->replies[c->runs - 1]);
        else if (c->reason == REASON_STEAL)
            iperf_printf(test, "  HOLD  CPU steal %.1f%% > %d%% in every attempt (steal)\n",
                         c->steal[c->runs - 1] * 100, (int) (SEARCH_STEAL_MAX * 100));
        else
            iperf_printf(test, "  HOLD  sent rate not within %d%% of target\n", (int) (SEARCH_RATE_TOL * 100));
        iflush(test);
    }
    return 0;
}

/*
 *   -J일 때 최종 결과를 하나의 JSON 객체로 출력
 *   at_max : 100% 후보까지 합격했으면 1 (max_bitrate_reached로 출력)
 */
static void
search_print_json(struct iperf_test *test, struct search_cand *c, int n, int best, int at_max)
{
    static const char *names[] = { "PASS", "FAIL", "HOLD" };
    cJSON *top = cJSON_CreateObject(), *srch = cJSON_CreateObject();
    cJSON *cands = cJSON_CreateArray();
    char *str;
    int i, k;

    cJSON_AddNumberToObject(srch, "max_loss", test->max_loss);
    cJSON_AddNumberToObject(srch, "max_bitrate", (double) test->max_bitrate);
    if (test->max_rtt >= 0)
        cJSON_AddNumberToObject(srch, "max_rtt", test->max_rtt);
    for (i = 0; i < n; i++) {
        cJSON *jc = cJSON_CreateObject(), *runs = cJSON_CreateArray();
        cJSON_AddNumberToObject(jc, "target_bits_per_second", c[i].target);
        cJSON_AddStringToObject(jc, "verdict", names[c[i].verdict]);
        if (c[i].verdict == VERDICT_FAIL)
            cJSON_AddStringToObject(jc, "fail_reason", c[i].reason == REASON_LOSS ? "loss" :
                                    c[i].reason == REASON_RTT ? "rtt" : "rate");
        if (c[i].verdict == VERDICT_HOLD)
            cJSON_AddStringToObject(jc, "hold_reason", c[i].reason == REASON_STEAL ? "steal" :
                                    c[i].reason == REASON_RTT ? "rtt" : "sent_rate");
        for (k = 0; k < c[i].runs; k++) {
            cJSON *jr = cJSON_CreateObject();
            cJSON_AddNumberToObject(jr, "sent_bits_per_second", c[i].sent[k]);
            cJSON_AddNumberToObject(jr, "received_bits_per_second", c[i].received[k]);
            cJSON_AddNumberToObject(jr, "lost_percent", c[i].loss[k]);
            cJSON_AddNumberToObject(jr, "steal_percent", c[i].steal[k] * 100);
            /* RTT는 --max-rtt를 썼을 때만 (측정 못 했으면 null) */
            if (test->max_rtt >= 0) {
                if (c[i].rtt[k] >= 0)
                    cJSON_AddNumberToObject(jr, "rtt_p95_ms", c[i].rtt[k]);
                else
                    cJSON_AddNullToObject(jr, "rtt_p95_ms");
                cJSON_AddNumberToObject(jr, "rtt_replies", c[i].replies[k]);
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
    int n = 0, i, best = -1, top_pass = -1, at_max;
    double max = (double) test->max_bitrate;
    double lo, hi;

    memset(c, 0, sizeof(c));

    /* 1. 후보: 상한의 25·50·75·100% */
    for (i = 1; i <= 4; i++) {
        c[n].target = max * i / 4;
        if (search_test_cand(test, argc, argv, &c[n]) < 0)
            return -1;
        n++;
    }

    /*
     *   2. 경계 보강 (이분 탐색)
     *   lo : 합격한 가장 높은 속도 (없으면 0)
     *   hi : lo 바로 위 후보 (불합격 또는 보류). 100%까지 합격이면 탐색 불필요
     *   중간 속도가 합격하면 lo를, 아니면 hi를 끌어와 구간을 반씩 줄인다.
     *   hi * SEARCH_STOP_FRAC : 종료 기준을 상한(max)이 아닌 hi에 비례하게 한다.
     *                           상한 기준이면 --max-bitrate 1G, 실제 한계 2M일 때
     *                           50M 단위에서 멈춰 합격 후보 없이 끝났다.
     *   lo == 0               : 아직 합격 없음 → 중간값 = hi/2 (반씩 내려감).
     *                           SEARCH_MIN_BITRATE 아래로는 내려가지 않는다.
     */
    for (i = 0; i < 4; i++)
        if (c[i].verdict == VERDICT_PASS)
            top_pass = i;
    if (top_pass < 3) {
        lo = (top_pass < 0) ? 0 : c[top_pass].target;
        hi = c[top_pass + 1].target;
        while (hi - lo > hi * SEARCH_STOP_FRAC && n < SEARCH_MAX_CANDS) {
            if (lo == 0 && hi / 2 < SEARCH_MIN_BITRATE)
                break;
            c[n].target = (lo + hi) / 2;
            if (search_test_cand(test, argc, argv, &c[n]) < 0)
                return -1;
            if (c[n].verdict == VERDICT_PASS)
                lo = c[n].target;
            else
                hi = c[n].target;
            n++;
        }
    }

    /* 3. 선택: PASS 후보 중 수신 처리량 중앙값 최대 */
    for (i = 0; i < n; i++)
        if (c[i].verdict == VERDICT_PASS && (best < 0 || c[i].median > c[best].median))
            best = i;

    /*
     *   상한 도달: 100% 후보(--max-bitrate)까지 합격하면 실제 한계는 상한보다 위일 수 있다.
     *   선택값이 상한일 때 그것을 회선 한계로 오해하지 않게 안내한다.
     */
    at_max = (top_pass == 3);

    if (test->json_output)
        search_print_json(test, c, n, best, at_max);
    else {
        /* 기준 설명: --max-rtt를 안 쓰면 원래 문구 그대로 */
        char crit[64];
        if (test->max_rtt >= 0)
            snprintf(crit, sizeof(crit), "loss <= %g%%, RTT p95 <= %g ms", test->max_loss, test->max_rtt);
        else
            snprintf(crit, sizeof(crit), "loss <= %g%%", test->max_loss);
        if (best >= 0)
            iperf_printf(test, "Selected target %.2f Mbit/s; median received %.2f Mbit/s (%s)\n",
                         c[best].target / 1e6, c[best].median / 1e6, crit);
        else
            iperf_printf(test, "No bitrate up to %.2f Mbit/s met %s\n", max / 1e6, crit);
        if (at_max)
            iperf_printf(test, "Note: --max-bitrate %.2f Mbit/s passed; the limit may be higher. "
                         "Rerun with a larger --max-bitrate\n", max / 1e6);
    }
    iflush(test);
    return 0;
}
