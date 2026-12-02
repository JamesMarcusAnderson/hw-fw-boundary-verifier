/*
 * seamcheck - cross-boundary hardware/firmware verification
 *
 * hwfw_main.c: command-line front end.
 *
 * Usage: seamcheck <model.hfw>
 *
 * Exit codes: 0 = the design is clean, 1 = violations found,
 *             2 = usage error or model parse error.
 *
 * Everything is original work, written from scratch.
 */

#include "hwfw.h"

#include <stdio.h>

static void print_violation(const HfwViolation *v, int n)
{
    int i;
    printf("[%d] %s c%lu", n, hwfw_violation_kind_name(v->kind), v->cycle);
    if (v->step_id >= 0)
        printf(" step %d", v->step_id);
    if (v->event_id >= 0)
        printf(" hw event %d", v->event_id);
    printf(": %s: %s\n", v->entity, v->detail);
    if (v->n_trace > 0) {
        printf("    counterexample trace:\n");
        for (i = 0; i < v->n_trace; i++)
            printf("      %s\n", v->trace[i]);
    }
}

int main(int argc, char **argv)
{
    HfwModel model;
    HfwReport report;
    char err[512];
    int i, rc;

    if (argc != 2) {
        fprintf(stderr, "usage: seamcheck <model.hfw>\n");
        return 2;
    }
    if (hwfw_model_parse_file(&model, argv[1], err, sizeof(err)) != 0) {
        fprintf(stderr, "seamcheck: %s: %s\n", argv[1], err);
        return 2;
    }
    rc = hwfw_verify(&model, &report);
    if (rc < 0) {
        fprintf(stderr, "seamcheck: verification failed internally\n");
        return 2;
    }
    if (rc == 0) {
        printf("seamcheck: %s: CLEAN (0 violations)\n", argv[1]);
        return 0;
    }
    printf("seamcheck: %s: VIOLATIONS: %d\n", argv[1], rc);
    for (i = 0; i < report.n; i++)
        print_violation(&report.items[i], i + 1);
    if (report.dropped > 0)
        printf("seamcheck: %d further violations dropped (table full)\n",
               report.dropped);
    return 1;
}
