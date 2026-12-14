#include "iperf_config.h"
#include "iperf_api.h"
#include "qos.h"
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void die(const char *msg) { fprintf(stderr, "qos: %s\n", msg); exit(EXIT_FAILURE); }
const cJSON *field(const cJSON *obj, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!v) { fprintf(stderr, "Missing field: %s\n", key); die("invalid JSON record"); }
    return v;
}
double number(const cJSON *v, double min, double max)
{
    if (!cJSON_IsNumber(v) || !isfinite(v->valuedouble) ||
        v->valuedouble < min || v->valuedouble > max) die("invalid JSON number");
    return v->valuedouble;
}
cJSON *read_json(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(EXIT_FAILURE); }
    if (fseek(f, 0, SEEK_END)) die("cannot seek JSON");
    long len = ftell(f);
    if (len < 1 || len > 4*1024*1024) die("unexpected JSON size");
    rewind(f);
    char *buf = malloc((size_t)len + 1);
    if (!buf || fread(buf, 1, len, f) != (size_t)len || fclose(f)) die("JSON read failed");
    if (memchr(buf, 0, len)) die("unexpected NUL in JSON");
    buf[len] = 0;
    cJSON *root = cJSON_ParseWithOpts(buf, NULL, 1);
    free(buf);
    if (!root) die("malformed JSON");
    return root;
}
/* JSON과 SVG 모두 임시 파일에 완전히 기록한 뒤 기존 파일을 덮어쓰지 않고 저장한다. */
void save_text(const char *path, const char *contents)
{
    size_t size = strlen(path) + sizeof(".XXXXXX");
    char *tmp = malloc(size);
    if (!tmp) die("out of memory");
    snprintf(tmp, size, "%s.XXXXXX", path);
    int fd = mkstemp(tmp);
    if (fd < 0) { perror(path); exit(EXIT_FAILURE); }
    FILE *f = fdopen(fd, "w");
    int ok = 0;
    if (f) {
        ok = fprintf(f, "%s\n", contents) >= 0;
        if (fclose(f)) ok = 0;
    } else close(fd);
    if (!ok || link(tmp, path)) { perror(path); unlink(tmp); die("could not save; use a fresh filename"); }
    unlink(tmp);
    free(tmp);
}
void save_json(const char *path, cJSON *root)
{
    char *json = cJSON_Print(root);
    if (!json) die("out of memory");
    save_text(path, json);
    cJSON_free(json);
}
cJSON *make_plan(const Plan *p)
{
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "schema", "iperf-qos-plan-v1");
    cJSON_AddStringToObject(j, "libiperf", iperf_get_iperf_version());
    cJSON_AddStringToObject(j, "server_ipv4", p->server);
    cJSON_AddStringToObject(j, "client_ipv4", p->client);
    cJSON_AddStringToObject(j, "direction", "client-to-server");
    cJSON_AddNumberToObject(j, "load_port", LOAD_PORT);
    cJSON_AddNumberToObject(j, "echo_port", ECHO_PORT);
    cJSON_AddNumberToObject(j, "streams", 1);
    cJSON_AddNumberToObject(j, "payload_bytes", DEFAULT_UDP_BLKSIZE);
    cJSON_AddNumberToObject(j, "load_seconds", SECONDS);
    cJSON_AddNumberToObject(j, "trials", TRIALS);
    cJSON_AddNumberToObject(j, "probes_per_trial", PROBES);
    cJSON_AddNumberToObject(j, "interval_ms", PROBE_INTERVAL_MS);
    cJSON_AddNumberToObject(j, "deadline_ms", TIMEOUT_MS);
    cJSON_AddNumberToObject(j, "warmup_ms", WARMUP_MS);
    cJSON_AddNumberToObject(j, "sender_tolerance_pct", 5);
    cJSON_AddNumberToObject(j, "loss_limit_pct", p->loss_limit);
    cJSON_AddNumberToObject(j, "p95_limit_ms", p->rtt_limit);
    cJSON *rates = cJSON_AddArrayToObject(j, "target_bps");
    for (int i = 0; i < STAGES; i++) cJSON_AddItemToArray(rates, cJSON_CreateNumber(p->rate[i]));
    return j;
}
static void get_ip(const cJSON *j, const char *key, char *out)
{
    const char *s = cJSON_GetStringValue(field(j, key));
    if (!s || !address_ok(s)) die("invalid plan IP");
    strcpy(out, s);
}

/* 탐색이나 후보 재선택 없이 --search가 선택한 목표만 5단계로 나눈다. */
void plan_from_search(const char *path, double rtt_limit, const char *output)
{
    cJSON *root = read_json(path);
    const cJSON *search = field(root, "search");
    const cJSON *selected = field(search, "selected_target_bits_per_second");
    if (cJSON_IsNull(selected)) die("no passing candidate in search; no plan written");
    double target = number(selected, STAGES - 1, 1e10);
    number(field(search, "max_bitrate"), target, (double)UINT64_MAX);
    const cJSON *candidates = field(search, "candidates");
    if (!cJSON_IsArray(candidates)) die("invalid search candidates");
    const cJSON *candidate;
    cJSON_ArrayForEach(candidate, candidates) {
        const char *verdict = cJSON_GetStringValue(field(candidate, "verdict"));
        if (verdict && !strcmp(verdict, "PASS") &&
            cJSON_Compare(field(candidate, "target_bits_per_second"), selected, 1))
            break;
    }
    if (!candidate) die("selected target does not match a passing candidate");

    if (!cJSON_HasObjectItem(search, "local_host") || !cJSON_HasObjectItem(search, "remote_host"))
        die("missing connection addresses; rerun the updated iperf3 --search -J on a stable IPv4 path");
    const char *direction = cJSON_GetStringValue(cJSON_GetObjectItem(search, "direction"));
    if (direction && strcmp(direction, "up"))
        die("a QoS load plan requires upload-only search results");
    if (cJSON_IsNull(field(search, "max_loss")))
        die("specify --max-loss when creating a QoS load plan from a streaming search");
    if (!cJSON_IsFalse(field(search, "reverse")))
        die("profile requires a forward search without -R");
    if (number(field(search, "streams"), 1, INT32_MAX) != 1)
        die("profile requires a single stream (-P 1)");
    if (number(field(search, "server_port"), 1, 65535) != LOAD_PORT)
        die("profile requires the default server port (-p 5201)");
    if (number(field(search, "payload_bytes"), 1, 65535) != DEFAULT_UDP_BLKSIZE) {
        fprintf(stderr, "Expected a %d-byte UDP payload. ", DEFAULT_UDP_BLKSIZE);
        die("rerun --search with the matching length before creating a plan");
    }

    Plan p = {.rtt_limit = rtt_limit};
    get_ip(search, "local_host", p.client);
    get_ip(search, "remote_host", p.server);
    p.loss_limit = number(field(search, "max_loss"), 0, 100);
    /* libiperf는 단일 스트림에 정수 bit/s를 설정한다. */
    for (int i = 0; i < STAGES; ++i) p.rate[i] = (uint64_t)target * i / (STAGES - 1);
    cJSON_Delete(root);
    cJSON *plan = make_plan(&p);
    save_json(output, plan);
    publish("plan", plan, 0);
    cJSON_Delete(plan);
    printf("Selected target %.4f Mbps, %s -> %s, loss <= %g%%, RTT p95 <= %g ms\n",
           p.rate[STAGES-1] / 1e6, p.client, p.server, p.loss_limit, p.rtt_limit);
    printf("Saved plan: %s\n", output);
}

Plan parse_plan(const cJSON *j)
{
    Plan p = {0};
    get_ip(j, "server_ipv4", p.server);
    get_ip(j, "client_ipv4", p.client);
    p.loss_limit = number(field(j, "loss_limit_pct"), 0, 100);
    p.rtt_limit = number(field(j, "p95_limit_ms"), 0, TIMEOUT_MS);
    const cJSON *a = field(j, "target_bps");
    if (!cJSON_IsArray(a) || cJSON_GetArraySize(a) != STAGES) die("invalid load grid");
    for (int i = 0; i < STAGES; ++i) {
        double n = number(cJSON_GetArrayItem(a, i), 0, 1e10);
        if (floor(n) != n) die("expected integer bps");
        p.rate[i] = (uint64_t)n;
    }
    if (!p.rate[STAGES-1]) die("invalid selected rate");
    for (int i = 0; i < STAGES; ++i)
        if (p.rate[i] != p.rate[STAGES-1] * i / (STAGES-1)) die("invalid load grid");
    cJSON *expected = make_plan(&p);
    /* Older terminal exports include the search trace inside the plan.
     * It is metadata only. Still require every measurement setting to match. */
    const cJSON *history = cJSON_GetObjectItemCaseSensitive(j, "scan_history");
    if (cJSON_IsArray(history))
        cJSON_AddItemReferenceToObject(expected, "scan_history", (cJSON *)history);
    if (!cJSON_Compare(expected, j, 1)) die("incompatible plan, libiperf version or test settings");
    cJSON_Delete(expected);
    return p;
}
