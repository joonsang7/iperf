#ifndef QOS_H
#define QOS_H
#include <stdint.h>
#include <netinet/in.h>
#include "cjson.h"
#include "iperf_search.h"

enum { TRIALS = 3, STAGES = 5, SECONDS = 5,
       LOAD_PORT = 5201, ECHO_PORT = IPERF_ECHO_PORT, PROBES = IPERF_ECHO_COUNT,
       MIN_REPLY_PCT = IPERF_ECHO_MIN_PCT, TOTAL_PROBES = PROBES * TRIALS,
       PROBE_INTERVAL_MS = 75, TIMEOUT_MS = IPERF_ECHO_TIMEOUT, WARMUP_MS = 750 };
typedef struct {
    double sent, received, loss, jitter; /* bits/s, bits/s, receiver loss in %, jitter in ms */
} Load;
typedef struct {
    double ms[PROBES]; /* negative means deadline expired */
    int ok;
} Rtt;
typedef struct {
    char server[INET_ADDRSTRLEN], client[INET_ADDRSTRLEN];
    double loss_limit, rtt_limit;
    uint64_t rate[STAGES];
} Plan;
void die(const char *msg);
double now_ms(void);
void sleep_ms(int ms);
int address_ok(const char *ip);
int source_address(const char *server, char *out);
void echo_server(const char *bind_ip, const char *peer);
void probe(const Plan *plan, double anchor, Rtt *out);
void measure(const Plan *plan, uint64_t bps, Load *load, Rtt *rtt);
int load_ok(double actual, uint64_t target);
double median3(double a, double b, double c);
cJSON *read_json(const char *path);
void save_text(const char *path, const char *contents);
void save_json(const char *path, cJSON *root);
const cJSON *field(const cJSON *obj, const char *key);
double number(const cJSON *node, double min, double max);
cJSON *make_plan(const Plan *plan);
Plan parse_plan(const cJSON *json);
void plan_from_search(const char *path, double rtt_limit, const char *output);
void profile(const char *plan_path, const char *output);
void compare(const char *before, const char *after);
void plot(const char *before, const char *after, const char *output);
void print_rtt_chart(const Plan *plan, const double before[STAGES], const double after[STAGES]);
void save_rtt_svg(const char *path, const Plan *plan,
                  const double before[STAGES], const double after[STAGES]);
struct iperf_test;
void interval_event(struct iperf_test *, char *);
void publish(const char *kind, const cJSON *data, int stage);
void attach_history(cJSON *result);
#endif
