/*
 * seamcheck - cross-boundary hardware/firmware verification
 *
 * hwfw.h: the combined hardware + firmware model, the violation record,
 * and the counterexample trace. All original work, written from scratch.
 *
 * The model is deliberately small: it captures the seam between a hardware
 * block and its firmware driver - registers, interrupts, clock domains,
 * reset behaviour, timing windows, and the secure-boot handoff chain -
 * and nothing else. A verifier that cannot see the seam cannot check it.
 */

#ifndef SEAMCHECK_HWFW_H
#define SEAMCHECK_HWFW_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Limits (fixed-size tables keep the tool dependency-free and        */
/* deterministic: no allocator behaviour leaks into a verdict)        */
/* ------------------------------------------------------------------ */

#define HFW_NAME_LEN   48
#define HFW_MAX_CLOCKS 16
#define HFW_MAX_SYNCS  16
#define HFW_MAX_REGS   64
#define HFW_MAX_WINDOWS 32
#define HFW_MAX_IRQS   32
#define HFW_MAX_STAGES 16
#define HFW_MAX_CHECKS 32
#define HFW_MAX_STATES 32
#define HFW_MAX_EVENTS 512
#define HFW_MAX_STEPS  512
#define HFW_MAX_VIOLATIONS 128
#define HFW_TRACE_DEPTH 8
#define HFW_TRACE_LINE 160

/* ------------------------------------------------------------------ */
/* Hardware model                                                      */
/* ------------------------------------------------------------------ */

typedef enum { HFW_ACC_RO, HFW_ACC_RW, HFW_ACC_WO } HfwAccess;
typedef enum { HFW_IRQ_LEVEL, HFW_IRQ_EDGE } HfwIrqMode;

typedef struct {
    char name[HFW_NAME_LEN];
    unsigned long period_ps; /* informational; domain identity is the name */
} HfwClock;

typedef struct {
    char a[HFW_NAME_LEN];
    char b[HFW_NAME_LEN];
} HfwSyncPair; /* two clocks declared synchronous: crossings are safe */

typedef struct {
    char name[HFW_NAME_LEN];
    unsigned long addr;
    HfwAccess access;
    unsigned long reset_value;
    char domain[HFW_NAME_LEN]; /* clock name the register lives in */
    unsigned long busy_cycles; /* hardware holds the register this long
                                  after a write (transaction window) */
    char window[HFW_NAME_LEN]; /* timing window name, or "" for none */
    /* runtime state */
    unsigned long value;
    unsigned long busy_until;  /* base cycle; 0 = not busy */
    unsigned long busy_from;   /* cycle the current busy window opened */
    int busy_by;               /* id of the event/step that opened it */
} HfwRegister;

typedef struct {
    char name[HFW_NAME_LEN];
    char event[HFW_NAME_LEN]; /* irq name (assert) or hwstate name (entry) */
    unsigned long min_cycles;
    unsigned long max_cycles;
} HfwWindow;

typedef struct {
    char name[HFW_NAME_LEN];
    char domain[HFW_NAME_LEN];
    int priority; /* higher number = higher priority */
    HfwIrqMode mode;
    int sync; /* 1 = the crossing into firmware is synchronized */
    /* runtime state */
    int asserted;
    int pending;
    int enabled;
    int serviced; /* 1 = the current assertion has been handled */
    int ever_asserted;
    int missed_reported; /* 1 = this assertion already reported missed */
    unsigned long last_assert_cycle;
} HfwIrq;

typedef struct {
    char name[HFW_NAME_LEN];
    char check[HFW_NAME_LEN]; /* check that must pass before entering this stage */
    char next[HFW_NAME_LEN];  /* next stage name, or "none" */
} HfwBootStage;

typedef struct {
    char name[HFW_NAME_LEN];
} HfwHwState;

/* ------------------------------------------------------------------ */
/* Hardware autonomous events (the timeline the firmware must survive) */
/* ------------------------------------------------------------------ */

typedef enum {
    HFW_EV_ASSERT,   /* target = irq name */
    HFW_EV_DEASSERT, /* target = irq name */
    HFW_EV_BUSY,     /* target = register name, arg = busy cycles */
    HFW_EV_STATE,    /* target = hwstate name */
    HFW_EV_RESET     /* target ignored: all registers to reset values */
} HfwEventKind;

typedef struct {
    unsigned long cycle;
    HfwEventKind kind;
    char target[HFW_NAME_LEN];
    unsigned long arg;
    int id; /* sequence number, for trace references */
} HfwEvent;

/* ------------------------------------------------------------------ */
/* Firmware driver program (ordered steps on the same timeline)        */
/* ------------------------------------------------------------------ */

typedef enum {
    HFW_ST_WRITE,       /* target = register, arg = value */
    HFW_ST_READ,        /* target = register */
    HFW_ST_WAIT,        /* arg = cycles */
    HFW_ST_IRQ_ENABLE,  /* target = irq */
    HFW_ST_IRQ_DISABLE, /* target = irq */
    HFW_ST_HANDLE,      /* target = irq: run its handler (ack + service) */
    HFW_ST_CHECK,       /* target = check id: perform a boot check */
    HFW_ST_HANDOFF,     /* target = boot stage: hand execution to it */
    HFW_ST_SYNC,        /* target = register or irq: arm a synchronizer
                           for the next access / assertion (one-shot) */
    HFW_ST_CRIT_ENTER,
    HFW_ST_CRIT_EXIT
} HfwStepKind;

typedef struct {
    unsigned long cycle;
    HfwStepKind kind;
    char target[HFW_NAME_LEN];
    unsigned long arg;
    int id; /* sequence number, for trace references */
} HfwStep;

/* ------------------------------------------------------------------ */
/* The combined model                                                  */
/* ------------------------------------------------------------------ */

typedef struct {
    char core_clock[HFW_NAME_LEN]; /* the clock domain the firmware runs in */
    int core_clock_set;

    HfwClock clocks[HFW_MAX_CLOCKS];
    int n_clocks;
    HfwSyncPair syncs[HFW_MAX_SYNCS];
    int n_syncs;
    HfwRegister regs[HFW_MAX_REGS];
    int n_regs;
    HfwWindow windows[HFW_MAX_WINDOWS];
    int n_windows;
    HfwIrq irqs[HFW_MAX_IRQS];
    int n_irqs;
    HfwBootStage stages[HFW_MAX_STAGES];
    int n_stages;
    HfwHwState states[HFW_MAX_STATES];
    int n_states;
    HfwEvent events[HFW_MAX_EVENTS];
    int n_events;
    HfwStep steps[HFW_MAX_STEPS];
    int n_steps;

    /* runtime */
    char checks_done[HFW_MAX_CHECKS][HFW_NAME_LEN];
    int n_checks_done;
    char cur_stage[HFW_NAME_LEN]; /* "" = before the first stage */
    int in_crit;
    unsigned long window_last[HFW_MAX_WINDOWS];
    int window_seen[HFW_MAX_WINDOWS];
    char sync_armed[HFW_MAX_REGS + HFW_MAX_IRQS][HFW_NAME_LEN];
    int n_sync_armed;
} HfwModel;

/* ------------------------------------------------------------------ */
/* Violations and counterexample traces                                */
/* ------------------------------------------------------------------ */

typedef enum {
    HFW_V_RACE,         /* firmware touched a register mid-transaction */
    HFW_V_IRQ_MISSED,   /* an asserted interrupt was never serviced */
    HFW_V_IRQ_DOUBLE,   /* a handler ran with nothing pending */
    HFW_V_IRQ_ORDER,    /* a lower-priority interrupt was handled first */
    HFW_V_IRQ_DISABLED, /* a handler ran while its interrupt was disabled */
    HFW_V_CDC,          /* unsynchronized clock-domain crossing */
    HFW_V_BOOT_CHECK,   /* handoff without the required check */
    HFW_V_BOOT_ORDER,   /* handoff to the wrong stage */
    HFW_V_WINDOW        /* access outside the hardware's legal window */
} HfwViolationKind;

typedef struct {
    HfwViolationKind kind;
    unsigned long cycle;
    int step_id;  /* -1 when the violation came from a hardware event */
    int event_id; /* -1 when the violation came from a driver step */
    char entity[HFW_NAME_LEN]; /* the register / irq / stage at fault */
    char detail[256];
    char trace[HFW_TRACE_DEPTH][HFW_TRACE_LINE];
    int n_trace;
} HfwViolation;

typedef struct {
    HfwViolation items[HFW_MAX_VIOLATIONS];
    int n;
    int dropped; /* violations beyond the table, counted not lost silently */
} HfwReport;

/* Human-readable kind name, e.g. "RACE". */
const char *hwfw_violation_kind_name(HfwViolationKind kind);

/* ------------------------------------------------------------------ */
/* Model construction / parsing                                        */
/* ------------------------------------------------------------------ */

/* Zero a model and set sane defaults (all interrupts enabled). */
void hwfw_model_init(HfwModel *m);

/* Parse a .hfw model file. Returns 0 on success; on failure returns -1
 * and writes a one-line diagnostic (with line number) into err. */
int hwfw_model_parse_file(HfwModel *m, const char *path,
                          char *err, size_t err_len);

/* Resolve cross-references and check the model is well formed
 * (unknown names, duplicate names, missing core clock). Returns 0 on
 * success, -1 with a diagnostic in err on failure. */
int hwfw_model_resolve(HfwModel *m, char *err, size_t err_len);

/* ------------------------------------------------------------------ */
/* Verification                                                        */
/* ------------------------------------------------------------------ */

/* Run the combined simulation and fill rep with every violation found.
 * Returns the number of violations (0 = the design is clean). */
int hwfw_verify(HfwModel *m, HfwReport *rep);

#ifdef __cplusplus
}
#endif

#endif /* SEAMCHECK_HWFW_H */
