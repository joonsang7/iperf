#include "qos.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    double sent[TRIALS], max_loss, p95;
    int replies, rate_valid;
} Stats;

/* RTT 판정에 필요한 표본을 확보하도록 단계별 응답률이 95% 이상인지 확인한다. */
static int enough_replies(const Stats *s)
{
    return 100 * s->replies >= MIN_REPLY_PCT * TOTAL_PROBES;
}

static int by_number(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}
static const cJSON *array_of(const cJSON *obj, const char *key, int count)
{
    const cJSON *a = field(obj, key);
    if (!cJSON_IsArray(a) || cJSON_GetArraySize(a) != count) die("unexpected array length");
    return a;
}
static Stats summarize(const cJSON *stage, uint64_t target)
{
    Stats s = {.rate_valid=1, .p95=NAN};
    double rtt[TOTAL_PROBES];
    number(field(stage, "target_bps"), target, target);
    const cJSON *trials = array_of(stage, "trials", TRIALS);
    for (int i = 0; i < TRIALS; ++i) {
        const cJSON *t = cJSON_GetArrayItem(trials, i);
        s.sent[i] = number(field(t, "sent_bps"), 0, target ? 1e15 : 0);
        number(field(t, "received_bps"), 0, target ? 1e15 : 0);
        s.max_loss = fmax(s.max_loss, number(field(t, "loss_pct"), 0, target ? 100 : 0));
        if (target && !load_ok(s.sent[i], target)) s.rate_valid = 0;
        const cJSON *a = array_of(t, "rtt_ms", PROBES);
        for (int k = 0; k < PROBES; ++k) {
            const cJSON *item = cJSON_GetArrayItem(a,k);
            if (!cJSON_IsNull(item)) rtt[s.replies++] = number(item, 0, TIMEOUT_MS);
        }
    }
    if (s.replies) {
        qsort(rtt, s.replies, sizeof(*rtt), by_number);
        s.p95 = rtt[(95*s.replies+99)/100 - 1];
    }
    return s;
}
static const char *judge(const Stats *s, const Plan *p)
{
    if (!s->rate_valid || !enough_replies(s)) return "INCONCLUSIVE";
    return s->max_loss <= p->loss_limit && s->p95 <= p->rtt_limit ? "PASS" : "FAIL";
}
static void print_stage(const Plan *p, int index, const Stats *s)
{
    const int missing = TOTAL_PROBES - s->replies;
    printf("%3d%% | target %.4f Mbps | actual median %.4f Mbps | ", index*25,
           p->rate[index]/1e6, median3(s->sent[0],s->sent[1],s->sent[2])/1e6);
    if (index) printf("max UDP loss %.3f%% | ", s->max_loss);
    else printf("no UDP load | ");
    if (s->replies) printf("RTT p95 %.3f ms | ", s->p95);
    else printf("RTT p95 N/A | ");
    printf("probe missing %d/%d (%.2f%%) | %s\n", missing, TOTAL_PROBES,
           100.0 * missing / TOTAL_PROBES, judge(s, p));
    if (!enough_replies(s))
        printf("  RTT replies below %d%%; p95 is excluded from judgment.\n", MIN_REPLY_PCT);
    if (index && s->rate_valid && enough_replies(s) &&
        s->max_loss <= p->loss_limit && s->p95 > p->rtt_limit)
        puts("  UDP loss within limit; RTT p95 exceeds limit.");
}
void profile(const char *plan_path, const char *output)
{
    cJSON *plan_json = read_json(plan_path);
    Plan p = parse_plan(plan_json);
    char client[INET_ADDRSTRLEN];
    if (source_address(p.server, client) || strcmp(client, p.client))
        die("client address differs from the saved plan");
    publish("profile", plan_json, 0);
    cJSON *result = cJSON_CreateObject();
    cJSON_AddStringToObject(result, "schema", "iperf-qos-profile-v1");
    cJSON_AddItemToObject(result, "plan", plan_json);
    cJSON *stages = cJSON_AddArrayToObject(result, "stages");
    double idle_p95 = NAN;
    for (int i = 0; i < STAGES; i++) {
        cJSON *stage = cJSON_CreateObject();
        cJSON_AddItemToArray(stages, stage);
        cJSON_AddNumberToObject(stage, "target_bps", p.rate[i]);
        cJSON *trials = cJSON_AddArrayToObject(stage, "trials");
        for (int t = 0; t < TRIALS; t++) {
            printf("Measuring %d%% (%.4f Mbps), trial %d/%d\n",
                   i*25,p.rate[i]/1e6,t+1,TRIALS);
            Rtt rtt;
            Load load;
            if (getenv("QOS_TERMINAL")) {
                cJSON *attempt = cJSON_CreateNumber(t + 1);
                publish("start_trial", attempt, i);
                cJSON_Delete(attempt);
            }
            measure(&p,p.rate[i],&load,&rtt);
            cJSON *row = cJSON_CreateObject();
            cJSON_AddItemToArray(trials, row);
            cJSON_AddNumberToObject(row,"sent_bps",load.sent);
            cJSON_AddNumberToObject(row,"received_bps",load.received);
            cJSON_AddNumberToObject(row,"loss_pct",load.loss);
            if (p.rate[i] && isfinite(load.jitter))
                cJSON_AddNumberToObject(row,"jitter_ms",load.jitter);
            cJSON *samples = cJSON_AddArrayToObject(row,"rtt_ms");
            for (int k = 0; k < PROBES; k++)
                cJSON_AddItemToArray(samples, rtt.ms[k] < 0 ? cJSON_CreateNull() :
                                                              cJSON_CreateNumber(rtt.ms[k]));
            publish("trial", row, i);
            sleep_ms(200);
        }
        Stats s = summarize(stage, p.rate[i]);
        print_stage(&p, i, &s);
        /* 응답률 기준에 미달한 단계는 무부하 대비 지연 차이에서도 제외한다. */
        if (i == 0 && enough_replies(&s)) idle_p95 = s.p95;
        if (i > 0 && isfinite(idle_p95) && enough_replies(&s) && s.rate_valid)
            printf("  RTT p95 change from idle: %+.3f ms\n", s.p95 - idle_p95);
    }
    attach_history(result);
    save_json(output,result);
    publish("saved", plan_json, 0);
    cJSON_Delete(result);
}
static const cJSON *get_stages(const cJSON *j)
{
    const char *schema = cJSON_GetStringValue(field(j,"schema"));
    if (!schema || strcmp(schema,"iperf-qos-profile-v1")) die("invalid profile type");
    return array_of(j,"stages",STAGES);
}
typedef struct {
    Stats before, after;
    int comparable;
} ComparedStage;

typedef struct {
    Plan plan;
    ComparedStage stages[STAGES];
} Comparison;

static int stage_comparable(const ComparedStage *stage, uint64_t rate)
{
    const Stats *before = &stage->before, *after = &stage->after;
    if (!before->rate_valid || !after->rate_valid ||
        !enough_replies(before) || !enough_replies(after))
        return 0;
    for (int t = 0; t < TRIALS; ++t)
        if (fabs(before->sent[t] - after->sent[t]) > 0.05 * rate)
            return 0;
    return 1;
}

/* compare와 plot이 같은 계획 검사, RTT 계산, 비교 제외 기준을 사용한다. */
static Comparison read_comparison(const char *before, const char *after)
{
    cJSON *a = read_json(before), *b = read_json(after);
    const cJSON *pa = field(a,"plan"), *pb = field(b,"plan");
    if (!cJSON_Compare(pa,pb,1)) die("plans differ; rerun with the same plan");
    Comparison comparison;
    comparison.plan = parse_plan(pa);
    const cJSON *sa = get_stages(a), *sb = get_stages(b);
    for (int i = 0; i < STAGES; ++i) {
        const uint64_t rate = comparison.plan.rate[i];
        ComparedStage *stage = &comparison.stages[i];
        stage->before = summarize(cJSON_GetArrayItem(sa, i), rate);
        stage->after = summarize(cJSON_GetArrayItem(sb, i), rate);
        stage->comparable = stage_comparable(stage, rate);
    }
    cJSON_Delete(a);
    cJSON_Delete(b);
    return comparison;
}

/* 비교에서 제외된 단계는 두 그래프 모두에서 선을 끊어 표시한다. */
static int collect_rtt(const Comparison *comparison, double before[STAGES], double after[STAGES])
{
    int count = 0;
    for (int i = 0; i < STAGES; ++i) {
        const ComparedStage *stage = &comparison->stages[i];
        before[i] = stage->comparable ? stage->before.p95 : NAN;
        after[i] = stage->comparable ? stage->after.p95 : NAN;
        count += stage->comparable;
    }
    return count;
}

void compare(const char *before, const char *after)
{
    Comparison comparison = read_comparison(before, after);
    const Plan *p = &comparison.plan;
    uint64_t best_before = 0, best_after = 0;
    int comparable = 0;
    for (int i = 0; i < STAGES; i++) {
        const ComparedStage *stage = &comparison.stages[i];
        const Stats *x = &stage->before, *y = &stage->after;
        uint64_t rate = p->rate[i];
        printf("BEFORE "); print_stage(p, i, x);
        printf("AFTER  "); print_stage(p, i, y);
        if (!stage->comparable) {
            puts("  Excluded: actual loads differ or insufficient RTT data.");
            continue;
        }
        printf("  RTT p95 change (after - before): %+.3f ms\n", y->p95 - x->p95);
        if (!rate) continue;
        comparable++;
        if (!strcmp(judge(x, p), "PASS")) best_before = rate;
        if (!strcmp(judge(y, p), "PASS")) best_after = rate;
    }
    printf("Comparable loaded stages: %d of %d\n",comparable,STAGES-1);
    if (best_before) printf("Highest joint PASS before: %.4f Mbps\n",best_before/1e6);
    else puts("Highest joint PASS before: none among comparable stages");
    if (best_after) printf("Highest joint PASS after: %.4f Mbps\n",best_after/1e6);
    else puts("Highest joint PASS after: none among comparable stages");
    if (best_before && best_after)
        printf("Highest joint PASS change: %+.4f Mbps\n",
               ((double)best_after-(double)best_before)/1e6);
    /* 비교 가능한 점이 하나라도 있을 때 터미널 그래프를 출력한다.
     * SVG 시각화는 main.c의 별도 plot 명령에서 실행한다. */
    double before_rtt[STAGES], after_rtt[STAGES];
    if (collect_rtt(&comparison, before_rtt, after_rtt))
        print_rtt_chart(p, before_rtt, after_rtt);
    else
        puts("No comparable RTT stages; graph skipped.");
}

void plot(const char *before, const char *after, const char *output)
{
    Comparison comparison = read_comparison(before, after);
    double before_rtt[STAGES], after_rtt[STAGES];
    if (!collect_rtt(&comparison, before_rtt, after_rtt))
        die("no comparable RTT stages; SVG was not written");
    save_rtt_svg(output, &comparison.plan, before_rtt, after_rtt);
    printf("Saved RTT graph: %s\n", output);
}
