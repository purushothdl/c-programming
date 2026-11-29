#include "stm32f4xx.h"
#include "clock.h"
#include "cli.h"
#include "cycles.h"
#include "fmt.h"
#include "uart.h"

/*
 * Step 11: UART with DMA. USART1 talks to itself through a jumper, so USART2
 * stays free for the console.
 *
 *   USART1_TX  PA9   AF7  Arduino D8  (CN5 pin 1)  --jumper--+
 *   USART1_RX  PA10  AF7  Arduino D2  (CN9 pin 3)  <---------+
 *
 * Pins: datasheet table 11 (AF7), UM1724 table 19.
 *
 *   ping <byte>      send one byte, wait for it to come back (polled, no DMA)
 */

/* ---------- constants ---------- */

#define LINK_BAUD           115200u
#define LINK_AF             7u
#define PING_TIMEOUT_US     10000u      /* must fit in SysTick: under 93 ms */

/* ---------- setup ---------- */

static void link_pins_init(void)
{
    RCC->AHB1ENR |= RCC_AHB1ENR_GPIOAEN;
    (void)RCC->AHB1ENR;

    GPIOA->AFR[1] &= ~(GPIO_AFRH_AFSEL9 | GPIO_AFRH_AFSEL10);
    GPIOA->AFR[1] |= (LINK_AF << GPIO_AFRH_AFSEL9_Pos) |
                     (LINK_AF << GPIO_AFRH_AFSEL10_Pos);

    /* Pull-up on RX: a UART line rests high. Without it, a missing jumper leaves
       the pin floating and noise could look like data. */
    GPIOA->PUPDR &= ~(GPIO_PUPDR_PUPD9 | GPIO_PUPDR_PUPD10);
    GPIOA->PUPDR |= GPIO_PUPDR_PUPD10_0;

    GPIOA->MODER &= ~(GPIO_MODER_MODER9 | GPIO_MODER_MODER10);
    GPIOA->MODER |= GPIO_MODER_MODER9_1 | GPIO_MODER_MODER10_1;
}

/* 8 data bits, no parity, 1 stop bit. USART1 is on APB2. */
static void link_init(void)
{
    RCC->APB2ENR |= RCC_APB2ENR_USART1EN;
    (void)RCC->APB2ENR;

    USART1->CR1 = 0u;
    USART1->CR2 = 0u;
    USART1->CR3 = 0u;
    USART1->BRR = (clock_pclk2_hz() + LINK_BAUD / 2u) / LINK_BAUD;
    USART1->CR1 = USART_CR1_UE | USART_CR1_TE | USART_CR1_RE;
}

/* ---------- ping ---------- */

/* Throws away anything left in the receiver: reading SR then DR clears RXNE and
   the error flags (RM0390 25.6.1). */
static void link_flush_rx(void)
{
    (void)USART1->SR;
    (void)USART1->DR;
}

/* Sends one byte and waits for one to arrive. Returns 0 on timeout. */
static int link_ping(uint8_t out, uint8_t *in, uint32_t *cycles)
{
    uint32_t limit = PING_TIMEOUT_US * (clock_sysclk_hz() / 1000000u);

    link_flush_rx();
    cycles_start();
    uint32_t t0 = cycles_now();

    USART1->DR = out;
    while ((USART1->SR & USART_SR_RXNE) == 0u) {
        if (cycles_since(t0) > limit) {
            return 0;
        }
    }
    *cycles = cycles_since(t0);
    *in = (uint8_t)USART1->DR;
    return 1;
}

static void cmd_ping(char *args[])
{
    uint32_t value;
    uint8_t got;
    uint32_t cycles;

    if (!parse_u32(args[0], &value) || value > 0xFFu) {
        uart_puts("usage: ping <byte 0-255>\r\n");
        return;
    }

    uart_puts("sent ");
    print_hex8(uart_putc, (uint8_t)value);
    if (!link_ping((uint8_t)value, &got, &cycles)) {
        uart_puts("   no reply (check the jumper D8 -> D2)\r\n");
        return;
    }
    uart_puts("   got ");
    print_hex8(uart_putc, got);
    cli_print_num("   after ", cycles / (clock_sysclk_hz() / 1000000u));
    uart_puts(got == (uint8_t)value ? " us   match\r\n" : " us   MISMATCH\r\n");
}

/* ---------- main ---------- */

static const cli_cmd_t g_commands[] = {
    { "ping", 1u, "ping <byte>", cmd_ping },
};

int main(void)
{
    clock_init();
    uart_init();
    link_pins_init();
    link_init();

    cli_run(g_commands, sizeof g_commands / sizeof g_commands[0]);
}
