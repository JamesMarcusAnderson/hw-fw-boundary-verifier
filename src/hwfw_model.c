/*
 * seamcheck - cross-boundary hardware/firmware verification
 *
 * hwfw_model.c: the .hfw model text format and its parser.
 *
 * Format (one directive per line, '#' starts a comment):
 *
 *   clock <name> <period_ps>
 *   sync <clock_a> <clock_b>              # clocks are synchronous
 *   core clock <name>                      # firmware runs in this domain
 *   register <name> addr <hex> access <ro|rw|wo> reset <hex>
 *            domain <clock> busy <cycles> [window <window>]
 *   window <name> after <event> min <cycles> max <cycles>
 *   interrupt <name> domain <clock> priority <n> mode <level|edge> [sync]
 *   bootstage <name> check <check_id> next <stage|none>
 *   hwstate <name>
 *   event <cycle> assert <irq>
 *   event <cycle> deassert <irq>
 *   event <cycle> busy <register> <cycles>
 *   event <cycle> state <hwstate>
 *   event <cycle> reset
 *   step <cycle> write <register> <hexvalue>
 *   step <cycle> read <register>
 *   step <cycle> wait <cycles>
 *   step <cycle> irq_enable <irq>
 *   step <cycle> irq_disable <irq>
 *   step <cycle> handle <irq>
 *   step <cycle> check <check_id>
 *   step <cycle> handoff <stage>
 *   step <cycle> sync <register|irq>
 *   step <cycle> crit_enter
 *   step <cycle> crit_exit
 *
 * Everything is original work, written from scratch.
 */

#include "hwfw.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *hwfw_violation_kind_name(HfwViolationKind kind)
{
    switch (kind) {
    case HFW_V_RACE: return "RACE";
    case HFW_V_IRQ_MISSED: return "IRQ_MISSED";
    case HFW_V_IRQ_DOUBLE: return "IRQ_DOUBLE";
    case HFW_V_IRQ_ORDER: return "IRQ_ORDER";
    case HFW_V_IRQ_DISABLED: return "IRQ_DISABLED";
    case HFW_V_CDC: return "CDC";
    case HFW_V_BOOT_CHECK: return "BOOT_CHECK";
    case HFW_V_BOOT_ORDER: return "BOOT_ORDER";
    case HFW_V_WINDOW: return "WINDOW";
    default: return "UNKNOWN";
    }
}

void hwfw_model_init(HfwModel *m)
{
    memset(m, 0, sizeof(*m));
    m->core_clock_set = 0;
    m->cur_stage[0] = '\0';
    m->in_crit = 0;
}

/* ------------------------------------------------------------------ */
/* Small parsing helpers                                               */
/* ------------------------------------------------------------------ */

static int parse_ulong(const char *s, unsigned long *out)
{
    char *end = NULL;
    unsigned long v;
    if (s == NULL || *s == '\0')
        return -1;
    v = strtoul(s, &end, 0);
    if (end == s || *end != '\0')
        return -1;
    *out = v;
    return 0;
}

static int parse_int(const char *s, int *out)
{
    long v;
    char *end = NULL;
    if (s == NULL || *s == '\0')
        return -1;
    v = strtol(s, &end, 0);
    if (end == s || *end != '\0')
        return -1;
    *out = (int)v;
    return 0;
}

/* Split a line into whitespace-separated tokens. Returns token count.
 * Tokens point into the (modified) line buffer. */
static int tokenize(char *line, char **tok, int max_tok)
{
    int n = 0;
    char *p = line;
    while (*p != '\0' && n < max_tok) {
        while (*p != '\0' && isspace((unsigned char)*p))
            p++;
        if (*p == '\0' || *p == '#')
            break;
        tok[n++] = p;
        while (*p != '\0' && !isspace((unsigned char)*p) && *p != '#')
            p++;
        if (*p == '#') {
            *p = '\0';
            break;
        }
        if (*p != '\0')
            *p++ = '\0';
    }
    return n;
}

static int name_ok(const char *s)
{
    if (s == NULL || *s == '\0')
        return 0;
    return strlen(s) < HFW_NAME_LEN;
}

static int find_clock(const HfwModel *m, const char *name)
{
    int i;
    for (i = 0; i < m->n_clocks; i++)
        if (strcmp(m->clocks[i].name, name) == 0)
            return i;
    return -1;
}

static int find_reg(const HfwModel *m, const char *name)
{
    int i;
    for (i = 0; i < m->n_regs; i++)
        if (strcmp(m->regs[i].name, name) == 0)
            return i;
    return -1;
}

static int find_irq(const HfwModel *m, const char *name)
{
    int i;
    for (i = 0; i < m->n_irqs; i++)
        if (strcmp(m->irqs[i].name, name) == 0)
            return i;
    return -1;
}

static int find_stage(const HfwModel *m, const char *name)
{
    int i;
    for (i = 0; i < m->n_stages; i++)
        if (strcmp(m->stages[i].name, name) == 0)
            return i;
    return -1;
}

static int find_window(const HfwModel *m, const char *name)
{
    int i;
    for (i = 0; i < m->n_windows; i++)
        if (strcmp(m->windows[i].name, name) == 0)
            return i;
    return -1;
}

static int find_state(const HfwModel *m, const char *name)
{
    int i;
    for (i = 0; i < m->n_states; i++)
        if (strcmp(m->states[i].name, name) == 0)
            return i;
    return -1;
}

/* ------------------------------------------------------------------ */
/* Directive handlers                                                  */
/* ------------------------------------------------------------------ */

/* Every handler returns 0 on success, -1 with a diagnostic in err. */
typedef int (*HfwHandler)(HfwModel *m, char **tok, int n, int lineno,
                          char *err, size_t err_len);

static int h_clock(HfwModel *m, char **tok, int n, int lineno,
                   char *err, size_t err_len)
{
    unsigned long period;
    if (n != 3 || parse_ulong(tok[2], &period) != 0) {
        snprintf(err, err_len, "line %d: expected 'clock <name> <period_ps>'",
                 lineno);
        return -1;
    }
    if (!name_ok(tok[1]) || find_clock(m, tok[1]) >= 0) {
        snprintf(err, err_len, "line %d: bad or duplicate clock '%s'",
                 lineno, tok[1]);
        return -1;
    }
    if (m->n_clocks >= HFW_MAX_CLOCKS) {
        snprintf(err, err_len, "line %d: too many clocks", lineno);
        return -1;
    }
    snprintf(m->clocks[m->n_clocks].name, HFW_NAME_LEN, "%s", tok[1]);
    m->clocks[m->n_clocks].period_ps = period;
    m->n_clocks++;
    return 0;
}

static int h_sync(HfwModel *m, char **tok, int n, int lineno,
                  char *err, size_t err_len)
{
    if (n != 3) {
        snprintf(err, err_len, "line %d: expected 'sync <clock_a> <clock_b>'",
                 lineno);
        return -1;
    }
    if (m->n_syncs >= HFW_MAX_SYNCS) {
        snprintf(err, err_len, "line %d: too many sync pairs", lineno);
        return -1;
    }
    snprintf(m->syncs[m->n_syncs].a, HFW_NAME_LEN, "%s", tok[1]);
    snprintf(m->syncs[m->n_syncs].b, HFW_NAME_LEN, "%s", tok[2]);
    m->n_syncs++;
    return 0;
}

static int h_core(HfwModel *m, char **tok, int n, int lineno,
                  char *err, size_t err_len)
{
    if (n != 3 || strcmp(tok[1], "clock") != 0) {
        snprintf(err, err_len, "line %d: expected 'core clock <name>'",
                 lineno);
        return -1;
    }
    if (!name_ok(tok[2])) {
        snprintf(err, err_len, "line %d: bad core clock name", lineno);
        return -1;
    }
    snprintf(m->core_clock, HFW_NAME_LEN, "%s", tok[2]);
    m->core_clock_set = 1;
    return 0;
}

static int h_register(HfwModel *m, char **tok, int n, int lineno,
                      char *err, size_t err_len)
{
    HfwRegister *r;
    unsigned long addr, reset, busy;
    HfwAccess acc;
    int i;
    /* register <name> addr <hex> access <ro|rw|wo> reset <hex>
       domain <clock> busy <cycles> [window <window>] */
    if (n != 12 && n != 14) {
        snprintf(err, err_len,
                 "line %d: expected 'register <name> addr <hex> access "
                 "<ro|rw|wo> reset <hex> domain <clock> busy <cycles> "
                 "[window <window>]'", lineno);
        return -1;
    }
    if (strcmp(tok[2], "addr") != 0 || strcmp(tok[4], "access") != 0 ||
        strcmp(tok[6], "reset") != 0 || strcmp(tok[8], "domain") != 0 ||
        strcmp(tok[10], "busy") != 0) {
        snprintf(err, err_len, "line %d: malformed register directive",
                 lineno);
        return -1;
    }
    if (n == 14 && strcmp(tok[12], "window") != 0) {
        snprintf(err, err_len, "line %d: expected 'window <name>'", lineno);
        return -1;
    }
    if (parse_ulong(tok[3], &addr) != 0 ||
        parse_ulong(tok[7], &reset) != 0 ||
        parse_ulong(tok[11], &busy) != 0) {
        snprintf(err, err_len, "line %d: bad number in register '%s'",
                 lineno, tok[1]);
        return -1;
    }
    if (strcmp(tok[5], "ro") == 0)
        acc = HFW_ACC_RO;
    else if (strcmp(tok[5], "rw") == 0)
        acc = HFW_ACC_RW;
    else if (strcmp(tok[5], "wo") == 0)
        acc = HFW_ACC_WO;
    else {
        snprintf(err, err_len, "line %d: bad access '%s'", lineno, tok[5]);
        return -1;
    }
    if (!name_ok(tok[1]) || find_reg(m, tok[1]) >= 0) {
        snprintf(err, err_len, "line %d: bad or duplicate register '%s'",
                 lineno, tok[1]);
        return -1;
    }
    if (m->n_regs >= HFW_MAX_REGS) {
        snprintf(err, err_len, "line %d: too many registers", lineno);
        return -1;
    }
    r = &m->regs[m->n_regs];
    memset(r, 0, sizeof(*r));
    snprintf(r->name, HFW_NAME_LEN, "%s", tok[1]);
    r->addr = addr;
    r->access = acc;
    r->reset_value = reset;
    r->value = reset;
    snprintf(r->domain, HFW_NAME_LEN, "%s", tok[9]);
    r->busy_cycles = busy;
    if (n == 14)
        snprintf(r->window, HFW_NAME_LEN, "%s", tok[13]);
    else
        r->window[0] = '\0';
    m->n_regs++;
    (void)i;
    return 0;
}

static int h_window(HfwModel *m, char **tok, int n, int lineno,
                    char *err, size_t err_len)
{
    HfwWindow *w;
    unsigned long min_c, max_c;
    /* window <name> after <event> min <cycles> max <cycles> */
    if (n != 8 || strcmp(tok[2], "after") != 0 ||
        strcmp(tok[4], "min") != 0 || strcmp(tok[6], "max") != 0) {
        snprintf(err, err_len,
                 "line %d: expected 'window <name> after <event> min "
                 "<cycles> max <cycles>'", lineno);
        return -1;
    }
    if (parse_ulong(tok[5], &min_c) != 0 ||
        parse_ulong(tok[7], &max_c) != 0 || max_c < min_c) {
        snprintf(err, err_len, "line %d: bad window bounds", lineno);
        return -1;
    }
    if (!name_ok(tok[1]) || find_window(m, tok[1]) >= 0) {
        snprintf(err, err_len, "line %d: bad or duplicate window '%s'",
                 lineno, tok[1]);
        return -1;
    }
    if (m->n_windows >= HFW_MAX_WINDOWS) {
        snprintf(err, err_len, "line %d: too many windows", lineno);
        return -1;
    }
    w = &m->windows[m->n_windows];
    memset(w, 0, sizeof(*w));
    snprintf(w->name, HFW_NAME_LEN, "%s", tok[1]);
    snprintf(w->event, HFW_NAME_LEN, "%s", tok[3]);
    w->min_cycles = min_c;
    w->max_cycles = max_c;
    m->n_windows++;
    return 0;
}

static int h_interrupt(HfwModel *m, char **tok, int n, int lineno,
                       char *err, size_t err_len)
{
    HfwIrq *q;
    int prio;
    HfwIrqMode mode;
    int sync = 0;
    /* interrupt <name> domain <clock> priority <n> mode <level|edge> [sync] */
    if (n != 8 && n != 9) {
        snprintf(err, err_len,
                 "line %d: expected 'interrupt <name> domain <clock> "
                 "priority <n> mode <level|edge> [sync]'", lineno);
        return -1;
    }
    if (strcmp(tok[2], "domain") != 0 || strcmp(tok[4], "priority") != 0 ||
        strcmp(tok[6], "mode") != 0) {
        snprintf(err, err_len, "line %d: malformed interrupt directive",
                 lineno);
        return -1;
    }
    if (n == 9) {
        if (strcmp(tok[8], "sync") != 0) {
            snprintf(err, err_len, "line %d: expected 'sync'", lineno);
            return -1;
        }
        sync = 1;
    }
    if (parse_int(tok[5], &prio) != 0) {
        snprintf(err, err_len, "line %d: bad priority", lineno);
        return -1;
    }
    if (strcmp(tok[7], "level") == 0)
        mode = HFW_IRQ_LEVEL;
    else if (strcmp(tok[7], "edge") == 0)
        mode = HFW_IRQ_EDGE;
    else {
        snprintf(err, err_len, "line %d: bad mode '%s'", lineno, tok[7]);
        return -1;
    }
    if (!name_ok(tok[1]) || find_irq(m, tok[1]) >= 0) {
        snprintf(err, err_len, "line %d: bad or duplicate interrupt '%s'",
                 lineno, tok[1]);
        return -1;
    }
    if (m->n_irqs >= HFW_MAX_IRQS) {
        snprintf(err, err_len, "line %d: too many interrupts", lineno);
        return -1;
    }
    q = &m->irqs[m->n_irqs];
    memset(q, 0, sizeof(*q));
    snprintf(q->name, HFW_NAME_LEN, "%s", tok[1]);
    snprintf(q->domain, HFW_NAME_LEN, "%s", tok[3]);
    q->priority = prio;
    q->mode = mode;
    q->sync = sync;
    q->enabled = 1; /* interrupts start enabled */
    m->n_irqs++;
    return 0;
}

static int h_bootstage(HfwModel *m, char **tok, int n, int lineno,
                       char *err, size_t err_len)
{
    HfwBootStage *s;
    /* bootstage <name> check <check_id> next <stage|none> */
    if (n != 6 || strcmp(tok[2], "check") != 0 ||
        strcmp(tok[4], "next") != 0) {
        snprintf(err, err_len,
                 "line %d: expected 'bootstage <name> check <check_id> "
                 "next <stage|none>'", lineno);
        return -1;
    }
    if (!name_ok(tok[1]) || find_stage(m, tok[1]) >= 0) {
        snprintf(err, err_len, "line %d: bad or duplicate bootstage '%s'",
                 lineno, tok[1]);
        return -1;
    }
    if (m->n_stages >= HFW_MAX_STAGES) {
        snprintf(err, err_len, "line %d: too many boot stages", lineno);
        return -1;
    }
    s = &m->stages[m->n_stages];
    memset(s, 0, sizeof(*s));
    snprintf(s->name, HFW_NAME_LEN, "%s", tok[1]);
    snprintf(s->check, HFW_NAME_LEN, "%s", tok[3]);
    snprintf(s->next, HFW_NAME_LEN, "%s", tok[5]);
    m->n_stages++;
    return 0;
}

static int h_hwstate(HfwModel *m, char **tok, int n, int lineno,
                     char *err, size_t err_len)
{
    if (n != 2) {
        snprintf(err, err_len, "line %d: expected 'hwstate <name>'", lineno);
        return -1;
    }
    if (!name_ok(tok[1]) || find_state(m, tok[1]) >= 0) {
        snprintf(err, err_len, "line %d: bad or duplicate hwstate '%s'",
                 lineno, tok[1]);
        return -1;
    }
    if (m->n_states >= HFW_MAX_STATES) {
        snprintf(err, err_len, "line %d: too many hw states", lineno);
        return -1;
    }
    snprintf(m->states[m->n_states].name, HFW_NAME_LEN, "%s", tok[1]);
    m->n_states++;
    return 0;
}

static int h_event(HfwModel *m, char **tok, int n, int lineno,
                   char *err, size_t err_len)
{
    HfwEvent *e;
    unsigned long cycle, arg = 0;
    HfwEventKind kind;
    /* event <cycle> assert|deassert <irq>
       event <cycle> busy <register> <cycles>
       event <cycle> state <hwstate>
       event <cycle> reset */
    if (n < 3) {
        snprintf(err, err_len, "line %d: malformed event", lineno);
        return -1;
    }
    if (parse_ulong(tok[1], &cycle) != 0) {
        snprintf(err, err_len, "line %d: bad event cycle", lineno);
        return -1;
    }
    if (strcmp(tok[2], "assert") == 0) {
        if (n != 4) goto bad_event;
        kind = HFW_EV_ASSERT;
    } else if (strcmp(tok[2], "deassert") == 0) {
        if (n != 4) goto bad_event;
        kind = HFW_EV_DEASSERT;
    } else if (strcmp(tok[2], "busy") == 0) {
        if (n != 5 || parse_ulong(tok[4], &arg) != 0) goto bad_event;
        kind = HFW_EV_BUSY;
    } else if (strcmp(tok[2], "state") == 0) {
        if (n != 4) goto bad_event;
        kind = HFW_EV_STATE;
    } else if (strcmp(tok[2], "reset") == 0) {
        if (n != 3) goto bad_event;
        kind = HFW_EV_RESET;
    } else {
        goto bad_event;
    }
    if (m->n_events >= HFW_MAX_EVENTS) {
        snprintf(err, err_len, "line %d: too many events", lineno);
        return -1;
    }
    e = &m->events[m->n_events];
    memset(e, 0, sizeof(*e));
    e->cycle = cycle;
    e->kind = kind;
    e->arg = arg;
    e->id = m->n_events;
    if (kind != HFW_EV_RESET)
        snprintf(e->target, HFW_NAME_LEN, "%s", tok[3]);
    m->n_events++;
    return 0;
bad_event:
    snprintf(err, err_len, "line %d: malformed event", lineno);
    return -1;
}

static int h_step(HfwModel *m, char **tok, int n, int lineno,
                  char *err, size_t err_len)
{
    HfwStep *s;
    unsigned long cycle, arg = 0;
    HfwStepKind kind;
    /* step <cycle> write <reg> <hex> | read <reg> | wait <cycles> |
       irq_enable|irq_disable|handle|check|handoff|sync <name> |
       crit_enter | crit_exit */
    if (n < 3) {
        snprintf(err, err_len, "line %d: malformed step", lineno);
        return -1;
    }
    if (parse_ulong(tok[1], &cycle) != 0) {
        snprintf(err, err_len, "line %d: bad step cycle", lineno);
        return -1;
    }
    if (strcmp(tok[2], "write") == 0) {
        if (n != 5 || parse_ulong(tok[4], &arg) != 0) goto bad_step;
        kind = HFW_ST_WRITE;
    } else if (strcmp(tok[2], "read") == 0) {
        if (n != 4) goto bad_step;
        kind = HFW_ST_READ;
    } else if (strcmp(tok[2], "wait") == 0) {
        if (n != 4 || parse_ulong(tok[3], &arg) != 0) goto bad_step;
        kind = HFW_ST_WAIT;
    } else if (strcmp(tok[2], "irq_enable") == 0) {
        if (n != 4) goto bad_step;
        kind = HFW_ST_IRQ_ENABLE;
    } else if (strcmp(tok[2], "irq_disable") == 0) {
        if (n != 4) goto bad_step;
        kind = HFW_ST_IRQ_DISABLE;
    } else if (strcmp(tok[2], "handle") == 0) {
        if (n != 4) goto bad_step;
        kind = HFW_ST_HANDLE;
    } else if (strcmp(tok[2], "check") == 0) {
        if (n != 4) goto bad_step;
        kind = HFW_ST_CHECK;
    } else if (strcmp(tok[2], "handoff") == 0) {
        if (n != 4) goto bad_step;
        kind = HFW_ST_HANDOFF;
    } else if (strcmp(tok[2], "sync") == 0) {
        if (n != 4) goto bad_step;
        kind = HFW_ST_SYNC;
    } else if (strcmp(tok[2], "crit_enter") == 0) {
        if (n != 3) goto bad_step;
        kind = HFW_ST_CRIT_ENTER;
    } else if (strcmp(tok[2], "crit_exit") == 0) {
        if (n != 3) goto bad_step;
        kind = HFW_ST_CRIT_EXIT;
    } else {
        goto bad_step;
    }
    if (m->n_steps >= HFW_MAX_STEPS) {
        snprintf(err, err_len, "line %d: too many steps", lineno);
        return -1;
    }
    s = &m->steps[m->n_steps];
    memset(s, 0, sizeof(*s));
    s->cycle = cycle;
    s->kind = kind;
    s->arg = arg;
    s->id = m->n_steps;
    if (kind != HFW_ST_CRIT_ENTER && kind != HFW_ST_CRIT_EXIT &&
        kind != HFW_ST_WAIT)
        snprintf(s->target, HFW_NAME_LEN, "%s", tok[3]);
    m->n_steps++;
    return 0;
bad_step:
    snprintf(err, err_len, "line %d: malformed step", lineno);
    return -1;
}

static const struct {
    const char *kw;
    HfwHandler fn;
} kHandlers[] = {
    { "clock", h_clock },
    { "sync", h_sync },
    { "core", h_core },
    { "register", h_register },
    { "window", h_window },
    { "interrupt", h_interrupt },
    { "bootstage", h_bootstage },
    { "hwstate", h_hwstate },
    { "event", h_event },
    { "step", h_step },
};

int hwfw_model_parse_file(HfwModel *m, const char *path,
                          char *err, size_t err_len)
{
    FILE *f = fopen(path, "r");
    char line[1024];
    int lineno = 0;
    if (f == NULL) {
        snprintf(err, err_len, "cannot open model file '%s'", path);
        return -1;
    }
    hwfw_model_init(m);
    while (fgets(line, sizeof(line), f) != NULL) {
        char *tok[16];
        int n, i, handled = 0;
        lineno++;
        n = tokenize(line, tok, 16);
        if (n == 0)
            continue;
        for (i = 0; i < (int)(sizeof(kHandlers) / sizeof(kHandlers[0])); i++) {
            if (strcmp(tok[0], kHandlers[i].kw) == 0) {
                handled = 1;
                if (kHandlers[i].fn(m, tok, n, lineno, err, err_len) != 0) {
                    fclose(f);
                    return -1;
                }
                break;
            }
        }
        if (!handled) {
            snprintf(err, err_len, "line %d: unknown directive '%s'",
                     lineno, tok[0]);
            fclose(f);
            return -1;
        }
    }
    fclose(f);
    return hwfw_model_resolve(m, err, err_len);
}

/* ------------------------------------------------------------------ */
/* Cross-reference resolution                                          */
/* ------------------------------------------------------------------ */

int hwfw_model_resolve(HfwModel *m, char *err, size_t err_len)
{
    int i;
    if (!m->core_clock_set) {
        snprintf(err, err_len, "model has no 'core clock' directive");
        return -1;
    }
    if (find_clock(m, m->core_clock) < 0) {
        snprintf(err, err_len, "core clock '%s' is not declared",
                 m->core_clock);
        return -1;
    }
    for (i = 0; i < m->n_syncs; i++) {
        if (find_clock(m, m->syncs[i].a) < 0 ||
            find_clock(m, m->syncs[i].b) < 0) {
            snprintf(err, err_len, "sync pair '%s'/'%s' names an "
                     "undeclared clock", m->syncs[i].a, m->syncs[i].b);
            return -1;
        }
    }
    for (i = 0; i < m->n_regs; i++) {
        if (find_clock(m, m->regs[i].domain) < 0) {
            snprintf(err, err_len, "register '%s' names undeclared "
                     "domain '%s'", m->regs[i].name, m->regs[i].domain);
            return -1;
        }
        if (m->regs[i].window[0] != '\0' &&
            find_window(m, m->regs[i].window) < 0) {
            snprintf(err, err_len, "register '%s' names undeclared "
                     "window '%s'", m->regs[i].name, m->regs[i].window);
            return -1;
        }
    }
    for (i = 0; i < m->n_windows; i++) {
        /* The window event must be an interrupt or a hardware state. */
        if (find_irq(m, m->windows[i].event) < 0 &&
            find_state(m, m->windows[i].event) < 0) {
            snprintf(err, err_len, "window '%s' names unknown event '%s'",
                     m->windows[i].name, m->windows[i].event);
            return -1;
        }
    }
    for (i = 0; i < m->n_irqs; i++) {
        if (find_clock(m, m->irqs[i].domain) < 0) {
            snprintf(err, err_len, "interrupt '%s' names undeclared "
                     "domain '%s'", m->irqs[i].name, m->irqs[i].domain);
            return -1;
        }
    }
    for (i = 0; i < m->n_stages; i++) {
        if (strcmp(m->stages[i].next, "none") != 0 &&
            find_stage(m, m->stages[i].next) < 0) {
            snprintf(err, err_len, "bootstage '%s' names unknown next "
                     "stage '%s'", m->stages[i].name, m->stages[i].next);
            return -1;
        }
    }
    for (i = 0; i < m->n_events; i++) {
        HfwEvent *e = &m->events[i];
        switch (e->kind) {
        case HFW_EV_ASSERT:
        case HFW_EV_DEASSERT:
            if (find_irq(m, e->target) < 0) {
                snprintf(err, err_len, "event %d names unknown interrupt "
                         "'%s'", e->id, e->target);
                return -1;
            }
            break;
        case HFW_EV_BUSY:
            if (find_reg(m, e->target) < 0) {
                snprintf(err, err_len, "event %d names unknown register "
                         "'%s'", e->id, e->target);
                return -1;
            }
            break;
        case HFW_EV_STATE:
            if (find_state(m, e->target) < 0) {
                snprintf(err, err_len, "event %d names unknown hwstate "
                         "'%s'", e->id, e->target);
                return -1;
            }
            break;
        case HFW_EV_RESET:
            break;
        }
    }
    for (i = 0; i < m->n_steps; i++) {
        HfwStep *s = &m->steps[i];
        switch (s->kind) {
        case HFW_ST_WRITE:
            if (find_reg(m, s->target) < 0) {
                snprintf(err, err_len, "step %d names unknown register "
                         "'%s'", s->id, s->target);
                return -1;
            }
            if (m->regs[find_reg(m, s->target)].access == HFW_ACC_RO) {
                snprintf(err, err_len, "step %d writes read-only register "
                         "'%s'", s->id, s->target);
                return -1;
            }
            break;
        case HFW_ST_READ:
            if (find_reg(m, s->target) < 0) {
                snprintf(err, err_len, "step %d names unknown register "
                         "'%s'", s->id, s->target);
                return -1;
            }
            if (m->regs[find_reg(m, s->target)].access == HFW_ACC_WO) {
                snprintf(err, err_len, "step %d reads write-only register "
                         "'%s'", s->id, s->target);
                return -1;
            }
            break;
        case HFW_ST_IRQ_ENABLE:
        case HFW_ST_IRQ_DISABLE:
        case HFW_ST_HANDLE:
            if (find_irq(m, s->target) < 0) {
                snprintf(err, err_len, "step %d names unknown interrupt "
                         "'%s'", s->id, s->target);
                return -1;
            }
            break;
        case HFW_ST_HANDOFF:
            if (find_stage(m, s->target) < 0) {
                snprintf(err, err_len, "step %d names unknown boot stage "
                         "'%s'", s->id, s->target);
                return -1;
            }
            break;
        case HFW_ST_SYNC:
            if (find_reg(m, s->target) < 0 &&
                find_irq(m, s->target) < 0) {
                snprintf(err, err_len, "step %d sync names unknown "
                         "register or interrupt '%s'", s->id, s->target);
                return -1;
            }
            break;
        case HFW_ST_WAIT:
        case HFW_ST_CHECK:
        case HFW_ST_CRIT_ENTER:
        case HFW_ST_CRIT_EXIT:
            break;
        }
    }
    /* Driver steps must be in non-decreasing cycle order: the driver is a
     * program, not a bag of timestamps. */
    for (i = 1; i < m->n_steps; i++) {
        if (m->steps[i].cycle < m->steps[i - 1].cycle) {
            snprintf(err, err_len, "step %d is earlier than step %d; "
                     "driver steps must be in cycle order",
                     m->steps[i].id, m->steps[i - 1].id);
            return -1;
        }
    }
    return 0;
}
