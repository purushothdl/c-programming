#include "stm32f4xx.h"

/*
 * Two-task kernel, step 2: PendSV swaps task A and task B when asked.
 *
 * Contract: two tasks run in Thread mode, each on its own stack through PSP.
 * main() and SVC_Handler run on MSP. Tasks give up the CPU by calling yield(),
 * which only sets the PendSV pending bit. PendSV, at the lowest interrupt
 * priority, does the actual swap once nothing more urgent is running. There is
 * no timer yet, so a task that never calls yield() keeps the CPU forever.
 *
 * Shared state: current_task and next_task are written by yield() (Thread
 * mode) and by PendSV. They cannot clash here: PendSV only runs after yield()
 * has finished writing, and tasks run one at a time.
 *
 * What a task's stack holds while the task is NOT running:
 *
 *      stack_x[]  (grows down, high addresses at the bottom)
 *      +----------------------+  <- stack_x[0]  (lowest address)
 *      |  unused              |
 *      +----------------------+  <- task.sp   (PendSV loads PSP from here)
 *      |  R4  ...  R11        |  8 words pushed by PendSV (software)
 *      +----------------------+
 *      |  R0-R3, R12, LR,     |  8 words pushed by the core (hardware)
 *      |  PC, xPSR            |
 *      +----------------------+  <- stack_x[STACK_WORDS], the top
 *
 * A brand-new task gets the same picture by hand, so the first swap into it
 * looks exactly like resuming a task that was swapped out before.
 *
 * Clock: reset default HSI 16 MHz (clock_init() is not called).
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
   (__NVIC_PRIO_BITS), so 15 is the lowest. SHPR3.PRI_14, PM0214 p.234. */
#define PENDSV_PRIORITY ((1u << __NVIC_PRIO_BITS) - 1u)

/* ---- Task bookkeeping ------------------------------------------------- */

#define STACK_WORDS  128u              /* 512 bytes per task stack */

/* One record per task. sp must stay the FIRST member: the PendSV assembly
   reads and writes it at offset 0 of the task pointer. */
typedef struct {
    uint32_t *sp;                      /* saved PSP, valid while NOT running */
} task_t;

/* 8-byte aligned: the core keeps the stack 8-byte aligned on exception entry
   (CCR.STKALIGN). */
static uint32_t stack_a[STACK_WORDS] __attribute__((aligned(8)));
static uint32_t stack_b[STACK_WORDS] __attribute__((aligned(8)));
static task_t   task_a;
static task_t   task_b;

/* Not static: the PendSV assembly refers to them by name. volatile: they
   change inside an exception handler. */
task_t *volatile current_task;         /* the task that is running now */
task_t *volatile next_task;            /* the task PendSV will switch to */

/* ---- Board bits ------------------------------------------------------- */

static void delay(volatile uint32_t count)
{
    while (count-- != 0u) {
        __asm volatile ("nop");
    }
}

static void led_init(void)
{
    RCC->AHB1ENR |= RCC_AHB1ENR_GPIOAEN;
    GPIOA->MODER &= ~GPIO_MODER_MODER5;
    GPIOA->MODER |= GPIO_MODER_MODER5_0;
    GPIOA->OTYPER &= ~GPIO_OTYPER_OT5;
    GPIOA->OSPEEDR &= ~GPIO_OSPEEDR_OSPEED5;
    GPIOA->PUPDR &= ~GPIO_PUPDR_PUPD5;
}

/* ---- The kernel ------------------------------------------------------- */

/* Ask for a swap to the other task. This only records the choice and sets the
   pending bit (PM0214 p.226, ICSR.PENDSVSET). The swap itself happens in
   PendSV_Handler. DSB+ISB make the pend take effect before yield() returns,
   so the caller does not run on past the point where it asked to stop. */
static void yield(void)
{
    next_task = (current_task == &task_a) ? &task_b : &task_a;
    SCB->ICSR = SCB_ICSR_PENDSVSET_Msk;
    __DSB();
    __ISB();
}

/* Build the stack of a task that has never run: the hardware frame at the
   top, and below it the R4-R11 block PendSV will pop on the first swap in.
   Registers hold recognisable values so the debugger shows the pops worked. */
static void task_create(task_t *t, uint32_t *stack, void (*entry)(void))
{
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

    t->sp = sp;
}

/* Hand the CPU to the first task. The first task is started by SVC, not by
   PendSV, so its R4-R11 block is skipped: PSP points at the hardware frame. */
static void kernel_start(task_t *first)
{
    NVIC_SetPriority(PendSV_IRQn, PENDSV_PRIORITY);
    current_task = first;
    next_task = first;
    __set_PSP((uint32_t)(first->sp + SW_REG_WORDS));
    __asm volatile ("svc 0");
}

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

/* ---- The tasks -------------------------------------------------------- */

/* A turns the LED on for a short while; B turns it off for a longer while. If
   both really run, the LED blinks with a short on-time and a long off-time. */
static void entry_a(void)
{
    for (;;) {
        GPIOA->BSRR = GPIO_BSRR_BS5;
        delay(400000u);
        yield();
    }
}

static void entry_b(void)
{
    for (;;) {
        GPIOA->BSRR = GPIO_BSRR_BR5;
        delay(1600000u);
        yield();
    }
}

int main(void)
{
    led_init();
    task_create(&task_a, stack_a, entry_a);
    task_create(&task_b, stack_b, entry_b);
    kernel_start(&task_a);

    for (;;) {                      /* not reached */
    }
}
