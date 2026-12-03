#ifndef KERNEL_H
#define KERNEL_H

#include <stdint.h>

/*
 * A small preemptive kernel. Tasks run on their own stacks; the kernel swaps
 * them on every 1 ms tick, and a task can sleep with kernel_delay().
 *
 * Contract: call kernel_task_create() once per task (the first one created
 * runs first), then kernel_start(), which never returns: main() and its stack
 * are abandoned. A task function must never return. The kernel adds its own
 * idle task, which sleeps in WFI whenever no task is ready.
 *
 * The kernel owns SysTick, PendSV and SVC, so a program that links it must not
 * use them, nor call delay_ms()/delay_us(), which take over SysTick.
 */

#define KERNEL_MAX_TASKS 4u            /* application tasks, idle not counted */

/* Add a task. Stops forever if there is no room (a setup mistake). */
void kernel_task_create(void (*entry)(void));

/* Start the scheduler and run the first task. Does not return. */
void kernel_start(void);

/* Sleep the calling task. Wakes on the n-th tick from now, so the real time
   is between n-1 and n ms (the current tick is already part way through).
   Never call it from an interrupt, from the idle task or inside a critical
   section. */
void kernel_delay(uint32_t ms);

/* Ticks (ms) since kernel_start(). Wraps after about 49 days. */
uint32_t kernel_ticks(void);

/*
 * Critical section: while inside, no task swap can happen, so shared data can
 * be read and modified without another task getting in between. Interrupts
 * more urgent than the swap priority still run. Keep it very short (a few
 * instructions): a tick that arrives meanwhile waits, it is not lost, but it
 * is late. Never yield or wait inside it. Nesting works if each exit gets the
 * value returned by its own enter:
 *
 *     uint32_t m = kernel_enter_critical();
 *     shared = shared + 1u;
 *     kernel_exit_critical(m);
 */
uint32_t kernel_enter_critical(void);
void kernel_exit_critical(uint32_t saved);

#endif
