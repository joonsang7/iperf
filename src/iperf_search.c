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
#include <math.h>
#include <sys/ioctl.h>
#include <arpa/inet.h>
#include <netinet/in.h>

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
 *   아래는 --profile에서만
 *   jitter    : 지터 상한 초과 (FAIL)
 *   up, down  : 수신 처리량이 서비스 최소 요구량 미만 (FAIL). 망이 막힌 게 아니라
 *               시험 부하가 낮은 것이므로 이분 탐색에서는 합격처럼 위로 올라간다
 *   data      : 양방향 시험의 다운로드 통계가 없음 (HOLD)
 *   down_loss : 다운로드 손실률 초과 (FAIL),  down_rate : 다운로드 수신률 부족 (FAIL)
 *   error     : 재시도까지 시험 실패, 과부하로 제어 연결이 끊긴 경우 등 (HOLD, 모든 탐색 공통)
 */
enum { REASON_NONE, REASON_LOSS, REASON_RATE, REASON_STEAL, REASON_RTT,
       REASON_JITTER, REASON_UP, REASON_DOWN, REASON_DATA, REASON_DOWN_LOSS,
       REASON_DOWN_RATE, REASON_ERROR, REASON_COUNT };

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
 *   jitter   : 시험별 수신 측 지터 (ms). 양방향이면 업로드 쪽
 *   down, down_sent, down_loss, down_jitter : 양방향(--profile meeting) 시험의 다운로드 쪽
 *              수신 처리량·송신률·손실률·지터. 없으면 NAN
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
    double jitter[SEARCH_RUNS];
    double down[SEARCH_RUNS], down_sent[SEARCH_RUNS];
    double down_loss[SEARCH_RUNS], down_jitter[SEARCH_RUNS];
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
 *   c, i       : 결과를 c의 i번째 시험 칸에 쓴다.
 *                송신률·수신률·손실률·지터는 iperf 자체 JSON 요약(end.sum_sent / sum_received)에서,
 *                양방향이면 다운로드 쪽을 sum_sent_bidir_reverse / sum_received_bidir_reverse에서 읽는다.
 *                sum_received는 수신 측 값이라 -R이어도 손실 기준이 맞다.
 *                RTT는 프로브 결과(iperf_get_test_rtt_p95/replies). test를 free하기 전에 읽는다.
 *   return : 성공 0, 실패 -1 (i_errno 설정)
 */
static double
search_num(cJSON *obj, const char *key)
{
    cJSON *v = obj ? cJSON_GetObjectItem(obj, key) : NULL;
    return (v && cJSON_IsNumber(v)) ? v->valuedouble : NAN;
}

/*
 *   --live 실시간 화면과 결과 막대 표 (graphtest의 이주형 구현을 옮김)
 *   시험마다 새 test를 만들므로 화면 상태는 탐색 전체에 하나만 둔다 (search_live).
 *   test           : 탐색을 시작한 test (출력 파일, 기준값)
 *   candidates     : 후보 배열,  current : 지금 시험 중인 후보
 *   completed      : 판정이 끝난 후보 수,  trial : 지금 후보의 몇 번째 시험인지 (1~3)
 *   rate, count    : 최근 SEARCH_HISTORY개의 0.2초 구간 속도 (Mbit/s). 후보가 바뀌어도 이어 그린다
 *   elapsed        : 지금 시험의 경과 시간 (초)
 *   best           : 끝난 뒤 선택된 후보 (-1이면 아직 없음),  color : ANSI 색 사용 여부
 */
enum { SEARCH_HISTORY = 120 };
#define SEARCH_LIVE_INTERVAL 0.2   /* --live 화면 갱신 간격 (초). 시험의 보고 간격도 이 값으로 바꾼다 */

struct search_view {
    struct iperf_test *test;
    const struct search_cand *candidates;
    const struct search_cand *current;
    int completed, trial, count, best, color;
    double rate[SEARCH_HISTORY];
    double elapsed;
};

static struct search_view *search_live;   /* --live일 때만 non-NULL */

static const char *search_verdict[] = { "PASS", "FAIL", "HOLD" };
static const char *search_colors[] = { "\033[32m", "\033[31m", "\033[33m" };   /* 초록·빨강·노랑 */

static const char *search_reason_code(const struct search_cand *c);
static double search_num(cJSON *obj, const char *key);
static void search_draw(struct search_view *v, const char *status);

/* 색은 터미널이고 NO_COLOR가 없을 때만 (파일로 보낸 결과에 제어 문자가 섞이지 않게) */
static int
search_use_color(struct iperf_test *test)
{
    const char *term = getenv("TERM");
    return isatty(fileno(test->outfile)) && !getenv("NO_COLOR") && term && strcmp(term, "dumb");
}

/* 막대 한 칸 = 값/scale의 1/SEARCH_BAR_WIDTH. limit 위치(기준선)에는 칸 사이에 '|'를 넣는다 */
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

/* 후보 한 줄에 쓸 값: 받은 속도(PASS면 중앙값, 아니면 마지막 시험), 시험 중 최대 손실 */
static double
search_cand_rx(const struct search_cand *c, int done)
{
    if (done && c->verdict == VERDICT_PASS)
        return c->median;
    return c->runs ? c->received[c->runs - 1] : NAN;
}

static double
search_cand_loss(const struct search_cand *c)
{
    double loss = 0;
    int k;
    for (k = 0; k < c->runs; ++k)
        loss = fmax(loss, c->loss[k]);
    return loss;
}

/* 손실 막대의 눈금: 기준(--max-loss)과 측정된 최대 손실 중 큰 값. 기준이 없고 손실도 0이면 1% */
static double
search_loss_scale(const struct iperf_test *test, const struct search_cand *c, int n)
{
    double scale = fmax(0, test->max_loss);
    int i;
    for (i = 0; i < n; ++i)
        scale = fmax(scale, search_cand_loss(&c[i]));
    return scale > 0 ? scale : 1;
}

/*
 *   결과 막대 표: 탐색이 끝난 뒤 후보를 목표 속도 순으로 한 줄씩.
 *   속도가 오를 때 어디서부터 손실·수신이 무너지는지 한눈에 보이게 한다.
 *   --live 없이 텍스트 출력이고 --profile이 아닐 때 (프로필은 자체 보고서가 있음)
 */
static void
search_print_chart(struct iperf_test *test, const struct search_cand *c, int n, int best)
{
    int order[SEARCH_MAX_CANDS];
    int color = search_use_color(test);
    double scale = search_loss_scale(test, c, n);
    int limit = search_cells(test->max_loss, scale);
    char label[32];
    int i, j, k;

    /* 시험 순서(#)는 그대로 두고, 표시는 목표 속도 오름차순 */
    for (i = 0; i < n; ++i)
        order[i] = i;
    for (i = 1; i < n; ++i)
        for (j = i; j > 0 && c[order[j]].target < c[order[j - 1]].target; --j) {
            k = order[j]; order[j] = order[j - 1]; order[j - 1] = k;
        }

    snprintf(label, sizeof(label), "Loss (0-%.3g%%)", scale);
    iperf_printf(test, "\nSearch result   cap %g Mbit/s   loss limit %g%% ('|')   * selected\n",
                 test->max_bitrate / 1e6, test->max_loss);
    iperf_printf(test, " #     Target  Received  %-*s  Max loss  %-*s  Result\n",
                 SEARCH_BAR_WIDTH, "Received/cap", SEARCH_BAR_WIDTH + 1, label);
    for (j = 0; j < n; ++j) {
        const struct search_cand *a = &c[order[j]];
        char rx_bar[SEARCH_BAR_SIZE], loss_bar[SEARCH_BAR_SIZE], rx_txt[16];
        double rx = search_cand_rx(a, 1);
        const char *on = color ? search_colors[a->verdict] : "", *off = color ? "\033[0m" : "";

        if (isfinite(rx))
            snprintf(rx_txt, sizeof(rx_txt), "%9.3f", rx / 1e6);
        else
            snprintf(rx_txt, sizeof(rx_txt), "%9s", "--");
        search_bar(rx_bar, isfinite(rx) ? search_cells(rx, test->max_bitrate) : 0, -1);
        search_bar(loss_bar, search_cells(search_cand_loss(a), scale), limit);
        iperf_printf(test, "%2d %10.3f %s  %s  %7.3f%%  %s%s%s  %s%s%s%s%s%s\n",
                     order[j] + 1, a->target / 1e6, rx_txt, rx_bar, search_cand_loss(a),
                     on, loss_bar, off, on, search_verdict[a->verdict], off,
                     a->verdict == VERDICT_PASS ? "" : " (",
                     a->verdict == VERDICT_PASS ? "" : search_reason_code(a),
                     a->verdict == VERDICT_PASS ? (order[j] == best ? " *" : "") : ")");
    }
    iperf_printf(test, "Received = median for PASS, last trial for FAIL/HOLD. Mbit/s.\n\n");
}

/* 판정이 끝난 후보 중 지금까지 가장 좋은 것 (선택 규칙과 같음) */
static int
search_leader(const struct search_cand *c, int n)
{
    int i, best = -1;
    for (i = 0; i < n; i++)
        if (c[i].verdict == VERDICT_PASS && (best < 0 || c[i].median > c[best].median))
            best = i;
    return best;
}

/* --live 화면 아래쪽 시험 기록 표. 남은 줄 수(available)만큼 최근 후보만 */
static void
search_trials(const struct search_view *v, int cols, int available)
{
    FILE *out = v->test->outfile;
    const struct iperf_test *test = v->test;
    int n = (int) (v->current - v->candidates) + 1;
    int bars = cols >= 100;
    int i, k, first = n >= available ? n - available + 1 : 0;
    double scale = search_loss_scale(test, v->candidates, n);

    if (available < 2 || cols < 60)
        return;
    fputs(" #     Target       RX1       RX2       RX3    Median  MaxLoss", out);
    if (bars) {
        char label[32];
        snprintf(label, sizeof(label), "Loss (0-%.3g%%)", scale);
        fprintf(out, "  %-*s", SEARCH_BAR_WIDTH + 1, label);
    }
    fputs("  Result\033[K\n", out);
    for (i = first; i < n; ++i) {
        const struct search_cand *a = &v->candidates[i];
        int done = i < v->completed;
        fprintf(out, "%2d %10.3f", i + 1, a->target / 1e6);
        for (k = 0; k < SEARCH_RUNS; ++k)
            if (k < a->runs)
                fprintf(out, " %9.3f", a->received[k] / 1e6);
            else
                fputs("        --", out);
        if (done && a->verdict == VERDICT_PASS)
            fprintf(out, " %9.3f", a->median / 1e6);
        else
            fputs("        --", out);
        if (a->runs)
            fprintf(out, " %7.3f%%", search_cand_loss(a));
        else
            fputs("       --", out);
        if (bars) {
            char bar[SEARCH_BAR_SIZE];
            search_bar(bar, search_cells(search_cand_loss(a), scale),
                       test->max_loss < 0 ? -1 : search_cells(test->max_loss, scale));
            fprintf(out, "  %s", bar);
        }
        if (done)
            fprintf(out, "  %s%s%s%s%s%s", v->color ? search_colors[a->verdict] : "",
                    search_verdict[a->verdict], v->color ? "\033[0m" : "",
                    a->verdict == VERDICT_PASS ? (i == v->best ? " *" : "") : " ",
                    a->verdict == VERDICT_PASS ? "" : search_reason_code(a), "");
        else
            fprintf(out, "  %d/%d done", a->runs, SEARCH_RUNS);
        fputs("\033[K\n", out);
    }
}

/*
 *   --live 화면을 제자리에서 다시 그린다 (커서를 맨 위로 옮겨 덮어쓰기, 줄 끝은 \033[K로 지움).
 *   터미널 모드나 커서 표시는 바꾸지 않으므로 Ctrl-C로 멈춰도 터미널 복구가 필요 없다.
 *   업로드 방향의 0.2초 속도는 보내는 속도라 거의 평평하다. 받는 쪽 손실은 시험이 끝나야 안다.
 */
static void
search_draw(struct search_view *v, const char *status)
{
    static const char *blocks[] = { " ", "▁", "▂", "▃", "▄", "▅", "▆", "▇", "█" };
    struct iperf_test *test = v->test;
    const struct search_cand *c = v->current, *last;
    FILE *out = test->outfile;
    struct winsize size;
    int cols = 80, rows = 24, width, height, start, x, y, index, leader, used;
    double peak = 0, low, high, pad;
    const char *on = v->color ? "\033[1;36m" : "", *off = v->color ? "\033[0m" : "";

    if (!c)
        return;
    memset(&size, 0, sizeof(size));
    if (ioctl(fileno(out), TIOCGWINSZ, &size) == 0) {
        if (size.ws_col) cols = size.ws_col;
        if (size.ws_row) rows = size.ws_row;
    }
    index = (int) (c - v->candidates);
    last = c->runs ? c : (index > 0 ? c - 1 : NULL);
    if (last && !last->runs)
        last = NULL;
    leader = v->best >= 0 ? v->best : search_leader(v->candidates, v->completed);

    width = cols > SEARCH_HISTORY + 12 ? SEARCH_HISTORY : cols - 12;
    if (width < 1) width = 1;
    height = rows >= 24 ? 5 : rows >= 16 ? 3 : 1;
    start = v->count > width ? v->count - width : 0;
    low = v->count ? v->rate[start] : 0;
    for (x = start; x < v->count; ++x) {
        peak = fmax(peak, v->rate[x]);
        low = fmin(low, v->rate[x]);
    }
    /* 일정한 속도도 보이도록 약간 여유를 두되, 1% 미만의 흔들림을 화면 전체로 키우지는 않는다 */
    pad = fmax(peak * 0.005, (peak - low) * 0.08);
    low = height == 1 ? 0 : fmax(0, low - pad);
    high = peak + pad;

    /* 1줄: 상태, 후보, 시험 번호 */
    fprintf(out, "\033[H%s%-7s%s  #%d  %.3f Mbit/s  trial %d/%d", on, status, off,
            index + 1, c->target / 1e6, v->trial, SEARCH_RUNS);
    if (cols >= 72 && isfinite(v->elapsed) && v->elapsed > 0)
        fprintf(out, "  %.1f s", v->elapsed);
    fputs("\033[K\n", out);
    /* 2줄: 단계, 기준, 지금까지 최선 */
    if (!strcmp(status, "DONE"))
        fputs("Finished", out);
    else if (index < 4)
        fprintf(out, "Sweep %d/4", index + 1);
    else
        fprintf(out, "Refine #%d", index - 3);
    if (cols >= 72) {
        if (test->max_loss >= 0)
            fprintf(out, "  loss <= %g%%", test->max_loss);
        if (test->max_rtt >= 0)
            fprintf(out, "  RTT p95 <= %g ms", test->max_rtt);
        if (test->profile)
            fprintf(out, "  profile %s", test->profile->name);
    }
    if (leader >= 0)
        fprintf(out, "  best #%d %.3f Mbit/s (median %.3f)", leader + 1,
                v->candidates[leader].target / 1e6, v->candidates[leader].median / 1e6);
    else
        fputs("  best --", out);
    /* 3줄: 0.2초 속도 (업로드면 보내는 쪽, -R이면 받는 쪽) */
    fprintf(out, "\033[K\n%s / %g s  ", test->reverse ? "RX" : "TX", SEARCH_LIVE_INTERVAL);
    if (v->count && v->elapsed > 0)
        fprintf(out, "%.3f Mbit/s", v->rate[v->count - 1]);
    else
        fputs("--", out);
    if (cols >= 72)
        fprintf(out, "   peak %.3f Mbit/s", peak);
    fputs("\033[K\n", out);
    /* 그래프: 한 글자에 8단계 막대 */
    for (y = height - 1; y >= 0; --y) {
        if (y == height - 1) fprintf(out, "%8.5g ", high);
        else if (y == 0) fprintf(out, "%8.5g ", low);
        else fputs("         ", out);
        fputs(v->color ? "│\033[36m" : "│", out);
        for (x = start; x < start + width; ++x) {
            int level = x < v->count && high > low ?
                (int) ceil((v->rate[x] - low) / (high - low) * 8 * height) - 8 * y : 0;
            fputs(blocks[level < 0 ? 0 : level > 8 ? 8 : level], out);
        }
        fputs(v->color ? "\033[0m│\033[K\n" : "│\033[K\n", out);
    }
    /* 직전 시험 결과 (받는 쪽 값은 시험이 끝나야 온다) */
    if (last) {
        int k = last->runs - 1;
        fprintf(out, "Last #%d.%d  received %.3f Mbit/s  loss %.3f%%",
                (int) (last - v->candidates) + 1, last->runs, last->received[k] / 1e6, last->loss[k]);
        if (test->max_rtt >= 0) {
            if (last->rtt[k] >= 0)
                fprintf(out, "  RTT p95 %.2f ms (%d replies)", last->rtt[k], last->replies[k]);
            else
                fprintf(out, "  RTT p95 N/A (%d replies)", last->replies[k]);
        }
        if (test->bidirectional && isfinite(last->down[k]))
            fprintf(out, "  down %.3f Mbit/s loss %.3f%%", last->down[k] / 1e6, last->down_loss[k]);
    } else
        fputs("Waiting for the first trial result", out);
    fputs("\033[K\n", out);
    used = height + 4;
    search_trials(v, cols, rows - used - 1 - (!strcmp(status, "DONE") ? 4 : 0));
    fputs("\033[J", out);
    fflush(out);
}

/*
 *   --live: 시험 test의 JSON 스트림 callback. 0.2초 구간("interval")마다 속도를 쌓고 다시 그린다.
 *   t : 시험 1회용 test (화면 상태는 search_live에 있음)
 */
static void
search_json_live(struct iperf_test *t, char *json)
{
    struct search_view *v = search_live;
    cJSON *event, *sum;
    const char *name;
    double bps;

    (void) t;
    if (!v || !(event = cJSON_Parse(json)))
        return;
    name = cJSON_GetStringValue(cJSON_GetObjectItem(event, "event"));
    if (name && !strcmp(name, "interval")) {
        sum = cJSON_GetObjectItem(cJSON_GetObjectItem(event, "data"), "sum");
        bps = search_num(sum, "bits_per_second");
        if (isfinite(bps) && bps >= 0) {
            if (v->count == SEARCH_HISTORY) {
                memmove(v->rate, v->rate + 1, (SEARCH_HISTORY - 1) * sizeof(double));
                v->count--;
            }
            v->rate[v->count++] = bps / 1e6;
            v->elapsed = search_num(sum, "end");
            search_draw(v, cJSON_IsTrue(cJSON_GetObjectItem(sum, "omitted")) ? "WARMUP" : "LIVE");
        }
    }
    cJSON_Delete(event);
}

static int
search_run_once(int argc, char **argv, struct search_cand *c, int i)
{
    double target = c->target;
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
    if (search_live) {
        /*
         *   --live: 0.2초 구간 보고를 JSON 스트림으로 받아 화면을 그린다.
         *   full_output = 1 : 스트림을 켜도 끝난 뒤 전체 JSON(json_output_string)을 남겨 결과를 읽는다
         *   보고 간격은 통계 표시용이라 송신 속도 조절·최종 합계는 바뀌지 않는다 (측정 영향은 검사함)
         */
        t->json_stream = 1;
        iperf_set_test_json_stream_full_output(t, 1);
        iperf_set_test_stats_interval(t, SEARCH_LIVE_INTERVAL);
        iperf_set_test_reporter_interval(t, SEARCH_LIVE_INTERVAL);
        iperf_set_test_json_callback(t, search_json_live);
    } else {
        t->json_stream = 0;
        iperf_set_test_json_callback(t, search_json_quiet);
    }

    if (iperf_run_client(t) < 0)
        goto out;
    c->rtt[i] = iperf_get_test_rtt_p95(t);
    c->replies[i] = iperf_get_test_rtt_replies(t);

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
    c->jitter[i] = search_num(r, "jitter_ms");
    if (t->bidirectional) {
        cJSON *dr = end ? cJSON_GetObjectItem(end, "sum_received_bidir_reverse") : NULL;
        cJSON *ds = end ? cJSON_GetObjectItem(end, "sum_sent_bidir_reverse") : NULL;
        c->down[i] = search_num(dr, "bits_per_second");
        c->down_sent[i] = search_num(ds, "bits_per_second");
        c->down_loss[i] = search_num(dr, "lost_percent");
        c->down_jitter[i] = search_num(dr, "jitter_ms");
    } else
        c->down[i] = c->down_sent[i] = c->down_loss[i] = c->down_jitter[i] = NAN;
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
search_run_retry(struct iperf_test *test, int argc, char **argv, struct search_cand *c, int i)
{
    static int first = 1, any_ok = 0;
    int attempt, have;
    unsigned long long st0, tot0, st1, tot1;

    for (attempt = 0; ; attempt++) {
        /*
         *   재시도 대기는 1·3·5초로 늘린다. 심한 과부하로 제어 연결이 끊기면 서버가
         *   이전 시험을 정리하는 동안(루프백 20M 병목·양방향 100M에서 약 2초) "busy"를 돌려준다.
         */
        if (!first)
            sleep(SEARCH_PAUSE_SEC * (2 * attempt + 1));
        first = 0;
        if (search_live) {
            search_live->trial = i + 1;
            search_live->elapsed = 0;
            search_draw(search_live, attempt ? "RETRY" : "CONNECT");
        }
        /* steal은 대기 시간을 빼고 시험 구간만 잰다 */
        have = (search_cpu_ticks(&st0, &tot0) == 0);
        if (search_run_once(argc, argv, c, i) == 0) {
            c->steal[i] = 0;
            if (have && search_cpu_ticks(&st1, &tot1) == 0 && tot1 > tot0)
                c->steal[i] = (double) (st1 - st0) / (double) (tot1 - tot0);
            any_ok = 1;
            return 0;
        }
        /*
         *   재시도까지 실패: 탐색에서 한 번도 성공한 적이 없으면 서버에 닿지 않는 것이므로 -1(중지).
         *   이미 성공한 적이 있으면 이 속도의 과부하로 연결이 끊긴 것으로 보고 1(이 후보만 보류).
         */
        if (attempt >= SEARCH_RETRIES)
            return any_ok ? 1 : -1;
        iperf_err(test, "search trial at %.2f Mbit/s failed (%s), retrying",
                  c->target / 1e6, iperf_strerror(i_errno));
    }
}

/*
 *   --profile 프리셋 표. 기준은 각 서비스의 공개 권장값 (graphtest TERMINAL.md, 이주형 정리)
 *   gaming    : NVIDIA GeForce NOW 1080p60 — 다운로드 25 Mbit/s 이상, 지연 80 ms 미만
 *               https://www.nvidia.com/en-us/geforce-now/system-reqs/
 *   streaming : YouTube Live H.264 1080p60 권장 영상 비트레이트 — 업로드 17 Mbit/s
 *               https://support.google.com/youtube/answer/2853702
 *   meeting   : Zoom 1080p — 업로드 3.8, 다운로드 3 Mbit/s 이상 (KB0058323),
 *               통계 기준 지연 150 ms·지터 40 ms·손실 2% 이하 (KB0070504)
 *   서비스 서버까지가 아니라 선택한 iperf3 서버까지의 경로를 UDP로 근사한 것이다.
 *   RTT p95와 응답 수 기준(95%)은 프로젝트에서 정했다.
 */
static const struct search_profile search_profiles[] = {
    /* name        min_up  min_down rtt_ms jitter strict loss */
    { "gaming",        0,    25e6,    80,    0,    1,    -1 },
    { "streaming",  17e6,       0,     0,    0,    0,    -1 },
    { "meeting",   3.8e6,     3e6,   150,   40,    0,     2 },
};

const struct search_profile *
iperf_search_profile(const char *name)
{
    size_t k;

    for (k = 0; k < sizeof(search_profiles) / sizeof(search_profiles[0]); k++)
        if (strcmp(name, search_profiles[k].name) == 0)
            return &search_profiles[k];
    return NULL;
}

/* 프리셋의 "미만" RTT 기준은 --max-rtt를 직접 주지 않았을 때만 적용 */
static int
search_strict_rtt(const struct iperf_test *t)
{
    return t->profile && t->profile->strict_rtt && t->max_rtt == t->profile->rtt_ms;
}

/*
 *   --profile 기준 판정 (손실·수신률·RTT 검사를 통과한 뒤)
 *   양방향이면 다운로드 쪽 통계·손실·수신률을 업로드와 같은 규칙으로 보고, 지터는 두 방향 중 큰 값.
 *   마지막으로 서비스 최소 처리량: 다운로드만 시험(-R)이면 received가 곧 다운로드 처리량.
 *   return : REASON_NONE이면 통과
 */
static int
search_profile_reason(const struct iperf_test *t, const struct search_cand *c, int i)
{
    const struct search_profile *p = t->profile;
    double jitter = c->jitter[i];

    if (t->bidirectional) {
        if (!isfinite(c->down_sent[i]) || !isfinite(c->down[i]) || !isfinite(c->down_loss[i]) ||
            !isfinite(c->down_jitter[i]) || !isfinite(c->jitter[i]))
            return REASON_DATA;
        if (t->max_loss >= 0 && c->down_loss[i] > t->max_loss)
            return REASON_DOWN_LOSS;
        if (c->down[i] < c->down_sent[i] * (1 - c->down_loss[i] / 100) * (1 - SEARCH_RECV_TOL))
            return REASON_DOWN_RATE;
        jitter = fmax(c->jitter[i], c->down_jitter[i]);
    }
    if (p->jitter_ms > 0 && jitter > p->jitter_ms)
        return REASON_JITTER;
    if (p->min_up > 0 && c->received[i] < p->min_up)
        return REASON_UP;
    if (p->min_down > 0 && (t->reverse ? c->received[i] : c->down[i]) < p->min_down)
        return REASON_DOWN;
    return REASON_NONE;
}

/* FAIL·HOLD 이유의 짧은 이름 (출력 괄호 안, -J fail_reason·hold_reason) */
static const char *
search_reason_code(const struct search_cand *c)
{
    static const char *codes[REASON_COUNT] = {
        "sent_rate", "loss", "rate", "steal", "rtt",
        "jitter", "upload", "download", "missing_data", "down_loss", "down_rate", "error"
    };
    return codes[c->reason];
}

/* --profile 이유의 설명 문장 (마지막 시험 값) */
static const char *
search_reason_text(const struct iperf_test *t, const struct search_cand *c)
{
    static char buf[128];
    const struct search_profile *p = t->profile;
    int k = c->runs - 1;

    switch (c->reason) {
    case REASON_JITTER:
        snprintf(buf, sizeof(buf), "jitter %.2f ms > %g ms",
                 fmax(c->jitter[k], isfinite(c->down_jitter[k]) ? c->down_jitter[k] : 0), p->jitter_ms);
        break;
    case REASON_UP:
        snprintf(buf, sizeof(buf), "upload %.3f Mbit/s below the %g Mbit/s service minimum",
                 c->received[k] / 1e6, p->min_up / 1e6);
        break;
    case REASON_DOWN:
        snprintf(buf, sizeof(buf), "download %.3f Mbit/s below the %g Mbit/s service minimum",
                 (t->reverse ? c->received[k] : c->down[k]) / 1e6, p->min_down / 1e6);
        break;
    case REASON_DATA:
        snprintf(buf, sizeof(buf), "download statistics missing in the bidirectional test");
        break;
    case REASON_DOWN_LOSS:
        snprintf(buf, sizeof(buf), "download loss %.2f%% > %g%%", c->down_loss[k], t->max_loss);
        break;
    case REASON_DOWN_RATE:
        snprintf(buf, sizeof(buf), "download received %.2f Mbit/s, below sent minus loss by more than %d%%",
                 c->down[k] / 1e6, (int) (SEARCH_RECV_TOL * 100));
        break;
    default:
        snprintf(buf, sizeof(buf), "-");
    }
    return buf;
}

/*
 *   후보 c->target을 최대 SEARCH_RUNS회 시험하고 판정한다.
 *   FAIL·HOLD가 나오면 나머지 시험은 판정을 바꾸지 못하므로 바로 멈춘다.
 */
static int
search_test_cand(struct iperf_test *test, int argc, char **argv, struct search_cand *c)
{
    int i, s;
    int quiet = test->json_output || search_live != NULL;   /* --live면 시험 줄 대신 화면 */

    if (search_live)
        search_live->current = c;
    c->verdict = VERDICT_PASS;
    for (i = 0; i < SEARCH_RUNS; i++) {
        /* steal이 높았던 시험은 결과를 버리고 SEARCH_STEAL_RETRIES번까지 다시 한다 */
        for (s = 0; ; s++) {
            int rr = search_run_retry(test, argc, argv, c, i);
            if (rr < 0)
                return -1;
            if (rr > 0) {
                c->runs = i;   /* 실패한 시험은 결과가 없으므로 세지 않는다 */
                c->verdict = VERDICT_HOLD;
                c->reason = REASON_ERROR;
                goto done;
            }
            if (c->steal[i] <= SEARCH_STEAL_MAX || s >= SEARCH_STEAL_RETRIES)
                break;
            if (search_live)
                search_draw(search_live, "STEAL");
            else if (!test->json_output)
                iperf_printf(test, "target %7.2f Mbit/s  %d/%d  CPU steal %.1f%% > %d%%, repeating\n",
                             c->target / 1e6, i + 1, SEARCH_RUNS, c->steal[i] * 100,
                             (int) (SEARCH_STEAL_MAX * 100));
        }
        c->runs = i + 1;
        /* --max-rtt를 안 쓰면 출력은 원래 형식 그대로 */
        if (!quiet && test->max_rtt < 0)
            iperf_printf(test, "target %7.2f Mbit/s  %d/%d  sent %7.2f  received %7.2f  loss %.2f%%\n",
                         c->target / 1e6, i + 1, SEARCH_RUNS,
                         c->sent[i] / 1e6, c->received[i] / 1e6, c->loss[i]);
        else if (!quiet) {
            char rtt[32];   /* 측정 못 했으면 "N/A" */
            if (c->rtt[i] < 0)
                snprintf(rtt, sizeof(rtt), "N/A");
            else
                snprintf(rtt, sizeof(rtt), "%.2f ms", c->rtt[i]);
            iperf_printf(test, "target %7.2f Mbit/s  %d/%d  sent %7.2f  received %7.2f  loss %.2f%%  rtt p95 %s\n",
                         c->target / 1e6, i + 1, SEARCH_RUNS,
                         c->sent[i] / 1e6, c->received[i] / 1e6, c->loss[i], rtt);
        }
        /* --profile: 판정에 쓰는 지터·다운로드 값도 보여 준다 */
        if (!quiet && test->profile) {
            if (test->bidirectional)
                iperf_printf(test, "  down received %7.2f  loss %.2f%%  jitter up/down %.2f/%.2f ms\n",
                             c->down[i] / 1e6, c->down_loss[i], c->jitter[i], c->down_jitter[i]);
            else if (test->profile->jitter_ms > 0)
                iperf_printf(test, "  jitter %.2f ms\n", c->jitter[i]);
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
        /* max_loss < 0 : --profile이 손실 기준을 안 둔 경우 (gaming, streaming) */
        if (test->max_loss >= 0 && c->loss[i] > test->max_loss) {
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
         *   양방향: 다운로드 쪽(서버 송신)도 목표 속도를 냈는지. 업로드 손실·수신률 검사 뒤에 둔다
         *   (과부하면 서버 송신도 막혀 목표를 못 내는데, 그때는 보류가 아니라 FAIL이 맞다)
         */
        if (test->bidirectional && isfinite(c->down_sent[i]) &&
            fabs(c->down_sent[i] - c->target) > c->target * SEARCH_RATE_TOL) {
            c->verdict = VERDICT_HOLD;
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
        if (test->max_rtt >= 0 && (c->rtt[i] > test->max_rtt ||
                                   (search_strict_rtt(test) && c->rtt[i] >= test->max_rtt))) {
            c->verdict = VERDICT_FAIL;
            c->reason = REASON_RTT;
            break;
        }
        /* --profile 기준 (양방향 다운로드, 지터, 서비스 최소 처리량) */
        if (test->profile && (c->reason = search_profile_reason(test, c, i)) != REASON_NONE) {
            c->verdict = (c->reason == REASON_DATA) ? VERDICT_HOLD : VERDICT_FAIL;
            break;
        }
        if (search_live && i + 1 < SEARCH_RUNS)
            search_draw(search_live, "WAIT");
    }
  done:
    if (c->verdict == VERDICT_PASS)
        c->median = median3(c->received, c->runs);

    if (search_live) {
        search_live->completed++;
        search_draw(search_live, search_verdict[c->verdict]);
    } else if (!test->json_output) {
        if (c->verdict == VERDICT_PASS)
            iperf_printf(test, "  PASS  median received %.2f Mbit/s\n", c->median / 1e6);
        else if (c->reason == REASON_ERROR)
            iperf_printf(test, "  HOLD  trial failed %d times at this rate; skipped (error)\n", SEARCH_RETRIES + 1);
        else if (c->reason == REASON_LOSS)
            iperf_printf(test, "  FAIL  loss %.2f%% > %g%% (loss)\n", c->loss[c->runs - 1], test->max_loss);
        else if (c->reason == REASON_RATE)
            iperf_printf(test, "  FAIL  received %.2f Mbit/s, below sent minus loss by more than %d%% (rate)\n",
                         c->received[c->runs - 1] / 1e6, (int) (SEARCH_RECV_TOL * 100));
        else if (c->verdict == VERDICT_FAIL && c->reason == REASON_RTT)
            iperf_printf(test, "  FAIL  RTT p95 %.2f ms > %g ms (rtt)\n", c->rtt[c->runs - 1], test->max_rtt);
        else if (c->reason == REASON_RTT)
            iperf_printf(test, "  HOLD  too few RTT probe replies (%d) to judge RTT (rtt)\n", c->replies[c->runs - 1]);
        else if (c->reason >= REASON_JITTER)
            iperf_printf(test, "  %s  %s (%s)\n", c->verdict == VERDICT_FAIL ? "FAIL" : "HOLD",
                         search_reason_text(test, c), search_reason_code(c));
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
 *   --profile 보고서 (graphtest의 이주형 구현을 옮김. RTT는 내장 프로브 값으로 바꿈)
 *   상태    : PASS(합격 후보 있음) → SUITABLE, HOLD가 있거나 상한이 요구량보다 낮음 → INCONCLUSIVE,
 *             나머지 → UNSUITABLE
 *   권장 조치 : 이유별로 대표 후보 하나씩. 같은 문장을 화면과 -J(recommendations)에 쓴다
 */
static void
profile_note(cJSON *notes, const char *code, int index, const char *finding, const char *action)
{
    cJSON *note = cJSON_CreateObject();

    cJSON_AddStringToObject(note, "code", code);
    if (index >= 0)
        cJSON_AddNumberToObject(note, "candidate", index + 1);
    cJSON_AddStringToObject(note, "finding", finding);
    cJSON_AddStringToObject(note, "action", action);
    cJSON_AddItemToArray(notes, note);
}

/* 서비스 최소 처리량보다 상한이 낮으면 판단 불가 */
static int
profile_capped(const struct iperf_test *t)
{
    return (double) t->max_bitrate < fmax(t->profile->min_up, t->profile->min_down);
}

static void
profile_guidance(struct iperf_test *t, const struct search_cand *c, int n, int best, cJSON *json)
{
    const struct search_profile *p = t->profile;
    const double minimum = fmax(p->min_up, p->min_down);
    cJSON *notes = cJSON_AddArrayToObject(json, "recommendations");
    char finding[192], evidence[256];
    int held = 0, highest = 0, example[REASON_COUNT], i, r;

    for (i = 0; i < n; i++) {
        if (c[i].verdict == VERDICT_HOLD) held++;
        if (c[i].target > c[highest].target) highest = i;
    }
    cJSON_AddStringToObject(json, "status", best >= 0 ? "PASS" : held ? "HOLD" : "NO_PASS");

    if (best >= 0) {
        snprintf(finding, sizeof(finding), "%.3f Mbps%s passed all %d trials.",
                 c[best].target / 1e6, t->bidirectional ? " per direction" : "", c[best].runs);
        profile_note(notes, "qualified", best, finding,
                     t->reverse ? "Check the same connection with GeForce NOW's network test." :
                     t->bidirectional ? "Verify both directions during a Zoom test call with video on." :
                     "Check upload headroom for audio and overhead before trying 17 Mbps video.");
    } else if (profile_capped(t)) {
        snprintf(finding, sizeof(finding), "Search cap %g Mbps is below the %g Mbps requirement.",
                 t->max_bitrate / 1e6, minimum / 1e6);
        profile_note(notes, "cap_low", -1, finding,
                     "Raise --max-bitrate above the requirement and repeat the test.");
    }

    /*
     *   이유별 대표 후보: 합격 후보보다 낮은 속도의 FAIL, 더 높은 후보가 넘은 최소 처리량 FAIL은
     *   망 문제가 아니므로 뺀다. 처리량 부족은 가장 높은 후보, 나머지는 가장 낮은 후보를 보여 준다.
     */
    for (r = 0; r < REASON_COUNT; r++)
        example[r] = -1;
    for (i = 0; i < n; i++) {
        const struct search_cand *a = &c[i];
        int low = a->reason == REASON_UP || a->reason == REASON_DOWN, prev = example[a->reason];
        if (a->verdict == VERDICT_PASS || (!a->runs && a->reason != REASON_ERROR))
            continue;
        if (low && (best >= 0 || profile_capped(t) || (a->target < minimum && i != highest)))
            continue;
        if (best >= 0 && a->verdict == VERDICT_FAIL && a->target <= c[best].target)
            continue;
        if (prev < 0 || (low ? a->target > c[prev].target : a->target < c[prev].target))
            example[a->reason] = i;
    }
    for (r = 0; r < REASON_COUNT; r++) {
        const struct search_cand *a;
        const char *code, *action;
        int k;
        if ((i = example[r]) < 0)
            continue;
        a = &c[i];
        k = a->runs - 1;
        code = search_reason_code(a);
        switch (r) {
        case REASON_RTT:
            if (a->verdict == VERDICT_HOLD) {
                code = "probe";
                snprintf(finding, sizeof(finding), "Too few RTT probe replies (%d) to judge RTT.", a->replies[k]);
                action = "Check that UDP server port + 1 (default 5202) is open and repeat.";
            } else {
                snprintf(finding, sizeof(finding), "RTT p95 %.3f ms (need %s%g ms).",
                         a->rtt[k], search_strict_rtt(t) ? "<" : "<=", t->max_rtt);
                action = "Pause other transfers and compare RTT at the same load over Ethernet.";
            }
            break;
        case REASON_JITTER:
            snprintf(finding, sizeof(finding), "Jitter up/down %.3f/%.3f ms (limit %g ms).",
                     a->jitter[k], a->down_jitter[k], p->jitter_ms);
            action = "Pause background uploads and repeat the bidirectional test.";
            break;
        case REASON_LOSS:
        case REASON_DOWN_LOSS:
            code = "loss";
            snprintf(finding, sizeof(finding), "%s loss %.4f%% (limit %g%%).",
                     t->reverse || r == REASON_DOWN_LOSS ? "Download" : "Upload",
                     r == REASON_DOWN_LOSS ? a->down_loss[k] : a->loss[k], t->max_loss);
            action = "Compare loss at a lower load and on a wired connection.";
            break;
        case REASON_UP:
        case REASON_DOWN:
            snprintf(finding, sizeof(finding), "%s %.4f Mbps (need >=%g Mbps).",
                     r == REASON_UP ? "Upload" : "Download",
                     (r == REASON_DOWN && t->bidirectional ? a->down[k] : a->received[k]) / 1e6,
                     (r == REASON_UP ? p->min_up : p->min_down) / 1e6);
            action = t->reverse ? "Pause downloads and try a lower cloud gaming resolution." :
                     t->bidirectional ? "Pause other transfers and retest. Try a lower Zoom video resolution." :
                     "Pause other uploads or lower the encoder resolution and bitrate.";
            break;
        case REASON_RATE:
        case REASON_DOWN_RATE:
            code = "delivery";
            snprintf(finding, sizeof(finding), "%s delivery below the loss-adjusted rate.",
                     t->reverse || r == REASON_DOWN_RATE ? "Download" : "Upload");
            action = "Repeat with a longer -t and compare sender and receiver rates.";
            break;
        case REASON_STEAL:
            code = "cpu";
            snprintf(finding, sizeof(finding), "CPU steal %.2f%% after retries.", a->steal[k] * 100);
            action = "Repeat on a less busy VM before judging network quality.";
            break;
        case REASON_DATA:
            snprintf(finding, sizeof(finding), "Incomplete bidirectional statistics.");
            action = "Check both iperf3 versions and repeat with -J.";
            break;
        case REASON_ERROR:
            snprintf(finding, sizeof(finding), "Trial failed %d times (connection lost under load).",
                     SEARCH_RETRIES + 1);
            action = "Lower --max-bitrate or retest later; heavy overload can break the control connection.";
            break;
        default:
            code = "sender";
            snprintf(finding, sizeof(finding), "Sender missed the %.3f Mbps target.", a->target / 1e6);
            action = "Check sender CPU load and pacing before repeating the test.";
        }
        snprintf(evidence, sizeof(evidence), "%s at %.3f Mbps, trial %d: %s",
                 a->verdict == VERDICT_FAIL ? "FAIL" : "HOLD", a->target / 1e6,
                 r == REASON_ERROR ? a->runs + 1 : k + 1, finding);
        profile_note(notes, code, i, evidence, action);
    }
}

/* 합격 후보의 3회 중 가장 나쁜 값 (RTT·지터·손실은 클수록 나쁨). 음수(측정 못 함)는 건너뜀 */
static double
report_peak(const double *v, int n)
{
    double peak = NAN;
    int i;

    for (i = 0; i < n; i++)
        if (isfinite(v[i]) && v[i] >= 0 && !(peak >= v[i]))
            peak = v[i];
    return peak;
}

enum report_rule { AT_LEAST, AT_MOST, BELOW };

static void
report_metric(struct iperf_test *t, const char *label, double value,
              const char *unit, enum report_rule rule, double limit)
{
    char text[48], required[48];
    int pass = rule == AT_LEAST ? value >= limit : rule == BELOW ? value < limit : value <= limit;

    snprintf(required, sizeof(required), "%s%g %s",
             rule == AT_LEAST ? ">=" : rule == BELOW ? "<" : "<=", limit, unit);
    if (isfinite(value))
        snprintf(text, sizeof(text), "%.3f %s", value, unit);
    else
        snprintf(text, sizeof(text), "--");
    iperf_printf(t, "%-18s%-16s%-15s%s\n", label, text, required,
                 !isfinite(value) ? "HOLD" : pass ? "PASS" : "FAIL");
}

/* 루프백 서버면 인터넷 품질이 아니라는 안내를 붙인다 */
static int
report_loopback(const char *host)
{
    struct in_addr v4;
    struct in6_addr v6;

    if (!host)
        return 0;
    if (inet_pton(AF_INET, host, &v4) == 1)
        return (ntohl(v4.s_addr) >> 24) == 127;
    if (inet_pton(AF_INET6, host, &v6) == 1)
        return IN6_IS_ADDR_LOOPBACK(&v6) || (IN6_IS_ADDR_V4MAPPED(&v6) && v6.s6_addr[12] == 127);
    return !strcmp(host, "localhost");
}

static void
report_settings(struct iperf_test *t, int passed, int uncertain, double upload)
{
    iperf_printf(t, "\n[Recommended Settings]\n");
    if (uncertain)
        iperf_printf(t, "- Repeat the test before choosing a quality setting.\n");
    else if (t->bidirectional)
        iperf_printf(t, "- Video Quality     : %s\n",
                     passed ? "Full HD (1080p), if available" : "Try a call with HD off");
    else if (t->reverse) {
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
    } else
        iperf_printf(t, "- Retest at a lower bitrate before streaming live.\n");
}

/*
 *   텍스트 보고서. 합격이면 선택 후보, 아니면 가장 높은 부하의 후보 하나로 일관되게 보여 준다.
 */
static void
profile_report(struct iperf_test *t, const struct search_cand *c, int n, int best, int at_max)
{
    const struct search_profile *p = t->profile;
    const char *line = "======================================================";
    const char *name = t->reverse ? "Gaming" : t->bidirectional ? "Meeting" : "Streaming";
    const char *service = t->reverse ? "NVIDIA GeForce NOW" : t->bidirectional ? "Zoom" : "YouTube Live";
    const char *quality = t->reverse ? "1080p / 60 FPS" : t->bidirectional ? "1080p HD" : "1080p / 60 FPS / H.264";
    cJSON *summary = cJSON_CreateObject(), *notes, *note;
    const struct search_cand *a;
    const char *status, *result, *host = t->server_hostname;
    int idx = best, k, i, held, capped, valid, local, uncertain;
    double rx, down, rtt;

    if (!summary)
        return;
    profile_guidance(t, c, n, best, summary);
    notes = cJSON_GetObjectItem(summary, "recommendations");
    /* 합격이 없으면 결과가 있는(runs > 0) 후보 중 가장 높은 부하 */
    if (idx < 0)
        for (i = 0; i < n; i++)
            if (c[i].runs > 0 && (idx < 0 || c[i].target > c[idx].target))
                idx = i;
    if (idx < 0) {
        iperf_printf(t, "\nNo trial produced results; the %s profile could not be judged (INCONCLUSIVE).\n", p->name);
        cJSON_Delete(summary);
        return;
    }
    a = &c[idx];
    k = a->runs - 1;
    status = cJSON_GetStringValue(cJSON_GetObjectItem(summary, "status"));
    held = status && !strcmp(status, "HOLD");
    capped = profile_capped(t);
    result = best >= 0 ? "SUITABLE" : held || capped ? "INCONCLUSIVE" : "UNSUITABLE";
    rx = best >= 0 ? a->median : a->received[k];
    down = t->reverse ? rx : best >= 0 ? median3(a->down, a->runs) : a->down[k];
    rtt = best >= 0 ? report_peak(a->rtt, a->runs) : (a->rtt[k] >= 0 ? a->rtt[k] : NAN);
    valid = isfinite(rtt);
    local = report_loopback(host);
    uncertain = best < 0 && (held || capped);

    iperf_printf(t, "\n%s\n              NETWORK PERFORMANCE REPORT\n%s\n\n", line, line);
    iperf_printf(t, "%-21s%s\n%-21s%s\n%-21s%s\n", "Profile", name, "Service", service,
                 "Target Quality", quality);
    iperf_printf(t, "%-21s%s%s\n", "Test Server", host ? host : "Unknown", local ? " (loopback)" : "");
    iperf_printf(t, "\n[Performance]\n%-18s%-16s%-15s%s\n", "", "Measured", "Required", "Status");
    if (p->min_up > 0)
        report_metric(t, "Upload", rx / 1e6, "Mbps", AT_LEAST, p->min_up / 1e6);
    if (p->min_down > 0)
        report_metric(t, "Download", down / 1e6, "Mbps", AT_LEAST, p->min_down / 1e6);
    if (t->max_rtt >= 0)
        report_metric(t, "RTT p95", rtt, "ms", search_strict_rtt(t) ? BELOW : AT_MOST, t->max_rtt);
    if (p->jitter_ms > 0) {
        report_metric(t, "Upload jitter", best >= 0 ? report_peak(a->jitter, a->runs) : a->jitter[k],
                      "ms", AT_MOST, p->jitter_ms);
        report_metric(t, "Download jitter", best >= 0 ? report_peak(a->down_jitter, a->runs) : a->down_jitter[k],
                      "ms", AT_MOST, p->jitter_ms);
    }
    if (t->max_loss >= 0) {
        report_metric(t, t->reverse ? "Download loss" : "Upload loss",
                      best >= 0 ? report_peak(a->loss, a->runs) : a->loss[k], "%", AT_MOST, t->max_loss);
        if (t->bidirectional)
            report_metric(t, "Download loss", best >= 0 ? report_peak(a->down_loss, a->runs) : a->down_loss[k],
                          "%", AT_MOST, t->max_loss);
    }
    iperf_printf(t, "\n%-21s%s\n\n[Analysis]\n", "Overall Result", result);
    if (local)
        iperf_printf(t, "- Local test only. Internet performance was not measured.\n");
    if (best >= 0) {
        iperf_printf(t, "- The tested path met the %s targets for %s.\n", service, quality);
        if (!t->reverse && !t->bidirectional)
            iperf_printf(t, "- Median upload was %.2fx the recommended video bitrate.\n", rx / p->min_up);
        else {
            if (p->min_up > 0)
                iperf_printf(t, "- Upload margin above the minimum: %.3f Mbps.\n", (rx - p->min_up) / 1e6);
            iperf_printf(t, "- Download margin above the minimum: %.3f Mbps.\n", (down - p->min_down) / 1e6);
            if (valid)
                iperf_printf(t, "- RTT p95 margin at the worst trial: %.3f ms.\n", t->max_rtt - rtt);
        }
        iperf_printf(t, "- The selected test load was %.3f Mbps%s (candidate #%d).\n",
                     a->target / 1e6, t->bidirectional ? " per direction" : "", idx + 1);
    } else {
        iperf_printf(t, "- Showing the highest tested load, %.3f Mbps (trial %d).\n", a->target / 1e6, a->runs);
        if (!uncertain && p->min_up > 0 && rx < p->min_up)
            iperf_printf(t, "- Upload fell short by %.3f Mbps.\n", (p->min_up - rx) / 1e6);
        if (!uncertain && p->min_down > 0 && down < p->min_down)
            iperf_printf(t, "- Download fell short by %.3f Mbps.\n", (p->min_down - down) / 1e6);
    }
    if (at_max)
        iperf_printf(t, "- All %d trials at the %g Mbps cap passed. Capacity may be higher.\n",
                     SEARCH_RUNS, t->max_bitrate / 1e6);
    cJSON_ArrayForEach(note, notes) {
        const char *code = cJSON_GetStringValue(cJSON_GetObjectItem(note, "code"));
        const char *finding = cJSON_GetStringValue(cJSON_GetObjectItem(note, "finding"));
        if (code && finding && strcmp(code, "qualified"))
            iperf_printf(t, "- %s\n", finding);
    }
    report_settings(t, best >= 0, uncertain, rx);
    iperf_printf(t, "\n[Recommendation]\n");
    if (local)
        iperf_printf(t, "- Retest with a remote server before using these settings.\n");
    if (best >= 0 && !t->reverse && !t->bidirectional)
        iperf_printf(t, "- Use the video bitrate above, not the test load.\n"
                        "- Other devices sharing the connection can affect stability.\n");
    /* 같은 조치 문장은 한 번만 (이유가 달라도 조치가 같을 수 있다) */
    cJSON_ArrayForEach(note, notes) {
        const char *action = cJSON_GetStringValue(cJSON_GetObjectItem(note, "action"));
        cJSON *prev;
        int dup = 0;
        for (prev = notes->child; prev && prev != note; prev = prev->next)
            if (action && !strcmp(action, cJSON_GetStringValue(cJSON_GetObjectItem(prev, "action"))))
                dup = 1;
        if (action && !dup)
            iperf_printf(t, "- %s\n", action);
    }
    if (valid && best < 0 && t->max_rtt >= 0 && rtt > t->max_rtt)
        iperf_printf(t, "- Check router QoS settings.\n- Compare with a closer test server.\n");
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
    static const char *names[] = { "PASS", "FAIL", "HOLD" };
    cJSON *top = cJSON_CreateObject(), *srch = cJSON_CreateObject();
    cJSON *cands = cJSON_CreateArray();
    char *str;
    int i, k;

    /* --profile: 프리셋·방향·기준, 판정 상태와 권장 조치 */
    if (test->profile) {
        const struct search_profile *p = test->profile;
        cJSON_AddStringToObject(srch, "profile", p->name);
        cJSON_AddStringToObject(srch, "direction",
                                test->bidirectional ? "up+down" : test->reverse ? "down" : "up");
        if (p->min_up > 0)
            cJSON_AddNumberToObject(srch, "min_upload_bps", p->min_up);
        if (p->min_down > 0)
            cJSON_AddNumberToObject(srch, "min_download_bps", p->min_down);
        if (p->jitter_ms > 0)
            cJSON_AddNumberToObject(srch, "max_jitter_ms", p->jitter_ms);
        cJSON_AddBoolToObject(srch, "strict_rtt", search_strict_rtt(test));
        cJSON_AddNumberToObject(srch, "payload_bytes", test->settings->blksize);
        profile_guidance(test, c, n, best, srch);
    }
    if (test->max_loss >= 0)
        cJSON_AddNumberToObject(srch, "max_loss", test->max_loss);
    else
        cJSON_AddNullToObject(srch, "max_loss");
    cJSON_AddNumberToObject(srch, "max_bitrate", (double) test->max_bitrate);
    if (test->max_rtt >= 0)
        cJSON_AddNumberToObject(srch, "max_rtt", test->max_rtt);
    for (i = 0; i < n; i++) {
        cJSON *jc = cJSON_CreateObject(), *runs = cJSON_CreateArray();
        cJSON_AddNumberToObject(jc, "target_bits_per_second", c[i].target);
        cJSON_AddStringToObject(jc, "verdict", names[c[i].verdict]);
        if (c[i].verdict == VERDICT_FAIL)
            cJSON_AddStringToObject(jc, "fail_reason", search_reason_code(&c[i]));
        if (c[i].verdict == VERDICT_HOLD)
            cJSON_AddStringToObject(jc, "hold_reason", search_reason_code(&c[i]));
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
            /* --profile: 지터, 양방향이면 다운로드 쪽 */
            if (test->profile) {
                cJSON_AddNumberToObject(jr, "jitter_ms", c[i].jitter[k]);
                if (test->bidirectional) {
                    cJSON_AddNumberToObject(jr, "download_sent_bps", c[i].down_sent[k]);
                    cJSON_AddNumberToObject(jr, "download_received_bps", c[i].down[k]);
                    cJSON_AddNumberToObject(jr, "download_lost_percent", c[i].down_loss[k]);
                    cJSON_AddNumberToObject(jr, "download_jitter_ms", c[i].down_jitter[k]);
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
        if (test->profile && test->bidirectional)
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

/*
 *   이분 탐색에서 "이 속도까지는 망이 버틴다"로 볼 후보: PASS, 또는 --profile의
 *   최소 처리량 FAIL(up/down). 후자는 시험 부하가 서비스 요구량보다 낮을 뿐이라 위로 올라가야 한다.
 */
static int
search_bound_ok(const struct search_cand *c)
{
    return c->verdict == VERDICT_PASS ||
           (c->verdict == VERDICT_FAIL && (c->reason == REASON_UP || c->reason == REASON_DOWN));
}

static int
search_run_all(struct iperf_test *test, int argc, char **argv)
{
    struct search_cand c[SEARCH_MAX_CANDS];
    int n = 0, i, best = -1, top_pass = -1, at_max;
    double max = (double) test->max_bitrate;
    double lo, hi;

    memset(c, 0, sizeof(c));
    if (search_live)
        search_live->candidates = c;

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
        if (search_bound_ok(&c[i]))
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
            if (search_bound_ok(&c[n]))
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
    at_max = (c[3].verdict == VERDICT_PASS);

    /* --live: 마지막 화면(DONE)을 남기고 그 아래에 결과를 이어서 출력한다 */
    if (search_live) {
        search_live->best = best;
        search_draw(search_live, "DONE");
        iperf_printf(test, "\n");
    }
    if (test->json_output)
        search_print_json(test, c, n, best, at_max);
    else if (test->profile)
        profile_report(test, c, n, best, at_max);
    else {
        /* 기준 설명: --max-rtt를 안 쓰면 원래 문구 그대로 */
        char crit[64];
        if (test->max_rtt >= 0)
            snprintf(crit, sizeof(crit), "loss <= %g%%, RTT p95 <= %g ms", test->max_loss, test->max_rtt);
        else
            snprintf(crit, sizeof(crit), "loss <= %g%%", test->max_loss);
        /*
         *   결과 막대 표는 --live 여부와 관계없이 출력한다.
         *   --live    : 실시간 화면은 시험 순서·0.2초 속도라 후보별 최종 비교가 안 보임
         *               → DONE 화면 아래에 이어서 출력 (화면이 위로 스크롤됨)
         */
        search_print_chart(test, c, n, best);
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

/*
 *   탐색 진입점. --live면 화면 상태를 준비하고, 어떤 경로로 끝나든 search_live를 NULL로 되돌린다.
 *   \033[2J : 화면 지우기 (탐색 시작 때 한 번)
 */
int
iperf_search_run(struct iperf_test *test, int argc, char **argv)
{
    struct search_view live;
    int rc;

    if (test->live) {
        memset(&live, 0, sizeof(live));
        live.test = test;
        live.best = -1;
        live.color = search_use_color(test);
        search_live = &live;
        fputs("\033[2J", test->outfile);
    }
    rc = search_run_all(test, argc, argv);
    search_live = NULL;
    return rc;
}
