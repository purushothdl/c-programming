#include "stm32f4xx.h"
#include "clock.h"
#include "cli.h"
#include "delay.h"
#include "dma.h"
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
 *   listen <word>    send a word, show which interrupts fired, then read and
 *                    print the new bytes
 *
 * Receive path, with no code in it:
 *
 *   RX pin --> USART1 --request--> DMA2 stream 2, channel 4 --> g_rx_buf
 *                                  (RM0390 table 29, p.204)     (circular)
 *
 * DMA is the only writer of g_rx_buf. NDTR counts the slots left before it
 * wraps, so the next slot it will write is RX_LEN - NDTR.
 *
 * Two counters of bytes since the start, each with one writer:
 *   g_write   the interrupts. Bytes DMA has stored, as far as they know.
 *   g_read    main(). Bytes it has printed.
 * A counter's slot is counter % RX_LEN.
 *
 * Three events say WHEN to look: DMA half transfer, DMA transfer complete and
 * the USART idle line. All three do the same thing; NDTR says WHERE DMA is.
 * RULE: g_write must be updated before DMA moves a whole lap (RX_LEN bytes), or
 * the lap is invisible. Half and full give two looks per lap.
 *
 * Sending is still polled.
 */

/* ---------- constants ---------- */

#define LINK_BAUD           115200u
#define LINK_AF             7u
#define RX_LEN              16u         /* small on purpose: it wraps while you watch */
#define SETTLE_US           200u        /* two frames or so: time for the idle line to be seen */
#define RX_IRQ_PRIORITY     1u          /* the same for both: neither interrupts the other */
#define LOG_LEN             8u          /* events kept for printing */

/* channel 4, peripheral to memory, bytes on both sides, memory up, circular */
#define RX_STREAM_CONFIG    ((4u << DMA_SxCR_CHSEL_Pos) | DMA_SxCR_MINC | DMA_SxCR_CIRC | \
                             DMA_SxCR_HTIE | DMA_SxCR_TCIE)
#define RX_STREAM_FLAGS     (DMA_LIFCR_CTCIF2 | DMA_LIFCR_CHTIF2 | DMA_LIFCR_CTEIF2 | \
                             DMA_LIFCR_CDMEIF2 | DMA_LIFCR_CFEIF2)

/* ---------- shared with the interrupts ---------- */

typedef struct {
    const char *source;
    uint32_t added;                         /* new bytes found by this look */
    uint32_t write;                         /* g_write afterwards */
} rx_event_t;

static volatile uint8_t g_rx_buf[RX_LEN];   /* written by DMA only */
static volatile uint32_t g_write;           /* written by the two handlers only */
static volatile rx_event_t g_log[LOG_LEN];  /* written by the two handlers */
static volatile uint32_t g_events;          /* reset by main() while the line is quiet */
static uint32_t g_read;                     /* main() only */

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

/* Throws away anything left in the receiver: reading SR then DR clears RXNE and
   the error flags (RM0390 25.6.1). */
static void link_flush_rx(void)
{
    (void)USART1->SR;
    (void)USART1->DR;
}

/* The stream is ready before the USART may ask it for anything (RM0390
   p.810). The flush comes first, so no old byte becomes the first one stored. */
static void rx_dma_start(void)
{
    RCC->AHB1ENR |= RCC_AHB1ENR_DMA2EN;
    (void)RCC->AHB1ENR;

    dma_stream_stop(DMA2_Stream2);
    DMA2->LIFCR = RX_STREAM_FLAGS;
    DMA2_Stream2->PAR = (uint32_t)&USART1->DR;
    DMA2_Stream2->M0AR = (uint32_t)g_rx_buf;
    DMA2_Stream2->NDTR = RX_LEN;
    DMA2_Stream2->FCR = 0u;                 /* direct mode */
    DMA2_Stream2->CR = RX_STREAM_CONFIG;
    link_flush_rx();
    DMA2_Stream2->CR = RX_STREAM_CONFIG | DMA_SxCR_EN;

    NVIC_SetPriority(DMA2_Stream2_IRQn, RX_IRQ_PRIORITY);
    NVIC_SetPriority(USART1_IRQn, RX_IRQ_PRIORITY);
    NVIC_EnableIRQ(DMA2_Stream2_IRQn);
    NVIC_EnableIRQ(USART1_IRQn);

    USART1->CR3 = USART_CR3_DMAR;           /* from now on, each byte is a DMA request */
    USART1->CR1 |= USART_CR1_IDLEIE;
}

/* ---------- the interrupts ---------- */

/* Catches g_write up with DMA. g_write % RX_LEN is where DMA was at the last
   look, so the difference to where it is now is the number of new bytes. The
   mask works because RX_LEN is a power of two. */
static void rx_update(const char *source)
{
    uint32_t slot = RX_LEN - DMA2_Stream2->NDTR;
    uint32_t added = (slot - g_write) & (RX_LEN - 1u);

    g_write += added;

    if (g_events < LOG_LEN) {
        g_log[g_events].source = source;
        g_log[g_events].added = added;
        g_log[g_events].write = g_write;
        g_events++;
    }
}

void DMA2_Stream2_IRQHandler(void)
{
    uint32_t flags = DMA2->LISR & (DMA_LISR_HTIF2 | DMA_LISR_TCIF2);

    DMA2->LIFCR = flags;                    /* clear bits sit where the flags do */

    if ((flags & DMA_LISR_HTIF2) != 0u) {
        rx_update("half");
    }
    if ((flags & DMA_LISR_TCIF2) != 0u) {
        rx_update("full");
    }
}

/* IDLE is cleared by reading SR then DR (RM0390 25.6.1). The line is quiet, so
   DMA has already taken the last byte and this read of DR takes nothing. */
void USART1_IRQHandler(void)
{
    if ((USART1->SR & USART_SR_IDLE) != 0u) {
        (void)USART1->DR;
        rx_update("idle");
    }
}

/* ---------- sending (polled) ---------- */

/* Returns the number of bytes sent, after the last one has left the pin. */
static uint32_t link_send(const char *text)
{
    uint32_t n = 0u;

    while (text[n] != '\0') {
        while ((USART1->SR & USART_SR_TXE) == 0u) {
        }
        USART1->DR = (uint8_t)text[n];
        n++;
    }
    while ((USART1->SR & USART_SR_TC) == 0u) {
    }
    return n;
}

/* ---------- commands ---------- */

/* The raw buffer, slot 0 first ('.' = never written), with a mark under the
   slot DMA will write next. */
static void print_rx_buffer(void)
{
    uint32_t ndtr = DMA2_Stream2->NDTR;
    uint32_t next = RX_LEN - ndtr;

    cli_print_num("NDTR ", ndtr);
    cli_print_num("   next write: slot ", next);
    uart_puts("\r\nbuffer |");
    for (uint32_t i = 0u; i < RX_LEN; i++) {
        uint8_t byte = g_rx_buf[i];
        uart_putc(byte == 0u ? '.' : (char)byte);
    }
    uart_puts("|\r\n        ");              /* as wide as "buffer |" */
    for (uint32_t i = 0u; i < next; i++) {
        uart_putc(' ');
    }
    uart_puts("^\r\n");
}

static void print_events(void)
{
    for (uint32_t i = 0u; i < g_events; i++) {
        uart_puts("  ");
        uart_puts(g_log[i].source);
        cli_print_num("   +", g_log[i].added);
        cli_print_num("   write ", g_log[i].write);
        uart_puts("\r\n");
    }
}

/* Prints every byte from g_read up to g_write. More than RX_LEN unread means
   DMA has written over some of them: skip to the present. */
static void read_new_bytes(void)
{
    uint32_t write = g_write;               /* one copy: it may move while we print */

    cli_print_num("read ", g_read);
    cli_print_num(" -> ", write);

    if (write - g_read > RX_LEN) {
        cli_print_num("   LOST: unread ", write - g_read);
        uart_puts(", more than the buffer holds\r\n");
        g_read = write;
        return;
    }

    uart_puts("   new |");
    while (g_read != write) {
        uart_putc((char)g_rx_buf[g_read % RX_LEN]);
        g_read++;
    }
    uart_puts("|\r\n");
}

static void cmd_listen(char *args[])
{
    g_events = 0u;
    uint32_t sent = link_send(args[0]);
    delay_us(SETTLE_US);

    cli_print_num("sent ", sent);
    uart_puts(" bytes\r\n");
    print_events();
    read_new_bytes();
    print_rx_buffer();
}

/* ---------- main ---------- */

static const cli_cmd_t g_commands[] = {
    { "listen", 1u, "listen <word>", cmd_listen },
};

int main(void)
{
    clock_init();
    uart_init();
    link_pins_init();
    link_init();
    rx_dma_start();

    cli_run(g_commands, sizeof g_commands / sizeof g_commands[0]);
}
