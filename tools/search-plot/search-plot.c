/*
 * search-plot: iperf3 --search -J 결과(JSON)를 SVG 그래프로 그린다.
 *
 *   사용법 : search-plot RESULT.json --out GRAPH.svg
 *   만드는 법 : 저장소 최상위에서 ./configure 후 make -C tools/search-plot
 *
 *   측정(iperf3)과 그리기(이 도구)를 나눠, iperf3 본체 코드는 건드리지 않는다.
 *   그래프는 "칸(panel)" 단위라서 --max-delay가 생기면 지연 칸을 하나 더 붙이면 된다.
 *
 *   칸 1 (받은 속도) : 가로 = 목표 속도, 세로 = 받은 속도. 대각선 = 보낸 만큼 받음.
 *                       점이 대각선 아래로 꺾이는 곳이 병목이다.
 *   칸 2 (손실률)     : 가로 = 목표 속도, 세로 = 손실률. 가로선 = --max-loss 기준.
 *   공통             : 점 색 = PASS 초록 / FAIL 빨강 / HOLD 회색, 점 안 숫자 = 시험 순서,
 *                       세로 점선 = --max-bitrate 상한, 주황 고리 = 선택한 속도.
 */
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cjson.h"

#define MAX_CANDS 64

/*
 *   후보 하나(목표 속도 하나)의 시험 결과
 *   target   : 목표 속도 (bit/s)
 *   received : 대표 받은 속도. PASS면 중앙값, 아니면 마지막 시험 값 (판정에 쓰인 시험)
 *   loss     : 시험들 중 가장 큰 손실률 (%) — FAIL(loss)의 근거가 된 값
 *   verdict  : "PASS" / "FAIL" / "HOLD"
 *   reason   : FAIL·HOLD 이유 ("loss", "rate", "steal", "sent_rate"), 없으면 ""
 *   runs     : 실제로 돌린 시험 수 (FAIL이 나면 남은 시험은 생략된다)
 */
typedef struct {
    double target, received, loss;
    char verdict[8], reason[16];
    int runs;
} Cand;

typedef struct {
    double max_loss, max_bitrate, selected;   /* selected : 선택 속도, 없으면 NAN */
    int max_reached;                          /* 1 = 상한까지 합격 (더 높을 수 있음) */
    int n;
    Cand c[MAX_CANDS];
} Search;

static void die(const char *msg)
{
    fprintf(stderr, "search-plot: %s\n", msg);
    exit(1);
}

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "search-plot: %s: %s\n", path, strerror(errno));
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    rewind(f);
    char *buf = malloc(size + 1);
    if (!buf || fread(buf, 1, size, f) != (size_t) size) die("could not read input");
    buf[size] = '\0';
    fclose(f);
    return buf;
}

/* key가 숫자면 그 값, 없거나 숫자가 아니면 fallback */
static double num(const cJSON *obj, const char *key, double fallback)
{
    const cJSON *it = cJSON_GetObjectItem(obj, key);
    return cJSON_IsNumber(it) ? it->valuedouble : fallback;
}

static void str(const cJSON *obj, const char *key, char *out, size_t size)
{
    const cJSON *it = cJSON_GetObjectItem(obj, key);
    snprintf(out, size, "%s", cJSON_IsString(it) ? it->valuestring : "");
}

/* iperf3 -J 출력의 {"search": {...}} 객체를 Search struct로 옮긴다 */
static void load(const char *path, Search *s)
{
    char *text = read_file(path);
    cJSON *root = cJSON_Parse(text);
    if (!root) die("input is not JSON (iperf3 -J output expected)");
    const cJSON *srch = cJSON_GetObjectItem(root, "search");
    if (!cJSON_IsObject(srch)) die("no \"search\" object (run iperf3 with --search -J)");

    s->max_loss = num(srch, "max_loss", NAN);
    s->max_bitrate = num(srch, "max_bitrate", NAN);
    s->selected = num(srch, "selected_target_bits_per_second", NAN);
    s->max_reached = cJSON_IsTrue(cJSON_GetObjectItem(srch, "max_bitrate_reached"));
    if (!(s->max_bitrate > 0)) die("max_bitrate missing");

    const cJSON *cands = cJSON_GetObjectItem(srch, "candidates"), *jc;
    s->n = 0;
    cJSON_ArrayForEach(jc, cands) {
        if (s->n == MAX_CANDS) break;
        Cand *c = &s->c[s->n++];
        memset(c, 0, sizeof *c);
        c->target = num(jc, "target_bits_per_second", 0);
        str(jc, "verdict", c->verdict, sizeof c->verdict);
        str(jc, "fail_reason", c->reason, sizeof c->reason);
        if (!c->reason[0]) str(jc, "hold_reason", c->reason, sizeof c->reason);
        c->received = num(jc, "median_received_bits_per_second", NAN);
        const cJSON *jr;
        cJSON_ArrayForEach(jr, cJSON_GetObjectItem(jc, "runs")) {
            double loss = num(jr, "lost_percent", 0);
            c->loss = c->runs ? fmax(c->loss, loss) : loss;
            if (strcmp(c->verdict, "PASS") != 0)      /* PASS가 아니면 마지막 시험이 판정 근거 */
                c->received = num(jr, "received_bits_per_second", NAN);
            c->runs++;
        }
    }
    if (s->n == 0) die("no candidates in search result");
    cJSON_Delete(root);
    free(text);
}

/* ---------- SVG ---------- */

enum { W = 820, LEFT = 90, RIGHT = 760 };

/*
 *   그래프 한 칸의 위치와 축 범위
 *   top, bottom : 칸의 위·아래 y 좌표 (px)
 *   ymax        : 세로축 최댓값 (데이터 단위)
 */
typedef struct {
    double top, bottom, ymax;
} Panel;

static double px_x(const Search *s, double bps)
{
    return LEFT + (RIGHT - LEFT) * bps / s->max_bitrate;
}

static double px_y(const Panel *p, double v)
{
    return p->bottom - (p->bottom - p->top) * v / p->ymax;
}

static const char *color(const Cand *c)
{
    if (!strcmp(c->verdict, "PASS")) return "#2e9e6b";
    if (!strcmp(c->verdict, "FAIL")) return "#d9534f";
    return "#6b7c93";
}

/* 눈금이 읽기 쉬운 값(1, 2, 5 × 10^k)이 되도록 축 최댓값을 올린다 */
static double nice_max(double v)
{
    if (!(v > 0)) return 1;
    double e = pow(10, floor(log10(v)));
    double steps[] = {1, 2, 2.5, 5, 10};
    for (int i = 0; i < 5; ++i)
        if (v <= steps[i] * e) return steps[i] * e;
    return 10 * e;
}

static void axes(FILE *f, const Search *s, const Panel *p, const char *ylabel, int x_labels)
{
    for (int t = 0; t <= 4; ++t) {
        double v = p->ymax * t / 4, y = px_y(p, v);
        fprintf(f, "<path d=\"M%d %.1f H%d\" stroke=\"#e3e8ee\"/>\n"
                   "<text x=\"%d\" y=\"%.1f\" text-anchor=\"end\">%g</text>\n",
                LEFT, y, RIGHT, LEFT - 8, y + 4, v);
    }
    fprintf(f, "<path d=\"M%d %.1f V%.1f H%d\" fill=\"none\" stroke=\"#59677a\"/>\n",
            LEFT, p->top, p->bottom, RIGHT);
    fprintf(f, "<text transform=\"translate(28 %.1f) rotate(-90)\" text-anchor=\"middle\">%s</text>\n",
            (p->top + p->bottom) / 2, ylabel);
    if (!x_labels) return;
    for (int t = 0; t <= 4; ++t) {
        double bps = s->max_bitrate * t / 4, x = px_x(s, bps);
        fprintf(f, "<path d=\"M%.1f %.1f v5\" stroke=\"#59677a\"/>\n"
                   "<text x=\"%.1f\" y=\"%.1f\" text-anchor=\"middle\">%g</text>\n",
                x, p->bottom, x, p->bottom + 20, bps / 1e6);
    }
}

/* 상한 세로선과 선택 속도 표시: 두 칸에 같은 x로 그린다 */
static void markers(FILE *f, const Search *s, const Panel *p)
{
    double xm = px_x(s, s->max_bitrate);
    fprintf(f, "<path d=\"M%.1f %.1f V%.1f\" stroke=\"#59677a\" stroke-dasharray=\"4 4\"/>\n",
            xm, p->top, p->bottom);
    if (isfinite(s->selected))
        fprintf(f, "<path d=\"M%.1f %.1f V%.1f\" stroke=\"#f0a030\" stroke-width=\"2\" "
                   "stroke-dasharray=\"6 4\"/>\n", px_x(s, s->selected), p->top, p->bottom);
}

/* 후보 점: 색 = 판정, 숫자 = 시험 순서, 마우스를 올리면 값이 보인다 */
static void points(FILE *f, const Search *s, const Panel *p, int loss_panel)
{
    for (int i = 0; i < s->n; ++i) {
        const Cand *c = &s->c[i];
        double v = loss_panel ? c->loss : c->received / 1e6;
        if (!isfinite(v)) continue;
        double x = px_x(s, c->target), y = px_y(p, fmin(v, p->ymax));
        if (v > p->ymax)                       /* 축 밖으로 넘친 점: 맨 위에 두고 실제 값을 적는다 */
            fprintf(f, "<text x=\"%.1f\" y=\"%.1f\" text-anchor=\"middle\" fill=\"%s\">▲ %.3g</text>\n",
                    x, y - 15, color(c), v);
        if (isfinite(s->selected) && c->target == s->selected)
            fprintf(f, "<circle cx=\"%.1f\" cy=\"%.1f\" r=\"15\" fill=\"none\" "
                       "stroke=\"#f0a030\" stroke-width=\"3\"/>\n", x, y);
        fprintf(f, "<g><title>#%d %g Mbit/s: %s%s%s%s | received %.2f Mbit/s | loss %.2f%% | runs %d</title>"
                   "<circle cx=\"%.1f\" cy=\"%.1f\" r=\"10\" fill=\"%s\" stroke=\"white\" stroke-width=\"1.5\"/>"
                   "<text x=\"%.1f\" y=\"%.1f\" text-anchor=\"middle\" fill=\"white\" font-size=\"11\" "
                   "font-weight=\"bold\">%d</text></g>\n",
                i + 1, c->target / 1e6, c->verdict, c->reason[0] ? " (" : "", c->reason,
                c->reason[0] ? ")" : "", c->received / 1e6, c->loss, c->runs,
                x, y, color(c), x, y + 4, i + 1);
    }
}

static void render(FILE *f, const Search *s)
{
    double mbps = s->max_bitrate / 1e6, max_recv = 0, max_loss = 0;
    for (int i = 0; i < s->n; ++i) {
        if (isfinite(s->c[i].received)) max_recv = fmax(max_recv, s->c[i].received / 1e6);
        max_loss = fmax(max_loss, s->c[i].loss);
    }
    Panel recv = {110, 330, nice_max(fmax(mbps, max_recv))};
    /*
     *   손실 축 범위: 기준(--max-loss) 근처가 잘 보여야 한다.
     *   아래 끝 : 기준의 2배 (기준선이 바닥에 붙지 않게)
     *   위 끝   : 기준의 10배, 최소 5% (50%짜리 점 때문에 1% 기준이 바닥에 묻히지 않게)
     *   위 끝을 넘는 점은 points()가 맨 위에 그리고 값을 적는다.
     */
    double loss_cap = fmax(10 * s->max_loss, 5);
    Panel loss = {385, 545, nice_max(fmax(fmin(max_loss, loss_cap), 2 * s->max_loss))};
    int H = 640;

    fprintf(f, "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"%d\" height=\"%d\" "
               "viewBox=\"0 0 %d %d\" role=\"img\" aria-labelledby=\"title\">\n"
               "<title id=\"title\">iperf3 --search result</title>\n"
               "<rect width=\"%d\" height=\"%d\" fill=\"white\"/>\n"
               "<g font-family=\"sans-serif\" fill=\"#1f2933\" font-size=\"13\">\n",
            W, H, W, H, W, H);
    fprintf(f, "<text x=\"%d\" y=\"36\" font-size=\"22\" font-weight=\"bold\">iperf3 --search 결과</text>\n", LEFT);
    if (isfinite(s->selected))
        fprintf(f, "<text x=\"%d\" y=\"62\">선택 %g Mbit/s · --max-loss %g%% · --max-bitrate %g Mbit/s%s</text>\n",
                LEFT, s->selected / 1e6, s->max_loss, mbps,
                s->max_reached ? " · 상한까지 합격 (더 높을 수 있음)" : "");
    else
        fprintf(f, "<text x=\"%d\" y=\"62\">합격한 속도 없음 · --max-loss %g%% · --max-bitrate %g Mbit/s</text>\n",
                LEFT, s->max_loss, mbps);

    /* 칸 1: 받은 속도 */
    fprintf(f, "<text x=\"%d\" y=\"%.0f\" font-weight=\"bold\">받은 속도</text>\n", LEFT, recv.top - 12);
    axes(f, s, &recv, "받은 속도 (Mbit/s)", 0);
    /* 대각선: 보낸 만큼 받음. 글자는 후보 점(25%부터)이 없는 왼쪽 아래에 선을 따라 기울여 쓴다 */
    double d = fmin(mbps, recv.ymax);
    double x0 = px_x(s, 0), y0 = px_y(&recv, 0), x1 = px_x(s, d * 1e6), y1 = px_y(&recv, d);
    double angle = atan2(y1 - y0, x1 - x0) * 180 / M_PI;
    fprintf(f, "<path d=\"M%.1f %.1f L%.1f %.1f\" stroke=\"#9aa7b4\" stroke-dasharray=\"2 4\"/>\n"
               "<text transform=\"translate(%.1f %.1f) rotate(%.1f)\" fill=\"#7b8794\" "
               "font-size=\"12\">보낸 만큼 받음</text>\n",
            x0, y0, x1, y1, x0 + 14, y0 - 6, angle);
    markers(f, s, &recv);
    points(f, s, &recv, 0);

    /* 칸 2: 손실률 */
    fprintf(f, "<text x=\"%d\" y=\"%.0f\" font-weight=\"bold\">손실률</text>\n", LEFT, loss.top - 12);
    axes(f, s, &loss, "손실률 (%)", 1);
    double yl = px_y(&loss, s->max_loss);
    fprintf(f, "<path d=\"M%d %.1f H%d\" stroke=\"#d9534f\" stroke-dasharray=\"6 4\"/>\n"
               "<text x=\"%d\" y=\"%.1f\" fill=\"#d9534f\" text-anchor=\"end\">--max-loss %g%%</text>\n",
            LEFT, yl, RIGHT, RIGHT - 4, yl - 6, s->max_loss);
    markers(f, s, &loss);
    points(f, s, &loss, 1);
    fprintf(f, "<text x=\"%d\" y=\"%.0f\" text-anchor=\"middle\">목표 속도 (Mbit/s)</text>\n",
            (LEFT + RIGHT) / 2, loss.bottom + 42);

    /* 범례 */
    const char *names[] = {"PASS", "FAIL", "HOLD"}, *cols[] = {"#2e9e6b", "#d9534f", "#6b7c93"};
    int lx = LEFT;
    for (int i = 0; i < 3; ++i, lx += 90)
        fprintf(f, "<circle cx=\"%d\" cy=\"615\" r=\"7\" fill=\"%s\"/>"
                   "<text x=\"%d\" y=\"620\">%s</text>\n", lx, cols[i], lx + 12, names[i]);
    fprintf(f, "<circle cx=\"%d\" cy=\"615\" r=\"9\" fill=\"none\" stroke=\"#f0a030\" stroke-width=\"3\"/>"
               "<text x=\"%d\" y=\"620\">선택</text>\n", lx + 5, lx + 20);
    fprintf(f, "<text x=\"%d\" y=\"620\" fill=\"#7b8794\">점 숫자 = 시험 순서 · 세로 점선 = 상한</text>\n", lx + 80);
    fputs("</g>\n</svg>\n", f);
}

int main(int argc, char **argv)
{
    if (argc != 4 || strcmp(argv[2], "--out") != 0) {
        fprintf(stderr, "Usage: search-plot RESULT.json --out GRAPH.svg\n"
                        "  RESULT.json : output of iperf3 -c HOST -u --search ... -J\n");
        return 2;
    }
    Search s;
    load(argv[1], &s);

    /* 기존 그래프를 실수로 덮어쓰지 않게, 파일이 없을 때만 만든다 ("x" = 있으면 실패) */
    FILE *f = fopen(argv[3], "wx");
    if (!f) {
        fprintf(stderr, "search-plot: %s: %s\n", argv[3],
                errno == EEXIST ? "output already exists (use a new file name)" : strerror(errno));
        return 1;
    }
    render(f, &s);
    if (fclose(f) != 0) die("could not write SVG");
    printf("Saved search graph: %s\n", argv[3]);
    return 0;
}
