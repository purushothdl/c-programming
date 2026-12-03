#include "stm32f4xx.h"
#include "kernel.h"
#include "kernel_private.h"
#include "port.h"

/*
 * The scheduler: which task runs, and for how long. The context switch itself
 * is in port_cm4.c.
 *
 * Contract: tasks are READY or BLOCKED. Every tick (1 ms) kernel_tick() wakes
 * the blocked tasks whose time has come and picks the next READY task, going
 * round the tasks in the order they were created. The idle task runs only when
 * nothing else is ready, so it is never chosen over a ready task.
 *
 * Who changes a task's state (one writer at a time):
 *   - the task itself sets BLOCKED, inside a critical section (kernel_delay)
 *   - kernel_tick sets BLOCKED -> READY, in the SysTick handler
 *   - PendSV changes no state: it only swaps stacks
 * SysTick cannot run during a critical section, so a half-written state (BLOCKED
 * with the old wake time) is never seen.
 */

#define STACK_WORDS 128u               /* 512 bytes per task stack */

/* 8-byte aligned: the core keeps the stack 8-byte aligned on exception entry
   (CCR.STKALIGN). */
static uint32_t stacks[KERNEL_MAX_TASKS][STACK_WORDS] __attribute__((aligned(8)));
static uint32_t idle_stack[STACK_WORDS] __attribute__((aligned(8)));

static task_t   tasks[KERNEL_MAX_TASKS];
static task_t   idle_task;
static unsigned task_count;
static unsigned last_run;              /* index of the task picked last */

task_t *volatile current_task;
task_t *volatile next_task;

static volatile uint32_t tick_count;
static volatile uint32_t idle_count;   /* how often idle woke from WFI */

/* ---- Picking ---------------------------------------------------------- */

/* The next READY task after last_run, wrapping round, so equal tasks take
   turns. The loop ends on last_run itself, so a lone ready task is picked
   again. Falls back to idle when nothing is ready. */
static task_t *pick_next(void)
{
    for (unsigned i = 1u; i <= task_count; i++) {
        unsigned idx = (last_run + i) % task_count;

        if (tasks[idx].state == TASK_READY) {
            last_run = idx;
            return &tasks[idx];
        }
    }
    return &idle_task;
}

/* Choose, and ask for a swap only if the choice is another task. Called from
   SysTick, or from a task inside a critical section. */
static void schedule(void)
{
    task_t *n = pick_next();

    if (n != current_task) {
        next_task = n;
        port_request_swap();
    }
}

/* ---- The tick --------------------------------------------------------- */

/* The signed difference makes the compare correct across the 32-bit wrap. */
void kernel_tick(void)
{
    tick_count++;
    for (unsigned i = 0u; i < task_count; i++) {
        if (tasks[i].state == TASK_BLOCKED &&
            (int32_t)(tick_count - tasks[i].wake_tick) >= 0) {
            tasks[i].state = TASK_READY;
        }
    }
    schedule();
}

uint32_t kernel_ticks(void)
{
    return tick_count;
}

/* ---- API -------------------------------------------------------------- */

void kernel_task_create(void (*entry)(void))
{
    if (task_count >= KERNEL_MAX_TASKS) {
        for (;;) {                     /* no room: a setup mistake */
        }
    }
    tasks[task_count].sp = port_stack_init(stacks[task_count], STACK_WORDS, entry);
    tasks[task_count].state = TASK_READY;
    task_count++;
}

/* Block the caller, then wait for the swap. The state and the wake time change
   together inside the critical section. schedule() skips this task because it
   is BLOCKED, and the swap it requests stays pending until the section ends:
   BASEPRI masks PendSV too. The wait loop is there because that swap might
   not happen before the very next instruction; the task must not run on past
   its own delay. It leaves the loop only after being woken (READY) and run. */
void kernel_delay(uint32_t ms)
{
    uint32_t m = port_enter_critical();

    current_task->wake_tick = tick_count + ms;
    current_task->state = TASK_BLOCKED;
    schedule();
    port_exit_critical(m);

    while (current_task->state == TASK_BLOCKED) {
    }
}

uint32_t kernel_enter_critical(void)
{
    return port_enter_critical();
}

void kernel_exit_critical(uint32_t saved)
{
    port_exit_critical(saved);
}

/* ---- Idle and start --------------------------------------------------- */

/* Runs when nothing else can. WFI sleeps the core until an interrupt (the
   next tick at the latest), so a waiting system does not burn the CPU. */
static void idle_entry(void)
{
    for (;;) {
        idle_count = idle_count + 1u;
        __WFI();
    }
}

void kernel_start(void)
{
    idle_task.sp = port_stack_init(idle_stack, STACK_WORDS, idle_entry);
    idle_task.state = TASK_READY;

    last_run = 0u;
    current_task = &tasks[0];
    next_task = &tasks[0];
    port_start(tasks[0].sp);
}
