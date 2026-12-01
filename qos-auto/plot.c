#include "qos.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 터미널과 SVG는 측정값이 잘 보이도록 같은 Y축 범위를 사용한다. */
static double chart_top(const Plan *plan, const double before[STAGES],
                        const double after[STAGES])
{
    double top = 1;
    for (int i = 0; i < STAGES; ++i)
        top = fmax(top, fmax(before[i], after[i]));
    top = ceil(top);
    if (plan->rtt_limit <= 2 * top)
        top = fmax(top, plan->rtt_limit);
    return top;
}

void print_rtt_chart(const Plan *plan, const double before[STAGES],
                     const double after[STAGES])
{
    enum { rows = 12, spacing = 12, width = (STAGES - 1) * spacing + 1 };
    char chart[rows + 1][width + 1];
    double top = chart_top(plan, before, after);

    for (int row = 0; row <= rows; ++row) {
        memset(chart[row], ' ', width);
        chart[row][width] = '\0';
    }
    if (plan->rtt_limit <= top)
        memset(chart[rows - lround(plan->rtt_limit * rows / top)], '-', width);
    const double *series[] = {before, after};
    const char marks[] = {'B', 'A'};
    for (int s = 0; s < 2; ++s) {
        for (int i = 0; i < STAGES; ++i) {
            double value = series[s][i];
            if (!isfinite(value)) continue;
            int steps = i + 1 < STAGES && isfinite(series[s][i + 1]) ? spacing : 1;
            for (int step = 0; step < steps; ++step) {
                double point = value;
                if (step)
                    point += (series[s][i + 1] - value) * step / spacing;
                int row = rows - lround(point * rows / top);
                char *cell = &chart[row][i * spacing + step];
                *cell = *cell == marks[0] ? '*' : marks[s];
            }
        }
    }
    printf("\nRTT p95 (ms) | B=before  A=after  *=overlap\n");
    if (plan->rtt_limit <= top)
        printf("-=limit (%.3f ms)\n", plan->rtt_limit);
    else
        printf("RTT limit %.3f ms (above chart range)\n", plan->rtt_limit);
    for (int row = 0; row <= rows; ++row)
        printf("%7.2f |%s\n", top * (rows - row) / rows, chart[row]);
    printf("         ");
    for (int i = 0; i < STAGES; ++i)
        printf("%-12.4f", plan->rate[i] / 1e6);
    puts("\n          Target send rate (Mbps). Gaps indicate excluded stages.");
}

enum { SVG_LEFT = 95, SVG_RIGHT = 695, SVG_TOP = 90, SVG_BOTTOM = 350 };

static double svg_x(const Plan *plan, int stage)
{
    return SVG_LEFT + (SVG_RIGHT - SVG_LEFT) *
                      ((double)plan->rate[stage] / plan->rate[STAGES - 1]);
}

static double svg_y(double value, double top)
{
    return SVG_BOTTOM - (SVG_BOTTOM - SVG_TOP) * value / top;
}

/* 제외된 단계에서는 선을 끊고, 비교 가능한 단계에만 값이 표시되는 점을 그린다. */
static void svg_series(FILE *svg, const Plan *plan, const double values[STAGES],
                       double top, const char *label, const char *color, const char *dash)
{
    fprintf(svg, "<path fill=\"none\" stroke=\"%s\" stroke-width=\"2.5\"%s d=\"", color, dash);
    int connected = 0;
    for (int i = 0; i < STAGES; ++i) {
        if (isfinite(values[i]))
            fprintf(svg, "%c%.2f %.2f ", connected ? 'L' : 'M',
                    svg_x(plan, i), svg_y(values[i], top));
        connected = isfinite(values[i]);
    }
    fputs("\"/>\n", svg);
    for (int i = 0; i < STAGES; ++i) {
        if (!isfinite(values[i])) continue;
        fprintf(svg, "<circle cx=\"%.2f\" cy=\"%.2f\" r=\"4\" fill=\"%s\" stroke=\"white\">"
                     "<title>%s: %.4f Mbps, %.3f ms</title></circle>\n",
                svg_x(plan, i), svg_y(values[i], top), color, label,
                plan->rate[i] / 1e6, values[i]);
    }
}

/* plot 명령은 브라우저에서 열 수 있는 SVG를 만들고 기존 출력 파일을 보호한다. */
void save_rtt_svg(const char *path, const Plan *plan,
                  const double before[STAGES], const double after[STAGES])
{
    const char *before_color = "#2459ba", *after_color = "#ad4423";
    const char *after_dash = " stroke-dasharray=\"7 4\"";
    char *contents = NULL;
    size_t size = 0;
    FILE *svg = open_memstream(&contents, &size);
    if (!svg) die("could not create SVG buffer");

    double top = chart_top(plan, before, after);
    fputs("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"760\" height=\"445\" "
          "viewBox=\"0 0 760 445\" role=\"img\" aria-labelledby=\"title\">\n"
          "<title id=\"title\">RTT p95 by target send rate</title>\n"
          "<rect width=\"760\" height=\"445\" fill=\"white\"/>\n"
          "<g font-family=\"sans-serif\" fill=\"#182230\" font-size=\"13\">\n"
          "<text x=\"95\" y=\"33\" font-size=\"23\" font-weight=\"bold\">"
          "RTT p95 by target send rate</text>\n", svg);
    fprintf(svg, "<text x=\"95\" y=\"59\">RTT limit: %.3f ms%s</text>\n",
            plan->rtt_limit, plan->rtt_limit > top ? " (above chart range)" : "");
    for (int tick = 0; tick <= 5; ++tick) {
        double value = top * tick / 5;
        double y = svg_y(value, top);
        fprintf(svg, "<path d=\"M%d %.2f H%d\" stroke=\"#dce2eb\"/>\n"
                     "<text x=\"%d\" y=\"%.2f\" text-anchor=\"end\">%.2f</text>\n",
                SVG_LEFT, y, SVG_RIGHT, SVG_LEFT - 10, y + 4, value);
    }
    if (plan->rtt_limit <= top)
        fprintf(svg, "<path d=\"M%d %.2f H%d\" stroke=\"#66758a\" "
                     "stroke-dasharray=\"3 4\"/>\n",
                SVG_LEFT, svg_y(plan->rtt_limit, top), SVG_RIGHT);
    fprintf(svg, "<path d=\"M%d %d V%d H%d\" fill=\"none\" stroke=\"#59677a\"/>\n",
            SVG_LEFT, SVG_TOP, SVG_BOTTOM, SVG_RIGHT);
    for (int i = 0; i < STAGES; ++i) {
        double x = svg_x(plan, i);
        fprintf(svg, "<path d=\"M%.2f %d v5\" stroke=\"#59677a\"/>\n"
                     "<text x=\"%.2f\" y=\"%d\" text-anchor=\"middle\">%.4f</text>\n",
                x, SVG_BOTTOM, x, SVG_BOTTOM + 21, plan->rate[i] / 1e6);
    }
    fputs("<text x=\"395\" y=\"395\" text-anchor=\"middle\">Target send rate (Mbps)</text>\n"
          "<text transform=\"translate(25 220) rotate(-90)\" text-anchor=\"middle\">"
          "RTT p95 (ms)</text>\n", svg);
    svg_series(svg, plan, before, top, "Before", before_color, "");
    svg_series(svg, plan, after, top, "After", after_color, after_dash);
    fprintf(svg, "<path d=\"M285 419 h25\" stroke=\"%s\" stroke-width=\"2.5\"/>\n"
                 "<text x=\"318\" y=\"424\">Before</text>\n"
                 "<path d=\"M400 419 h25\" stroke=\"%s\" stroke-width=\"2.5\"%s/>\n"
                 "<text x=\"433\" y=\"424\">After</text>\n"
                 "</g>\n</svg>", before_color, after_color, after_dash);

    int failed = ferror(svg);
    if (fclose(svg) != 0 || failed) die("could not render SVG");
    save_text(path, contents);
    free(contents);
}
