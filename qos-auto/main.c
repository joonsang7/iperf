#include "qos.h"
#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char plan_syntax[] =
    "  qos plan SEARCH.json --rtt-p95 MS [--out PLAN.json]\n";
static const char plot_syntax[] =
    "  qos plot BEFORE.json AFTER.json --out GRAPH.svg\n";

static void usage(FILE *out)
{
    fputs("Usage:\n", out);
    fputs(plan_syntax, out);
    fputs("  qos echo SERVER_IPV4 ALLOWED_CLIENT_IPV4\n"
          "  qos profile PLAN.json RESULT.json\n"
          "  qos compare BEFORE.json AFTER.json\n", out);
    fputs(plot_syntax, out);
}

static void plan_usage(FILE *out)
{
    fputs("Usage:\n", out);
    fputs(plan_syntax, out);
    fputs("  Convert iperf3 -c SERVER_IPV4 -u --search --max-loss PCT --max-bitrate RATE -J output.\n"
          "  --rtt-p95: RTT limit for profile and compare (0..500 ms).\n"
          "  --out: new plan file (default results/plan.json).\n", out);
}

static void plot_usage(FILE *out)
{
    fputs("Usage:\n", out);
    fputs(plot_syntax, out);
    fputs("  Write an RTT p95 SVG from two saved profiles with the same plan.\n", out);
}
static double argument(const char *name, const char *s, double min, double max)
{
    char *end;
    errno = 0;
    double v = strtod(s, &end);
    if (errno || end == s || *end || !isfinite(v) || v < min || v > max) {
        fprintf(stderr, "%s must be a number in [%g, %g]\n", name, min, max);
        exit(EXIT_FAILURE);
    }
    return v;
}
static void new_output(const char *path)
{
    if (!*path) die("empty output filename");
    if (access(path, F_OK) == 0) die("output already exists; choose another filename");
    if (errno != ENOENT) { perror(path); exit(EXIT_FAILURE); }
}
static void run_plan(int argc, char **argv)
{
    const char *input = argv[0], *output = NULL;
    double limit = -1;
    static const struct option options[] = {
        {"rtt-p95", required_argument, NULL, 'r'},
        {"out", required_argument, NULL, 'o'},
        {NULL, 0, NULL, 0}
    };
    int opt;
    while ((opt = getopt_long(argc, argv, "", options, NULL)) != -1) {
        switch (opt) {
        case 'r': limit = argument("--rtt-p95", optarg, 0, TIMEOUT_MS); break;
        case 'o': output = optarg; break;
        default: plan_usage(stderr); exit(EXIT_FAILURE);
        }
    }
    if (optind != argc || limit < 0)
        die("expected SEARCH.json and --rtt-p95 MS; use qos plan --help for usage");
    if (!output) {
        if (mkdir("results", 0755) < 0 && errno != EEXIST) die("cannot create results directory");
        output = "results/plan.json";
    }
    new_output(output);
    plan_from_search(input, limit, output);
}
int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        usage(stdout);
    } else if (argc == 3 && !strcmp(argv[1], "plan") && !strcmp(argv[2], "--help")) {
        plan_usage(stdout);
    } else if (argc >= 3 && !strcmp(argv[1], "plan")) {
        run_plan(argc-2, argv+2);
    } else if (argc == 4 && !strcmp(argv[1], "echo")) {
        echo_server(argv[2], argv[3]);
    } else if (argc == 4 && !strcmp(argv[1], "profile")) {
        new_output(argv[3]);
        profile(argv[2], argv[3]);
    } else if (argc == 4 && !strcmp(argv[1], "compare")) {
        compare(argv[2], argv[3]);
    /* 저장된 측정 결과로 SVG를 만드는 plot 명령과 전용 도움말을 추가했다. */
    } else if (argc >= 2 && !strcmp(argv[1], "plot")) {
        if (argc == 3 && !strcmp(argv[2], "--help")) {
            plot_usage(stdout);
        } else if (argc == 6 && !strcmp(argv[4], "--out")) {
            new_output(argv[5]);
            plot(argv[2], argv[3], argv[5]);
        } else {
            plot_usage(stderr);
            return EXIT_FAILURE;
        }
    } else {
        usage(stderr);
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
