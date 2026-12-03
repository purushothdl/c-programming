#include "stm32f4xx.h"
#include "kernel.h"

/*
 * Two-task kernel: SysTick forces a swap between task A and task B.
 *
 * Contract: two tasks run in Thread mode, each on its own stack through PSP.
 * main() and SVC_Handler run on MSP. Tasks never give up the CPU themselves.
 * SysTick fires every 1 ms; every SLICE_TICKS ticks its handler picks the other
 * task and sets the PendSV pending bit. PendSV does the actual swap. SysTick
 * and PendSV both run at the lowest interrupt priority, so neither can
 * interrupt the other and the swap is never cut in half.
 *
 * Shared state: current_task and next_task are written by SysTick_Handler and
 * PendSV_Handler only. Same priority, so they never run at the same time.
 * Tasks do not touch them.
 *
 * What a task's stack holds while the task is NOT running:
 *
 *      stack[]  (grows down, high addresses at the bottom)
 *      +----------------------+  <- stack[0]  (lowest address)
 *      |  unused              |
 *      +----------------------+  <- task.sp   (PendSV loads PSP from here)
 *      |  R4  ...  R11        |  8 words pushed by PendSV (software)
 *      +----------------------+
 *      |  R0-R3, R12, LR,     |  8 words pushed by the core (hardware)
 *      |  PC, xPSR            |
 *      +----------------------+  <- stack[STACK_WORDS], the top
 *
 * A brand-new task gets the same picture by hand, so the first swap into it
 * looks exactly like resuming a task that was swapped out before.
 *
 * Clock: reset default HSI 16 MHz (clock_init() is not called), so
 * SysTick_Config(16000) gives a 1 ms tick.
 */

/* ---- Cortex-M4 facts (PM0214) ---------------------------------------- */

#define FRAME_WORDS  8u                /* pushed by the core: 2.3.7 */
#define SW_REG_WORDS 8u                /* R4-R11, pushed by PendSV */

/* Hardware frame word order, lowest address first. */
enum { F_R0, F_R1, F_R2, F_R3, F_R12, F_LR, F_PC, F_XPSR };

/* xPSR bit 24 is the Thumb bit. A frame with it clear faults on return
   (PM0214 p.23). */
#define XPSR_THUMB   0x01000000u

/* EXC_RETURN 0xFFFFFFFD: return to Thread mode, pop the frame from PSP, keep
   running on PSP (PM0214 Table 18). Kept as text so the asm below can use it. */
#define EXC_RETURN_THREAD_PSP_STR "0xFFFFFFFD"

/* PendSV must be the lowest priority. The F446 implements 4 priority bits
   (__NVIC_PRIO_BITS), so 15 is the lowest. SHPR3.PRI_14, PM0214 p.234.
   SysTick_Config() puts SysTick at the same lowest priority. */
#define PENDSV_PRIORITY ((1u << __NVIC_PRIO_BITS) - 1u)

/* SysTick: 16 MHz / 16000 = 1 kHz. SysTick_Config() writes STK_LOAD = N-1,
   selects the processor clock and enables the counter and its interrupt
   (PM0214 4.5.1, 4.5.2). */
#define SYSTICK_RELOAD_CYCLES 16000u
#define SLICE_TICKS           500u     /* 500 ms per task turn */

/* ---- Task bookkeeping ------------------------------------------------- */

#define STACK_WORDS  128u              /* 512 bytes per task stack */

/* One record per task. sp must stay the FIRST member: the PendSV assembly
   reads and writes it at offset 0 of the task pointer. */
typedef struct {
    uint32_t *sp;                      /* saved PSP, valid while NOT running */
} task_t;

/* 8-byte aligned: the core keeps the stack 8-byte aligned on exception entry
   (CCR.STKALIGN). */
static uint32_t stacks[TASK_COUNT][STACK_WORDS] __attribute__((aligned(8)));
static task_t   tasks[TASK_COUNT];

/* Not static: the PendSV assembly refers to them by name. volatile: they
   change inside an exception handler. */
task_t *volatile current_task;         /* the task that is running now */
task_t *volatile next_task;            /* the task PendSV will switch to */

/* ---- Setup ------------------------------------------------------------ */

/* Build the stack of a task that has never run: the hardware frame at the
   top, and below it the R4-R11 block PendSV will pop on the first swap in.
   Registers hold recognisable values so the debugger shows the pops worked. */
void kernel_task_create(unsigned id, void (*entry)(void))
{
    uint32_t *stack = stacks[id];
    uint32_t *sp = &stack[STACK_WORDS] - FRAME_WORDS - SW_REG_WORDS;
    uint32_t *frame = sp + SW_REG_WORDS;

    for (uint32_t i = 0; i < SW_REG_WORDS; i++) {
        sp[i] = 0xC4u + i;                 /* R4..R11 */
    }

    frame[F_R0]   = 0xA0u;
    frame[F_R1]   = 0xA1u;
    frame[F_R2]   = 0xA2u;
    frame[F_R3]   = 0xA3u;
    frame[F_R12]  = 0xACu;
    frame[F_LR]   = 0u;                    /* tasks never return */
    frame[F_PC]   = (uint32_t)entry;
    frame[F_XPSR] = XPSR_THUMB;

    tasks[id].sp = sp;
}

/* Hand the CPU to the first task. The first task is started by SVC, not by
   PendSV, so its R4-R11 block is skipped: PSP points at the hardware frame. */
void kernel_start(unsigned first)
{
    NVIC_SetPriority(PendSV_IRQn, PENDSV_PRIORITY);
    current_task = &tasks[first];
    next_task = &tasks[first];
    __set_PSP((uint32_t)(tasks[first].sp + SW_REG_WORDS));
    SysTick_Config(SYSTICK_RELOAD_CYCLES);   /* first tick is SLICE_TICKS away */
    __asm volatile ("svc 0");
}

/* ---- Critical section ------------------------------------------------- */

/* BASEPRI blocks every exception whose priority value is >= BASEPRI (PM0214
   p.25). Only bits 7:4 are implemented, so level 15 is written as 0xF0. That
   level is SysTick's and PendSV's, the only things that can swap tasks, so
   they wait while a more urgent interrupt can still run. */
#define SWAP_MASK (PENDSV_PRIORITY << (8u - __NVIC_PRIO_BITS))

/* Returns the previous BASEPRI so that exit can restore it, not clear it. The
   "memory" clobber inside __set_BASEPRI keeps the compiler from moving the
   protected accesses out of the section. The ISB makes sure the new mask is
   in force before the next instruction; I did not look up whether the core
   needs it, it is the conservative convention in other kernels. */
uint32_t kernel_enter_critical(void)
{
    uint32_t saved = __get_BASEPRI();

    __set_BASEPRI(SWAP_MASK);
    __ISB();
    return saved;
}

void kernel_exit_critical(uint32_t saved)
{
    __set_BASEPRI(saved);
}

/* ---- Exception handlers ----------------------------------------------- */

/* SVC_Handler: nothing is saved or switched. It only chooses how to leave the
   exception: with LR = 0xFFFFFFFD the core pops the frame from PSP. The 8 words
   the SVC itself pushed on MSP are abandoned, harmless as main() never runs
   again. Naked: no compiler prologue touching LR or the stack. */
__attribute__((naked)) void SVC_Handler(void)
{
    __asm volatile (
        "ldr lr, =" EXC_RETURN_THREAD_PSP_STR "\n"
        "bx  lr \n");
}

/* The scheduler for now: count ticks, and when the slice is over choose the
   other task and ask for a swap. PENDSVSET only requests it (PM0214 p.226);
   PendSV runs as soon as this handler returns, since it has the same priority. */
void SysTick_Handler(void)
{
    static uint32_t ticks;

    if (++ticks >= SLICE_TICKS) {
        ticks = 0u;
        next_task = (current_task == &tasks[TASK_A]) ? &tasks[TASK_B]
                                                     : &tasks[TASK_A];
        SCB->ICSR = SCB_ICSR_PENDSVSET_Msk;
    }
}

/* PendSV_Handler: the context switch. Naked and pure assembly: it uses only
   R0-R3 (which the core already saved) and never calls C, so LR keeps the
   EXC_RETURN value the core put there on entry (0xFFFFFFFD, a task in Thread
   mode on PSP).
     save:    push R4-R11 on the old task's stack, then store the LOWERED
              pointer in old->sp (after the push, or the block would be lost)
     switch:  current_task = next_task
     restore: load PSP from new->sp, pop R4-R11 from it
   then bx lr: the core pops the new task's hardware frame and it resumes. */
__attribute__((naked)) void PendSV_Handler(void)
{
    __asm volatile (
        "mrs    r0, psp             \n"
        "stmdb  r0!, {r4-r11}       \n"
        "ldr    r1, =current_task   \n"
        "ldr    r2, [r1]            \n"
        "str    r0, [r2]            \n"   /* current_task->sp = r0 */
        "ldr    r3, =next_task      \n"
        "ldr    r2, [r3]            \n"
        "str    r2, [r1]            \n"   /* current_task = next_task */
        "ldr    r0, [r2]            \n"   /* r0 = new task's saved sp */
        "ldmia  r0!, {r4-r11}       \n"
        "msr    psp, r0             \n"
        "bx     lr                  \n");
}
