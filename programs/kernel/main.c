#include "stm32f4xx.h"
#include "kernel.h"

/*
 * Step 5: two tasks that sleep with kernel_delay().
 *
 * Contract: task A toggles the LED on PA5 every 500 ms, so it blinks at 1 Hz.
 * Task B counts a run every 100 ms. Both spend nearly all their time asleep,
 * so the kernel's idle task has the CPU almost all the time.
 *
 * Read with the debugger (all four are plain variables):
 *   a_toggles  about  ticks / 500
 *   b_runs     about  ticks / 100
 * ticks and idle_count are inside kernel.c.
 */

static volatile uint32_t a_toggles;
static volatile uint32_t b_runs;

static void led_init(void)
{
    RCC->AHB1ENR |= RCC_AHB1ENR_GPIOAEN;
    GPIOA->MODER &= ~GPIO_MODER_MODER5;
    GPIOA->MODER |= GPIO_MODER_MODER5_0;
    GPIOA->OTYPER &= ~GPIO_OTYPER_OT5;
    GPIOA->OSPEEDR &= ~GPIO_OSPEEDR_OSPEED5;
    GPIOA->PUPDR &= ~GPIO_PUPDR_PUPD5;
}

static void entry_a(void)
{
    for (;;) {
        GPIOA->ODR ^= GPIO_ODR_OD5;
        a_toggles = a_toggles + 1u;
        kernel_delay(500u);
    }
}

static void entry_b(void)
{
    for (;;) {
        b_runs = b_runs + 1u;
        kernel_delay(100u);
    }
}

int main(void)
{
    led_init();
    kernel_task_create(entry_a);
    kernel_task_create(entry_b);
    kernel_start();                     /* does not return */
}
