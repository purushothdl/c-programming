#ifndef KERNEL_H
#define KERNEL_H

#include <stdint.h>

/*
 * Two-task kernel: tasks run on their own stacks and are swapped by PendSV,
 * which SysTick requests every SLICE_TICKS ms. See kernel.c for the mechanism.
 *
 * Contract: call kernel_task_create() once for each task, then kernel_start().
 * kernel_start() never returns: main() and its stack are abandoned. A task
 * function must never return either. The kernel owns SysTick, PendSV and SVC,
 * so a program that links it cannot use them for anything else (and must not
 * call delay_ms()/delay_us(), which take over SysTick).
 */

enum { TASK_A, TASK_B, TASK_COUNT };

/* Build the stack of task `id` so that its first run starts at entry(). */
void kernel_task_create(unsigned id, void (*entry)(void));

/* Start the scheduler and run task `first`. Does not return. */
void kernel_start(unsigned first);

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
