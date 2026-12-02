/*
 * seamcheck - cross-boundary hardware/firmware verification
 *
 * hwfw_verify.c: the combined simulation and the five checkers.
 *
 * The verifier merges the hardware event timeline and the firmware
 * driver program into one deterministic timeline (hardware events
 * apply first at a shared cycle), walks it in order, and checks every
 * property the seam can break:
 *
 *   RACE         firmware touches a register while a transaction is
 *                in flight on it
 *   IRQ_MISSED   an asserted interrupt is never serviced
 *   IRQ_DOUBLE   a handler runs with nothing pending
 *   IRQ_ORDER    a lower-priority interrupt is handled while a higher
 *                one is pending
 *   IRQ_DISABLED a handler runs while its interrupt is disabled
 *   CDC          a register or interrupt crosses clock domains with
 *                no synchronizer and no declared sync relationship
 *   BOOT_CHECK   a boot handoff happens without the required check
 *   BOOT_ORDER   a boot handoff goes to the wrong stage
 *   WINDOW       a register is touched outside its legal timing window
 *
 * Every violation carries a counterexample trace: the last few
 * timeline entries before the violation, so the report names the
 * step, the register, and the cycle instead of just a verdict.
 *
 * Everything is original work, written from scratch.
 */

#include "hwfw.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Trace ring buffer (last HFW_TRACE_DEPTH timeline entries)           */
/* ------------------------------------------------------------------ */

typedef struct {
    char lines[HFW_TRACE_DEPTH][HFW_TRACE_LINE];
    int head;  /* index of the oldest entry */
    int count; /* entries currently held */
} HfwTraceRing;

static void trace_push(HfwTraceRing *r, const char *fmt, ...)
{
    va_list ap;
    int idx;
    va_start(ap, fmt);
    idx = (r->head + r->count) % HFW_TRACE_DEPTH;
    if (r->count == HFW_TRACE_DEPTH) {
        r->head = (r->head + 1) % HFW_TRACE_DEPTH;
        idx = (r->head + r->count - 1) % HFW_TRACE_DEPTH;
    } else {
        r->count++;
    }
    vsnprintf(r->lines[idx], HFW_TRACE_LINE, fmt, ap);
    va_end(ap);
}

static void trace_snapshot(const HfwTraceRing *r, HfwViolation *v)
{
    int i;
    v->n_trace = 0;
    for (i = 0; i < r->count && i < HFW_TRACE_DEPTH; i++) {
        snprintf(v->trace[v->n_trace], HFW_TRACE_LINE, "%s",
                 r->lines[(r->head + i) % HFW_TRACE_DEPTH]);
        v->n_trace++;
    }
}

/* ------------------------------------------------------------------ */
/* Violation recording                                                 */
/* ------------------------------------------------------------------ */

static void add_violation(HfwReport *rep, const HfwTraceRing *ring,
                          HfwViolationKind kind, unsigned long cycle,
                          int step_id, int event_id,
                          const char *entity, const char *fmt, ...)
{
    HfwViolation *v;
    va_list ap;
    if (rep->n >= HFW_MAX_VIOLATIONS) {
        rep->dropped++;
        return;
    }
    v = &rep->items[rep->n++];
    memset(v, 0, sizeof(*v));
    v->kind = kind;
    v->cycle = cycle;
    v->step_id = step_id;
    v->event_id = event_id;
    snprintf(v->entity, HFW_NAME_LEN, "%s", entity);
    va_start(ap, fmt);
    vsnprintf(v->detail, sizeof(v->detail), fmt, ap);
    va_end(ap);
    trace_snapshot(ring, v);
}

/* ------------------------------------------------------------------ */
/* Model lookups                                                       */
/* ------------------------------------------------------------------ */

static HfwRegister *find_reg(HfwModel *m, const char *name)
{
    int i;
    for (i = 0; i < m->n_regs; i++)
        if (strcmp(m->regs[i].name, name) == 0)
            return &m->regs[i];
    return NULL;
}

static HfwIrq *find_irq(HfwModel *m, const char *name)
{
    int i;
    for (i = 0; i < m->n_irqs; i++)
        if (strcmp(m->irqs[i].name, name) == 0)
            return &m->irqs[i];
    return NULL;
}

static HfwWindow *find_window(HfwModel *m, const char *name)
{
    int i;
    for (i = 0; i < m->n_windows; i++)
        if (strcmp(m->windows[i].name, name) == 0)
            return &m->windows[i];
    return NULL;
}

static HfwBootStage *find_stage(HfwModel *m, const char *name)
{
    int i;
    for (i = 0; i < m->n_stages; i++)
        if (strcmp(m->stages[i].name, name) == 0)
            return &m->stages[i];
    return NULL;
}

static int check_done(const HfwModel *m, const char *check)
{
    int i;
    for (i = 0; i < m->n_checks_done; i++)
        if (strcmp(m->checks_done[i], check) == 0)
            return 1;
    return 0;
}

/* Copy a name through a local buffer: the source may point into the
 * model itself, and snprintf() straight into another field of the
 * same struct trips -Wrestrict, so the copy goes via a temp. */
static void copy_name(char *dst, const char *src)
{
    char tmp[HFW_NAME_LEN];
    snprintf(tmp, sizeof(tmp), "%s", src);
    memcpy(dst, tmp, sizeof(tmp));
}

static void mark_check_done(HfwModel *m, const char *check)
{
    if (check_done(m, check))
        return;
    if (m->n_checks_done >= HFW_MAX_CHECKS)
        return;
    copy_name(m->checks_done[m->n_checks_done], check);
    m->n_checks_done++;
}

/* One-shot synchronizer: armed by a `sync` step, consumed by the next
 * access / assertion of the named entity. Returns 1 if armed (consumes). */
static int sync_consume(HfwModel *m, const char *name)
{
    int i, j;
    for (i = 0; i < m->n_sync_armed; i++) {
        if (strcmp(m->sync_armed[i], name) == 0) {
            for (j = i + 1; j < m->n_sync_armed; j++)
                copy_name(m->sync_armed[j - 1], m->sync_armed[j]);
            m->n_sync_armed--;
            return 1;
        }
    }
    return 0;
}

static void sync_arm(HfwModel *m, const char *name)
{
    int i;
    for (i = 0; i < m->n_sync_armed; i++)
        if (strcmp(m->sync_armed[i], name) == 0)
            return; /* already armed */
    if (m->n_sync_armed >= HFW_MAX_REGS + HFW_MAX_IRQS)
        return;
    copy_name(m->sync_armed[m->n_sync_armed], name);
    m->n_sync_armed++;
}

static int clocks_sync(const HfwModel *m, const char *a, const char *b)
{
    int i;
    if (strcmp(a, b) == 0)
        return 1;
    for (i = 0; i < m->n_syncs; i++) {
        if ((strcmp(m->syncs[i].a, a) == 0 &&
             strcmp(m->syncs[i].b, b) == 0) ||
            (strcmp(m->syncs[i].a, b) == 0 &&
             strcmp(m->syncs[i].b, a) == 0))
            return 1;
    }
    return 0;
}

/* A window's event has occurred: record the cycle. The event is an
 * interrupt assert or a hardware-state entry, named by window->event. */
static void window_note_event(HfwModel *m, const char *event_name,
                              unsigned long cycle)
{
    int i;
    for (i = 0; i < m->n_windows; i++) {
        if (strcmp(m->windows[i].event, event_name) == 0) {
            m->window_last[i] = cycle;
            m->window_seen[i] = 1;
        }
    }
}

/* busy_by encoding: >= 0 is a driver step id, < 0 is a hardware event
 * id stored as -(event_id + 1). */
static void busy_open(HfwRegister *r, unsigned long from, unsigned long until,
                      int by)
{
    r->busy_from = from;
    r->busy_until = until;
    r->busy_by = by;
}

static void busy_describe(const HfwRegister *r, char *buf, size_t len)
{
    if (r->busy_by >= 0)
        snprintf(buf, len, "opened by step %d at c%lu", r->busy_by,
                 r->busy_from);
    else
        snprintf(buf, len, "opened by hw event %d at c%lu",
                 -r->busy_by - 1, r->busy_from);
}

/* ------------------------------------------------------------------ */
/* Hardware event application                                          */
/* ------------------------------------------------------------------ */

static void apply_event(HfwModel *m, HfwReport *rep, HfwTraceRing *ring,
                        const HfwEvent *e)
{
    switch (e->kind) {
    case HFW_EV_ASSERT: {
        HfwIrq *q = find_irq(m, e->target);
        trace_push(ring, "c%lu: hw assert %s", e->cycle, e->target);
        if (q == NULL)
            break; /* unreachable: resolve() guarantees it exists */
        /* Clock-domain crossing: the interrupt arrives from its own
         * domain into the firmware's domain. */
        if (strcmp(q->domain, m->core_clock) != 0 && !q->sync &&
            !clocks_sync(m, q->domain, m->core_clock) &&
            !sync_consume(m, q->name)) {
            add_violation(rep, ring, HFW_V_CDC, e->cycle, -1, e->id,
                          q->name,
                          "interrupt crosses from %s to %s with no "
                          "synchronizer and no declared sync relationship",
                          q->domain, m->core_clock);
        }
        if (!q->enabled && q->mode == HFW_IRQ_EDGE) {
            /* An edge asserted while disabled is lost outright. */
            q->ever_asserted = 1;
            q->last_assert_cycle = e->cycle;
            q->missed_reported = 1;
            add_violation(rep, ring, HFW_V_IRQ_MISSED, e->cycle, -1,
                          e->id, q->name,
                          "edge-triggered interrupt asserted while "
                          "disabled at c%lu; the edge is lost",
                          e->cycle);
            break;
        }
        q->asserted = 1;
        q->pending = 1;
        q->serviced = 0;
        q->missed_reported = 0;
        q->ever_asserted = 1;
        q->last_assert_cycle = e->cycle;
        window_note_event(m, q->name, e->cycle);
        break;
    }
    case HFW_EV_DEASSERT: {
        HfwIrq *q = find_irq(m, e->target);
        trace_push(ring, "c%lu: hw deassert %s", e->cycle, e->target);
        if (q == NULL)
            break;
        q->asserted = 0;
        if (q->pending && !q->serviced && !q->missed_reported) {
            q->missed_reported = 1;
            q->pending = 0;
            add_violation(rep, ring, HFW_V_IRQ_MISSED, e->cycle, -1,
                          e->id, q->name,
                          "interrupt deasserted at c%lu before it was "
                          "serviced (asserted c%lu)",
                          e->cycle, q->last_assert_cycle);
        } else {
            q->pending = 0;
        }
        break;
    }
    case HFW_EV_BUSY: {
        HfwRegister *r = find_reg(m, e->target);
        trace_push(ring, "c%lu: hw busy %s %lu cycles", e->cycle,
                   e->target, e->arg);
        if (r == NULL)
            break;
        busy_open(r, e->cycle, e->cycle + e->arg, -(e->id + 1));
        break;
    }
    case HFW_EV_STATE: {
        trace_push(ring, "c%lu: hw state %s", e->cycle, e->target);
        window_note_event(m, e->target, e->cycle);
        break;
    }
    case HFW_EV_RESET: {
        int i;
        trace_push(ring, "c%lu: hw reset", e->cycle);
        for (i = 0; i < m->n_regs; i++) {
            m->regs[i].value = m->regs[i].reset_value;
            m->regs[i].busy_until = 0;
            m->regs[i].busy_from = 0;
            m->regs[i].busy_by = 0;
        }
        for (i = 0; i < m->n_irqs; i++) {
            m->irqs[i].asserted = 0;
            m->irqs[i].pending = 0;
            m->irqs[i].serviced = 0;
            m->irqs[i].missed_reported = 0;
        }
        for (i = 0; i < m->n_windows; i++)
            m->window_seen[i] = 0;
        m->n_checks_done = 0;
        m->cur_stage[0] = '\0';
        m->in_crit = 0;
        m->n_sync_armed = 0;
        break;
    }
    }
}

/* ------------------------------------------------------------------ */
/* Driver step application                                             */
/* ------------------------------------------------------------------ */

/* Shared register-access checks: race, timing window, clock-domain
 * crossing. Returns nothing; records violations into rep. */
static void check_register_access(HfwModel *m, HfwReport *rep,
                                  HfwTraceRing *ring, HfwRegister *r,
                                  const HfwStep *s, int is_write)
{
    char by[80];
    if (s->cycle < r->busy_until) {
        busy_describe(r, by, sizeof(by));
        add_violation(rep, ring, HFW_V_RACE, s->cycle, s->id, -1,
                      r->name,
                      "%s at c%lu while %s is busy until c%lu (%s)",
                      is_write ? "write" : "read", s->cycle, r->name,
                      r->busy_until, by);
    }
    if (r->window[0] != '\0') {
        HfwWindow *w = find_window(m, r->window);
        int wi = (int)(w - m->windows);
        if (w != NULL) {
            if (!m->window_seen[wi]) {
                add_violation(rep, ring, HFW_V_WINDOW, s->cycle, s->id,
                              -1, r->name,
                              "%s at c%lu before window '%s' ever opened "
                              "(needs event '%s')",
                              is_write ? "write" : "read", s->cycle,
                              w->name, w->event);
            } else if (s->cycle < m->window_last[wi] + w->min_cycles ||
                       s->cycle > m->window_last[wi] + w->max_cycles) {
                add_violation(rep, ring, HFW_V_WINDOW, s->cycle, s->id,
                              -1, r->name,
                              "%s at c%lu outside window '%s' "
                              "[c%lu, c%lu] (event '%s' at c%lu)",
                              is_write ? "write" : "read", s->cycle,
                              w->name,
                              m->window_last[wi] + w->min_cycles,
                              m->window_last[wi] + w->max_cycles,
                              w->event, m->window_last[wi]);
            }
        }
    }
    if (strcmp(r->domain, m->core_clock) != 0 &&
        !clocks_sync(m, r->domain, m->core_clock) &&
        !sync_consume(m, r->name)) {
        add_violation(rep, ring, HFW_V_CDC, s->cycle, s->id, -1, r->name,
                      "%s crosses from %s to %s with no synchronizer "
                      "and no declared sync relationship",
                      is_write ? "write" : "read", r->domain,
                      m->core_clock);
    }
}

static void apply_step(HfwModel *m, HfwReport *rep, HfwTraceRing *ring,
                       const HfwStep *s)
{
    switch (s->kind) {
    case HFW_ST_WRITE: {
        HfwRegister *r = find_reg(m, s->target);
        trace_push(ring, "c%lu: step %d write %s=0x%08lx", s->cycle,
                   s->id, s->target, s->arg);
        if (r == NULL)
            break;
        check_register_access(m, rep, ring, r, s, 1);
        r->value = s->arg;
        if (r->busy_cycles > 0)
            busy_open(r, s->cycle, s->cycle + r->busy_cycles, s->id);
        break;
    }
    case HFW_ST_READ: {
        HfwRegister *r = find_reg(m, s->target);
        trace_push(ring, "c%lu: step %d read %s", s->cycle, s->id,
                   s->target);
        if (r == NULL)
            break;
        check_register_access(m, rep, ring, r, s, 0);
        break;
    }
    case HFW_ST_WAIT:
        trace_push(ring, "c%lu: step %d wait %lu", s->cycle, s->id,
                   s->arg);
        break;
    case HFW_ST_IRQ_ENABLE: {
        HfwIrq *q = find_irq(m, s->target);
        trace_push(ring, "c%lu: step %d irq_enable %s", s->cycle, s->id,
                   s->target);
        if (q != NULL)
            q->enabled = 1;
        break;
    }
    case HFW_ST_IRQ_DISABLE: {
        HfwIrq *q = find_irq(m, s->target);
        trace_push(ring, "c%lu: step %d irq_disable %s", s->cycle, s->id,
                   s->target);
        if (q != NULL)
            q->enabled = 0;
        break;
    }
    case HFW_ST_HANDLE: {
        HfwIrq *q = find_irq(m, s->target);
        int i;
        trace_push(ring, "c%lu: step %d handle %s", s->cycle, s->id,
                   s->target);
        if (q == NULL)
            break;
        if (!q->enabled) {
            add_violation(rep, ring, HFW_V_IRQ_DISABLED, s->cycle, s->id,
                          -1, q->name,
                          "handler ran at c%lu while %s was disabled",
                          s->cycle, q->name);
            /* The handler ran anyway: clear the pending state so the
             * report does not cascade into a spurious missed. */
            q->pending = 0;
            q->serviced = 1;
            break;
        }
        if (!q->pending) {
            add_violation(rep, ring, HFW_V_IRQ_DOUBLE, s->cycle, s->id,
                          -1, q->name,
                          "handler ran at c%lu with no pending assertion "
                          "of %s", s->cycle, q->name);
            break;
        }
        for (i = 0; i < m->n_irqs; i++) {
            if (m->irqs[i].pending && m->irqs[i].priority > q->priority) {
                add_violation(rep, ring, HFW_V_IRQ_ORDER, s->cycle,
                              s->id, -1, q->name,
                              "handled %s (priority %d) at c%lu while %s "
                              "(priority %d) was pending",
                              q->name, q->priority, s->cycle,
                              m->irqs[i].name, m->irqs[i].priority);
                break;
            }
        }
        q->serviced = 1;
        q->pending = 0;
        break;
    }
    case HFW_ST_CHECK:
        trace_push(ring, "c%lu: step %d check %s", s->cycle, s->id,
                   s->target);
        mark_check_done(m, s->target);
        break;
    case HFW_ST_HANDOFF: {
        HfwBootStage *stage = find_stage(m, s->target);
        const char *expected;
        char expected_buf[HFW_NAME_LEN];
        trace_push(ring, "c%lu: step %d handoff %s", s->cycle, s->id,
                   s->target);
        if (stage == NULL)
            break;
        if (m->cur_stage[0] == '\0') {
            /* First handoff must target the head of the chain. */
            snprintf(expected_buf, HFW_NAME_LEN, "%s",
                     m->stages[0].name);
            expected = expected_buf;
        } else {
            HfwBootStage *cur = find_stage(m, m->cur_stage);
            if (cur == NULL || strcmp(cur->next, "none") == 0) {
                add_violation(rep, ring, HFW_V_BOOT_ORDER, s->cycle,
                              s->id, -1, s->target,
                              "handoff to %s at c%lu after the boot "
                              "chain already ended at %s",
                              s->target, s->cycle, m->cur_stage);
                break;
            }
            expected = cur->next;
        }
        if (strcmp(s->target, expected) != 0) {
            add_violation(rep, ring, HFW_V_BOOT_ORDER, s->cycle, s->id,
                          -1, s->target,
                          "handoff to %s at c%lu; expected %s (current "
                          "stage %s)", s->target, s->cycle, expected,
                          m->cur_stage[0] != '\0' ? m->cur_stage
                                                  : "(none)");
            break;
        }
        if (!check_done(m, stage->check)) {
            add_violation(rep, ring, HFW_V_BOOT_CHECK, s->cycle, s->id,
                          -1, s->target,
                          "handoff to %s at c%lu without the required "
                          "check '%s'", s->target, s->cycle,
                          stage->check);
            break;
        }
        snprintf(m->cur_stage, HFW_NAME_LEN, "%s", stage->name);
        break;
    }
    case HFW_ST_SYNC:
        trace_push(ring, "c%lu: step %d sync %s", s->cycle, s->id,
                   s->target);
        sync_arm(m, s->target);
        break;
    case HFW_ST_CRIT_ENTER:
        trace_push(ring, "c%lu: step %d crit_enter", s->cycle, s->id);
        m->in_crit = 1;
        break;
    case HFW_ST_CRIT_EXIT:
        trace_push(ring, "c%lu: step %d crit_exit", s->cycle, s->id);
        m->in_crit = 0;
        break;
    }
}

/* ------------------------------------------------------------------ */
/* The combined simulation                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    unsigned long cycle;
    int is_event; /* 1 = hardware event, 0 = driver step */
    int idx;
} HfwTimelineEntry;

static int timeline_cmp(const void *a, const void *b)
{
    const HfwTimelineEntry *x = (const HfwTimelineEntry *)a;
    const HfwTimelineEntry *y = (const HfwTimelineEntry *)b;
    if (x->cycle != y->cycle)
        return x->cycle < y->cycle ? -1 : 1;
    /* Hardware events apply before driver steps at a shared cycle. */
    if (x->is_event != y->is_event)
        return x->is_event ? -1 : 1;
    return x->idx - y->idx;
}

int hwfw_verify(HfwModel *m, HfwReport *rep)
{
    HfwTimelineEntry *tl;
    int n_tl = 0, i;
    HfwTraceRing ring;
    memset(rep, 0, sizeof(*rep));
    memset(&ring, 0, sizeof(ring));

    tl = (HfwTimelineEntry *)malloc(
        sizeof(HfwTimelineEntry) *
        (size_t)(m->n_events + m->n_steps > 0 ? m->n_events + m->n_steps
                                              : 1));
    if (tl == NULL)
        return -1;
    for (i = 0; i < m->n_events; i++) {
        tl[n_tl].cycle = m->events[i].cycle;
        tl[n_tl].is_event = 1;
        tl[n_tl].idx = i;
        n_tl++;
    }
    for (i = 0; i < m->n_steps; i++) {
        tl[n_tl].cycle = m->steps[i].cycle;
        tl[n_tl].is_event = 0;
        tl[n_tl].idx = i;
        n_tl++;
    }
    qsort(tl, (size_t)n_tl, sizeof(HfwTimelineEntry), timeline_cmp);

    for (i = 0; i < n_tl; i++) {
        if (tl[i].is_event)
            apply_event(m, rep, &ring, &m->events[tl[i].idx]);
        else
            apply_step(m, rep, &ring, &m->steps[tl[i].idx]);
    }
    free(tl);

    /* End of trace: anything still pending and never serviced was
     * missed. */
    for (i = 0; i < m->n_irqs; i++) {
        HfwIrq *q = &m->irqs[i];
        if (q->pending && !q->serviced && !q->missed_reported) {
            q->missed_reported = 1;
            add_violation(rep, &ring, HFW_V_IRQ_MISSED,
                          q->last_assert_cycle, -1, -1, q->name,
                          "interrupt asserted at c%lu was never "
                          "serviced before the end of the trace",
                          q->last_assert_cycle);
        }
    }
    return rep->n;
}
