# seamcheck — Cross-Boundary Hardware/Firmware Verification

A pure-C11, zero-dependency tool that models the seam between a
hardware block and its firmware driver and proves boundary properties
across the combined model. Original work, written from scratch.

## Why

Bugs no longer live purely in RTL or purely in software. They live in
the timing, clocking, and security boundaries between hardware blocks
and embedded firmware — and existing EDA tools verify RTL in
isolation, leaving that seam largely unverified before tape-out.

The scale of the problem is real and measured. The 2026 Siemens EDA
and Wilson Research Group Functional Verification Study (Harry Foster,
"The 2026 Functional Verification Study: Evidence of a New
Verification Operating State," Verification Horizons, 8 September
2026) reports that only **5% of IC/ASIC projects achieved
first-silicon success in 2026, down from 14.4% in 2024**, across 604
qualified participants (320 IC/ASIC, 284 FPGA) — and 97% of IC/ASIC
projects now include at least one embedded processor. Two honest
caveats, from the study's own coverage: the 2024 and 2026 results use
a changed recruitment approach, so the year-over-year comparison
needs care; and the study does **not** attribute the decline to any
single cause. seamcheck's boundary focus is our hypothesis about
where a large share of the failures hide — the study establishes the
size of the hole, not what dug it.

## What it checks

Given one `.hfw` model (hardware block + firmware driver on a shared
timeline), seamcheck verifies:

| Check | What it catches |
|---|---|
| `RACE` | Firmware reads/writes a register while a hardware transaction is in flight on it |
| `IRQ_MISSED` | An asserted interrupt is never serviced (edge lost while disabled, line dropped, or trace ends with it pending) |
| `IRQ_DOUBLE` | A handler runs with no pending assertion |
| `IRQ_ORDER` | A lower-priority interrupt is handled while a higher-priority one is pending |
| `IRQ_DISABLED` | A handler runs while its interrupt is disabled |
| `CDC` | A register or interrupt crosses clock domains with no synchronizer and no declared sync relationship |
| `BOOT_CHECK` | A boot handoff happens without the required check |
| `BOOT_ORDER` | A boot handoff goes to the wrong stage, or after the chain ended |
| `WINDOW` | A register is touched outside its legal timing window |

Every violation carries a **counterexample trace**: the last few
timeline entries before the violation, naming the step, the register
or interrupt, and the cycle.

## Build and test

```sh
make          # builds build/seamcheck
make test     # runs the suite (9 cases)
make asan     # address/undefined-sanitizer build + tests
```

## Usage

```sh
./build/seamcheck tests/models/clean.hfw
# seamcheck: tests/models/clean.hfw: CLEAN (0 violations)

./build/seamcheck tests/models/race.hfw
# seamcheck: tests/models/race.hfw: VIOLATIONS: 1
# [1] RACE c12 step 9: CTRL: write at c12 while CTRL is busy until c18
#     (opened by hw event 2 at c10)
#     counterexample trace:
#       c5: hw assert IRQ_DMA
#       c6: step 3 handle IRQ_DMA
#       c8: step 4 write CTRL=0x00000001
#       c9: step 5 sync PERSTAT
#       c10: hw busy CTRL 8 cycles
#       c10: step 6 read PERSTAT
#       c12: step 9 write CTRL=0x00000002
```

Exit codes: `0` clean, `1` violations found, `2` usage or parse error.

## The model format (`.hfw`)

One directive per line; `#` starts a comment. Cycles are abstract
base-clock cycles; hardware events apply before driver steps at a
shared cycle.

```text
clock clk_sys 1000            # a clock domain (period in ps, informational)
clock clk_per 8000
sync clk_sys clk_per          # optional: clocks are synchronous
core clock clk_sys            # the domain the firmware runs in

register CTRL addr 0x40000000 access rw reset 0x00000000 \
         domain clk_sys busy 4 window WIN_DMA
#   busy N  = hardware holds the register N cycles after a write
#   window  = legal access window (see below)

window WIN_DMA after IRQ_DMA min 2 max 20
#   accesses to a register with this window are legal only
#   2-20 cycles after IRQ_DMA asserts (or the named hwstate is entered)

interrupt IRQ_DMA domain clk_per priority 2 mode edge sync
#   sync flag = the crossing into firmware is synchronized

bootstage BOOT0 check check_sig0 next BOOT1
bootstage BOOT1 check check_sig1 next none
#   handoff to a stage requires its check to have been performed,
#   and stages must be entered in chain order

hwstate IDLE

event 5 assert IRQ_DMA
event 20 deassert IRQ_DMA
event 10 busy CTRL 8          # hardware opens a transaction on CTRL
event 3 state IDLE
event 0 reset                 # all registers to reset values

step 1 handle IRQ_TICK
step 2 check check_sig0
step 3 handoff BOOT0
step 8 write CTRL 0x00000001
step 9 sync PERSTAT           # arm a one-shot synchronizer for PERSTAT
step 10 read PERSTAT
step 12 wait 4
step 14 irq_enable IRQ_DMA
step 15 irq_disable IRQ_DMA
step 16 crit_enter
step 17 crit_exit
```

Semantics worth knowing before you write a model:

- **Race:** a driver write starts a busy window of the register's
  `busy` cycles; a hardware `busy` event does the same. Any driver
  read/write inside a busy window is a race.
- **Interrupts:** level lines latch pending until serviced or
  deasserted; an edge asserted while disabled is lost immediately.
  Deasserting a pending, unserviced interrupt is a miss. Handling
  with nothing pending is a double. Handling while a higher-priority
  interrupt is pending is an ordering fault.
- **CDC:** an access or assertion is safe if the two domains are the
  same clock, are declared `sync`, carry the interrupt's `sync` flag,
  or are covered by a one-shot `sync` step for that entity.
- **Boot:** the first handoff must target the first declared stage;
  every later handoff must target the current stage's `next`; every
  handoff requires the target stage's `check` to have been performed
  by an earlier `check` step.
- **Windows:** a window opens on the named event (interrupt assert
  or state entry) and stays open for its `[min, max]` cycle range
  after the most recent occurrence. Access before the window ever
  opened is also a violation.
- **Reset:** restores register reset values, clears busy windows,
  pending interrupts, performed checks, the current boot stage, and
  armed synchronizers.

## Honest limits

- **Trace semantics, not RTL semantics.** seamcheck verifies the
  *model* of the seam: the timeline you wrote. It cannot find bugs
  in behaviour the model does not express. A clean verdict means
  "this model has no boundary violation", not "this chip is correct".
- **No automatic hardware behaviour.** Hardware does nothing unless
  the model schedules an event for it. There is no RTL import, no
  automatic DMA engine, no bus protocol model — the events are the
  specification.
- **Single driver thread.** The driver program is one ordered step
  list. `crit_enter`/`crit_exit` are recorded in the trace but the
  current checker set does not use them to mask interrupts; interrupt
  masking is expressed with `irq_disable`/`irq_enable` instead.
- **Abstract cycles.** Clock periods are recorded but timing is
  checked in base cycles; there is no picosecond-accurate edge
  alignment between domains. CDC checking is about *whether* a
  crossing is synchronized, not about metastability windows.
- **Boot checks are opaque.** A `check` step asserts that a check
  was performed; seamcheck does not verify the cryptography of a
  signature check or the contents of a hash. It proves the handoff
  discipline, not the check itself.
- **Fixed-size tables.** 16 clocks, 64 registers, 32 interrupts,
  16 boot stages, 512 events, 512 steps, 128 violations per run.
  Larger models need the limits raised in `src/hwfw.h`.
