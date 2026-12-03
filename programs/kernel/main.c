#include "stm32f4xx.h"
#include "kernel.h"

/*
 * Step 4b: the shared counter from 4a, now protected by a critical section.
 *
 * Contract: task A and task B each loop forever. Every pass bumps the task's
 * own counter (a_count / b_count, written by that task only, so it is safe) and
 * then the shared `total` inside kernel_enter_critical() / _exit_critical().
 * total == a_count + b_count must now hold (read all three with the debugger;
 * allow 1 if the halt lands between a task's two updates).
 *
 * Why it works: `total = total + 1u` is load, add, store. Inside the critical
 * section SysTick cannot take the CPU between the load and the store, so no
 * task can resume with a stale value and erase the other's work. In 4a, without
 * it, about half of all increments were lost.
 *
 * volatile: without it the compiler keeps `total` in a register across the
 * loop and writes it back rarely, which hides the bug a different way.
 *
 * The own counter is bumped first, so a halt between the two lines leaves
 * a_count + b_count at most 1 above total from that cause alone.
 */

static volatile uint32_t total;
static volatile uint32_t a_count;
static volatile uint32_t b_count;

static void total_increment(void)
{
    uint32_t mask = kernel_enter_critical();

    total = total + 1u;
    kernel_exit_critical(mask);
}

static void entry_a(void)
{
    for (;;) {
        a_count = a_count + 1u;
        total_increment();
    }
}

static void entry_b(void)
{
    for (;;) {
        b_count = b_count + 1u;
        total_increment();
    }
}

int main(void)
{
    kernel_task_create(TASK_A, entry_a);
    kernel_task_create(TASK_B, entry_b);
    kernel_start(TASK_A);               /* does not return */
}
