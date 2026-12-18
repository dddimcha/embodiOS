# embodiOS kernel

The [control probe](../docs/control-probe.md) runs local GGUF inference and a simulated motor controller inside a single freestanding kernel.

| Experiment | Entry points |
|---|---|
| Pause inference and count callbacks | [Motor commands](core/cmd_motor.c), [periodic timer](core/rt_timer.c) |
| Replay synthetic muscle activity | [EMG commands](core/cmd_emg.c), [signal processing](core/emg/dsp.c), [classifier](core/emg/classify.c) |
| Generate tokens locally | [Streaming inference](ai/streaming_inference.c), [BPE tokenizer](ai/bpe_tokenizer.c) |

The model and timer share kernel memory. A successful pause test demonstrates concurrent progress under one workload. Fault isolation and physical response timing remain open questions.

### Task Scheduler

The kernel implements an RTOS-style priority scheduler for kernel tasks. Timer callbacks execute in interrupt context.

#### Priority Scheduling
- **Priority Levels**: 0-31 (0 = highest priority, 31 = lowest)
- **Preemptive**: High-priority tasks immediately preempt lower-priority tasks
- **Round-Robin**: Tasks with equal priority use round-robin scheduling (10-tick time quantum)
- **Timer-Based**: Preemption occurs on timer interrupts (10ms tick rate)

Interrupts are enabled at the end of `kernel_main()` once the heap, console,
model runtime and scheduler are up: the 8259 PIC is remapped to INT 0x20-0x2F,
PIT IRQ0 drives the system tick (100 Hz) and `scheduler_tick()`, and `sti`
sets IF. The boot context is adopted as task `main`, so the shell itself is
preemptible. Boot with `poll` on the kernel cmdline to keep the legacy
polling mode (no interrupts). Kernel test mode (`-append test`) runs before
the interrupt-enable point, so tests always execute in polling mode. Try
`tasktest` in the shell for a live preemption demo and `uptime`/`tasks` for
tick and scheduler statistics.

### Power Management

`kernel_loop` sleeps with `hlt` whenever the shell is idle and interrupts
are enabled (wakes on the next PIT tick, 100 Hz quantum) — host CPU usage
drops from ~100% (busy polling) to ~2% in QEMU. Shell commands (see
`core/cmd_power.c`):

- `shutdown` / `poweroff` / `halt` — ACPI S5 poweroff via PM1a_CNT
  (`SLP_TYP|SLP_EN`); the southbridge (PIIX4 on i440fx, ICH9 on Q35) is
  probed through PCI config space (PMBASE @ 0x40), QEMU default 0x600 is
  the fallback. QEMU exits with status 0.
- `reboot` / `reset` — PCI reset control (port 0xCF9), then 8042 keyboard
  controller pulse, then a deliberate triple fault as last resort.
- `power` — power status: uptime, idle `hlt` loop count (rough idle % of
  ticks), interrupt state (IF flag).

The kernel test framework keeps using `isa-debug-exit` (port 0x501) for its
own shutdown; it runs before interrupts are enabled and is unaffected.

#### Deadline Support
- Tasks can specify absolute deadlines (in timer ticks)
- Deadline-aware scheduling automatically boosts priority for tasks approaching deadlines (<10 ticks)
- Missed deadlines are logged for debugging and analysis
- Deadline of 0 means no deadline constraint

#### Priority Inheritance Protocol
Prevents unbounded priority inversion in mixed-criticality systems:
- When a high-priority task blocks on a resource held by a low-priority task, the low-priority task inherits the high priority
- Transitive inheritance: priority propagates through blocking chains (A waits for B waits for C)
- Priority is restored to original level when the resource is released
- Priority inversions are detected and logged with task details

#### API Functions
```c
// Task creation with priority
task_t* task_create(const char *name, task_func_t entry, void *arg, uint8_t priority);

// Priority management
void task_set_priority(task_t *task, uint8_t priority);
uint8_t task_get_priority(task_t *task);

// Deadline management
void task_set_deadline(task_t *task, uint64_t deadline_ticks);
uint64_t task_get_deadline(task_t *task);

// Preemption control (for critical sections)
void scheduler_disable_preemption(void);
void scheduler_enable_preemption(void);

// Priority inheritance (used internally by synchronization primitives)
void task_inherit_priority(task_t *from, task_t *to);
void task_restore_priority(task_t *task);
```

#### Use Cases
- **Safety-Critical Inference**: High-priority tasks for real-time control decisions (e.g., collision detection in robotics)
- **Background Processing**: Lower-priority tasks for model training or data logging
- **Time-Bounded Operations**: Deadline support for guaranteeing inference completion times
- **Mixed Workloads**: Run multiple AI models with different criticality levels on a single system

#### Scheduler Statistics
The scheduler tracks key metrics:
- Context switches: Total number of task switches
- Preemptions: Number of times high-priority tasks preempted running tasks
- Priority inversions: Number of detected priority inversion events
- Access via `scheduler_stats()` for debugging and performance analysis

## Building

### Prerequisites
- GCC cross-compiler for target architecture
- GNU Make
- GRUB2 (for x86_64 ISO creation)

### Build Commands
```bash
# Build for x86_64 (default)
make

# Build for ARM64
make ARCH=aarch64

# Create bootable ISO (x86_64 only)
make iso

# Clean build artifacts
make clean
```

## Next steps

See the [quickstart](../docs/QUICKSTART.md), [board guide](../docs/RASPBERRY_PI.md) and [engineering roadmap](../docs/ROADMAP.md). Use separate clean build trees when switching architectures or boards.

[Apache 2.0](../LICENSE)
