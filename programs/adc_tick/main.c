#include "stm32f4xx.h"
#include "clock.h"
#include "cli.h"
#include "delay.h"
#include "dma.h"
#include "fmt.h"
#include "uart.h"

/*
 * Step 10d: a steady tick. A timer starts every joystick reading, and a DMA
 * interrupt tells the code when a batch of readings is ready.
 * Wiring as in adc_dma/: VRx -> A0 (PA0), VRy -> A1 (PA1), +5V pin -> 3V3.
 *
 *   read             the latest tick: number, X, Y
 *   watch            one line every 200 ms until a key is pressed
 *   stats            1 s of measurements: tick period, interrupt cost, CPU share
 *   rate <hz>        scans per second, 100-20000 (default 1000)
 *   frames <us>      200 ticks, each followed by <us> of pretend work: the game
 *                    loop. Counts the ticks the main loop missed
 *   block <us>       disables interrupts once for <us>, then shows the damage
 *   regs             TIM3, ADC1, DMA2 stream 0 and NVIC registers
 *
 * The chain, with no code in it except the last step:
 *
 *   TIM3 update --TRGO--> ADC1 scans X then Y --> DMA2 stream 0 --> g_ring
 *                                                     |
 *                                 half full / full ---+--> interrupt
 *
 * TIM3 sets WHEN a scan starts (EXTSEL = 1000 = TIM3 TRGO, rising edge, RM0390
 * table 87, p.362). The ADC does one scan per trigger (CONT = 0) and waits. The
 * ring holds two halves of HALF_SCANS scans. The interrupt comes when a half is
 * full, so a "tick" is HALF_SCANS timer periods: 10 ms at 1000 Hz.
 *
 * Producer and consumer:
 *   - The interrupt averages the half that just completed and publishes it in
 *     g_latest. It is the only writer of g_latest.
 *   - main() takes a copy with interrupts off (latest()). INVARIANT: the tick
 *     number, X and Y in a copy always come from the same half.
 *   - DMA owns the other half. The interrupt must finish reading its half within
 *     one tick, before DMA comes round to it again.
 *   - g_latest holds only the newest tick. A main loop slower than the tick
 *     misses ticks; it sees that from the gap in the tick numbers.
 *   - The tick number counts interrupts handled, not time. If interrupts stay
 *     off for two ticks or more, one handler run covers them all: ticks are
 *     lost and leave NO gap in the numbers. The `late` counter says that it
 *     happened (at least one lost), not how many.
 *
 * TIM2 is a stopwatch (90 MHz, 32 bits, wraps after 47 s). The DWT cycle counter
 * and SysTick are not used for this: TIM2 keeps counting while the CPU sleeps in
 * WFI (TIM2LPEN is set after reset, RM0390 5.3.2).
 */

/* ---------- constants ---------- */

#define CHANNELS        2u                  /* X then Y */
#define HALF_SCANS      10u                 /* scans per tick */
#define HALF_LEN        (HALF_SCANS * CHANNELS)
#define RING_LEN        (2u * HALF_LEN)

#define RATE_DEFAULT    1000u               /* scans per second */
#define RATE_MIN        100u
#define RATE_MAX        20000u              /* a scan takes 6 us, so 50 us apart is easy */
#define TIM3_TICK_HZ    1000000u            /* TIM3 counts microseconds */

#define ADC_PRESCALE    ADC_CCR_ADCPRE_0    /* PCLK2 / 4 = 22.5 MHz */
#define SMP_56_CYCLES   3u                  /* SMPx code 011 */
#define TSTAB_US        10u
#define EXTSEL_TIM3     8u                  /* 1000: TIM3 TRGO (table 87) */

#define WATCH_PER_SEC   5u
#define FRAMES          200u
#define WORK_MAX_US     100000u
#define BLOCK_MAX_US    100000u
#define SETTLE_TICKS    5u                  /* clean ticks before and after `block` */

/* periph to memory, channel 0, half-words, memory up, circular, interrupts on
   half, full and the two errors */
#define STREAM_CONFIG   (DMA_SxCR_PSIZE_0 | DMA_SxCR_MSIZE_0 | DMA_SxCR_MINC | DMA_SxCR_CIRC | \
                         DMA_SxCR_HTIE | DMA_SxCR_TCIE | DMA_SxCR_TEIE | DMA_SxCR_DMEIE)
#define STREAM_FLAGS    (DMA_LIFCR_CTCIF0 | DMA_LIFCR_CHTIF0 | DMA_LIFCR_CTEIF0 | \
                         DMA_LIFCR_CDMEIF0 | DMA_LIFCR_CFEIF0)

/* ---------- shared with the interrupt ---------- */

typedef struct {
    uint32_t tick;                          /* counts completed halves */
    uint16_t x;
    uint16_t y;
} sample_t;

/* What the interrupt measures about itself, in TIM2 counts (90 per us). */
typedef struct {
    uint32_t periods;                       /* intervals between interrupts */
    uint32_t period_min;
    uint32_t period_max;
    uint32_t period_sum;
    uint32_t cost_sum;                      /* time inside the handler */
    uint32_t cost_max;
    uint32_t half;                          /* HTIF0 and TCIF0 seen */
    uint32_t full;
    uint32_t late;                          /* both were pending: at least one tick lost */
    uint32_t errors;                        /* TEIF0 or DMEIF0 */
    uint32_t last_entry;
    uint32_t started;                       /* last_entry is valid */
} isr_stats_t;

static volatile uint16_t g_ring[RING_LEN];  /* written by DMA, read by the interrupt */
static volatile sample_t g_latest;          /* written by the interrupt only */
static volatile isr_stats_t g_isr;          /* written by the interrupt; reset with it masked */
static uint32_t g_rate = RATE_DEFAULT;

/* ---------- stopwatch ---------- */

static void stopwatch_init(void)
{
    TIM2->PSC = 0u;
    TIM2->ARR = 0xFFFFFFFFu;
    TIM2->EGR = TIM_EGR_UG;                 /* load PSC now */
    TIM2->CR1 = TIM_CR1_CEN;
}

static inline uint32_t stopwatch(void)
{
    return TIM2->CNT;
}

static uint32_t counts_per_us(void)
{
    return clock_tim_apb1_hz() / 1000000u;  /* 90 */
}

/* Busy for us microseconds: stands for the work of a game frame. Wrap-safe,
   because the difference is unsigned. */
static void spin_us(uint32_t us)
{
    uint32_t counts = us * counts_per_us();
    uint32_t t0 = stopwatch();

    while (stopwatch() - t0 < counts) {
    }
}

/* ---------- the interrupt ---------- */

/* The half DMA is NOT writing now, which is the newest complete one. NDTR counts
   down from RING_LEN: above HALF_LEN, DMA is in the first half. The HT and TC
   flags cannot tell this when both are set, because they do not keep the order. */
static const volatile uint16_t *newest_half(void)
{
    return DMA2_Stream0->NDTR > HALF_LEN ? &g_ring[HALF_LEN] : &g_ring[0];
}

void DMA2_Stream0_IRQHandler(void)
{
    uint32_t entry = stopwatch();
    uint32_t flags = DMA2->LISR & (DMA_LISR_HTIF0 | DMA_LISR_TCIF0 |
                                   DMA_LISR_TEIF0 | DMA_LISR_DMEIF0);

    DMA2->LIFCR = flags;                    /* clear bits sit where the flags do. Clear first:
                                               a late clear re-enters the handler */

    if ((flags & (DMA_LISR_TEIF0 | DMA_LISR_DMEIF0)) != 0u) {
        g_isr.errors++;
    }

    uint32_t done = flags & (DMA_LISR_HTIF0 | DMA_LISR_TCIF0);
    if (done == 0u) {
        return;
    }
    if (done == (DMA_LISR_HTIF0 | DMA_LISR_TCIF0)) {
        g_isr.late++;                       /* this run covers two ticks or more */
    }
    g_isr.half += (flags & DMA_LISR_HTIF0) != 0u;
    g_isr.full += (flags & DMA_LISR_TCIF0) != 0u;

    const volatile uint16_t *half = newest_half();
    uint32_t sum_x = 0u;
    uint32_t sum_y = 0u;
    for (uint32_t i = 0u; i < HALF_LEN; i += CHANNELS) {
        sum_x += half[i];
        sum_y += half[i + 1u];
    }
    g_latest.x = (uint16_t)(sum_x / HALF_SCANS);
    g_latest.y = (uint16_t)(sum_y / HALF_SCANS);
    g_latest.tick++;

    if (g_isr.started) {
        uint32_t period = entry - g_isr.last_entry;
        g_isr.periods++;
        g_isr.period_sum += period;
        if (period < g_isr.period_min) {
            g_isr.period_min = period;
        }
        if (period > g_isr.period_max) {
            g_isr.period_max = period;
        }
    }
    g_isr.last_entry = entry;
    g_isr.started = 1u;

    uint32_t cost = stopwatch() - entry;    /* without exception entry and exit */
    g_isr.cost_sum += cost;
    if (cost > g_isr.cost_max) {
        g_isr.cost_max = cost;
    }
}

/* ---------- taking data from the interrupt ---------- */

/* A copy of the newest tick. Interrupts are off while copying, so the three
   fields cannot change half way. */
static sample_t latest(void)
{
    sample_t s;

    __disable_irq();
    s.tick = g_latest.tick;
    s.x = g_latest.x;
    s.y = g_latest.y;
    __enable_irq();
    return s;
}

/* Sleeps until a tick newer than `seen` exists. Returns 0 if a key arrives
   first; if the ticks have stopped, that is the only way out. The check and the
   WFI happen with interrupts off, so no wake-up can slip between them. */
static int wait_tick(uint32_t seen, sample_t *out)
{
    for (;;) {
        __disable_irq();
        if (g_latest.tick != seen) {
            __enable_irq();
            *out = latest();
            return 1;
        }
        if (!uart_rx_empty()) {
            __enable_irq();
            return 0;
        }
        __WFI();                            /* wakes on a pending interrupt... */
        __enable_irq();                     /* ...which runs here */
    }
}

/* Waits for n ticks. Returns 0 if a key cut it short. */
static int wait_ticks(uint32_t n)
{
    sample_t s = latest();

    for (uint32_t i = 0u; i < n; i++) {
        if (!wait_tick(s.tick, &s)) {
            (void)uart_rx_pop();
            uart_puts("stopped by a key (no ticks? see `regs`)\r\n");
            return 0;
        }
    }
    return 1;
}

/* Word by word: assigning the whole struct would make the compiler call memset
   or memcpy, and there is no C library here. */
#define STATS_WORDS     (sizeof(isr_stats_t) / sizeof(uint32_t))

static void stats_reset(void)
{
    volatile uint32_t *word = (volatile uint32_t *)&g_isr;

    __disable_irq();
    for (uint32_t i = 0u; i < STATS_WORDS; i++) {
        word[i] = 0u;
    }
    g_isr.period_min = 0xFFFFFFFFu;
    __enable_irq();
}

static void stats_copy(isr_stats_t *out)
{
    const volatile uint32_t *from = (const volatile uint32_t *)&g_isr;
    uint32_t *to = (uint32_t *)out;

    __disable_irq();
    for (uint32_t i = 0u; i < STATS_WORDS; i++) {
        to[i] = from[i];
    }
    __enable_irq();
}

/* ---------- setup ---------- */

static void clocks_init(void)
{
    RCC->AHB1ENR |= RCC_AHB1ENR_GPIOAEN | RCC_AHB1ENR_DMA2EN;
    RCC->APB1ENR |= RCC_APB1ENR_TIM2EN | RCC_APB1ENR_TIM3EN;
    RCC->APB2ENR |= RCC_APB2ENR_ADC1EN;
    (void)RCC->APB2ENR;                     /* let the enables settle before the first access */
}

static void pins_init(void)
{
    GPIOA->MODER |= GPIO_MODER_MODER0 | GPIO_MODER_MODER1;      /* analog */
    GPIOA->PUPDR &= ~(GPIO_PUPDR_PUPD0 | GPIO_PUPDR_PUPD1);
}

static void chain_stop(void)
{
    TIM3->CR1 = 0u;                         /* no more triggers */
    NVIC_DisableIRQ(DMA2_Stream0_IRQn);
    ADC1->CR2 = 0u;
    dma_stream_stop(DMA2_Stream0);
    DMA2->LIFCR = STREAM_FLAGS;
    ADC1->SR = 0u;
    NVIC_ClearPendingIRQ(DMA2_Stream0_IRQn);
}

static void dma_start(void)
{
    DMA2_Stream0->PAR = (uint32_t)&ADC1->DR;
    DMA2_Stream0->M0AR = (uint32_t)g_ring;
    DMA2_Stream0->NDTR = RING_LEN;
    DMA2_Stream0->FCR = 0u;                 /* direct mode */
    DMA2_Stream0->CR = STREAM_CONFIG;
    DMA2_Stream0->CR = STREAM_CONFIG | DMA_SxCR_EN;
}

/* Armed, but converting nothing until TIM3 sends a trigger. */
static void adc_start(void)
{
    ADC123_COMMON->CCR = ADC_PRESCALE;
    ADC1->SMPR2 = (SMP_56_CYCLES << ADC_SMPR2_SMP0_Pos) | (SMP_56_CYCLES << ADC_SMPR2_SMP1_Pos);
    ADC1->SQR1 = (CHANNELS - 1u) << ADC_SQR1_L_Pos;
    ADC1->SQR3 = 1u << ADC_SQR3_SQ2_Pos;    /* channel 0, then channel 1 */
    ADC1->CR1 = ADC_CR1_SCAN;

    /* no CONT: one trigger, one scan. EXTEN = 01: rising edge. */
    ADC1->CR2 = ADC_CR2_ADON | ADC_CR2_DMA | ADC_CR2_DDS |
                (EXTSEL_TIM3 << ADC_CR2_EXTSEL_Pos) | ADC_CR2_EXTEN_0;
    delay_us(TSTAB_US);
}

/* TIM3 up to, but not including, the start. UG loads PSC; it comes before the
   ADC is armed, so it cannot start a scan. */
static void trigger_prepare(uint32_t hz)
{
    TIM3->CR2 = 0u;
    TIM3->PSC = clock_tim_apb1_hz() / TIM3_TICK_HZ - 1u;
    TIM3->ARR = TIM3_TICK_HZ / hz - 1u;
    TIM3->EGR = TIM_EGR_UG;
    TIM3->CR2 = TIM_CR2_MMS_1;              /* MMS = 010: each update is TRGO (p.550) */
}

/* Consumers first, the producer last. */
static void chain_start(void)
{
    chain_stop();
    stats_reset();
    trigger_prepare(g_rate);
    dma_start();                            /* 1: ready to take results */
    NVIC_EnableIRQ(DMA2_Stream0_IRQn);      /* 2: ready to take halves */
    adc_start();                            /* 3: waits for a trigger */
    TIM3->CR1 = TIM_CR1_CEN;                /* 4: the beat starts */
}

/* ---------- printing ---------- */

/* TIM2 counts as microseconds with one decimal. */
static void print_us(const char *label, uint32_t counts)
{
    uint32_t tenths = counts * 10u / counts_per_us();

    cli_print_num(label, tenths / 10u);
    uart_putc('.');
    uart_putc((char)('0' + tenths % 10u));
    uart_puts(" us");
}

static void print_sample(const sample_t *s)
{
    cli_print_num("tick ", s->tick);
    cli_print_num("   X ", s->x);
    cli_print_num("   Y ", s->y);
    uart_puts("\r\n");
}

static uint32_t ticks_per_second(void)
{
    return g_rate / HALF_SCANS;
}

static uint32_t tick_period_us(void)
{
    return HALF_SCANS * (TIM3->ARR + 1u);   /* TIM3 counts microseconds */
}

/* ---------- commands ---------- */

static void cmd_read(char *args[])
{
    (void)args;
    sample_t s = latest();
    print_sample(&s);
}

static void cmd_watch(char *args[])
{
    (void)args;
    uint32_t every = ticks_per_second() / WATCH_PER_SEC;
    sample_t s = latest();
    uint32_t printed = s.tick;

    every = every == 0u ? 1u : every;
    uart_puts("any key stops\r\n");
    while (wait_tick(s.tick, &s)) {
        if (s.tick - printed >= every) {
            printed = s.tick;
            print_sample(&s);
        }
    }
    (void)uart_rx_pop();
}

static void print_stats(const isr_stats_t *st)
{
    cli_print_num("  interrupts      half ", st->half);
    cli_print_num("   full ", st->full);
    cli_print_num("   late ", st->late);
    cli_print_num("   errors ", st->errors);
    uart_puts((ADC1->SR & ADC_SR_OVR) != 0u ? "   ADC OVR set\r\n" : "   ADC OVR clear\r\n");
    if (st->periods == 0u) {
        uart_puts("  no periods measured\r\n");
        return;
    }
    cli_print_num("  tick period     expected ", tick_period_us());
    print_us(" us\r\n                  min ", st->period_min);
    print_us("   avg ", st->period_sum / st->periods);
    print_us("   max ", st->period_max);
    print_us("\r\n  in the handler  max ", st->cost_max);

    /* share of the CPU in hundredths of a percent; divided in this order to
       stay inside 32 bits */
    uint32_t share = st->cost_sum / (st->period_sum / 10000u);
    cli_print_num("   CPU share ", share / 100u);
    uart_putc('.');
    uart_putc((char)('0' + (share / 10u) % 10u));
    uart_putc((char)('0' + share % 10u));
    uart_puts(" %\r\n");
}

static void cmd_stats(char *args[])
{
    (void)args;
    stats_reset();
    if (!wait_ticks(ticks_per_second() + 1u)) {     /* +1: n+1 interrupts make n periods */
        return;
    }
    isr_stats_t st;
    stats_copy(&st);
    print_stats(&st);
}

static void cmd_rate(char *args[])
{
    uint32_t hz;

    if (!parse_u32(args[0], &hz) || hz < RATE_MIN || hz > RATE_MAX) {
        uart_puts("usage: rate <100-20000>  (scans per second)\r\n");
        return;
    }
    g_rate = hz;
    chain_start();
    cli_print_num("scans per second ", TIM3_TICK_HZ / (TIM3->ARR + 1u));
    cli_print_num(", one tick every ", tick_period_us());
    uart_puts(" us\r\n");
}

/* The shape of a game loop: sleep until the tick, then do one frame of work. If
   the work takes longer than a tick, ticks pass unseen. */
static void cmd_frames(char *args[])
{
    uint32_t work_us;

    if (!parse_u32(args[0], &work_us) || work_us > WORK_MAX_US) {
        uart_puts("usage: frames <work_us 0-100000>\r\n");
        return;
    }

    sample_t s = latest();
    if (!wait_tick(s.tick, &s)) {                   /* start right on a tick */
        (void)uart_rx_pop();
        return;
    }
    uint32_t first = s.tick;
    uint32_t seen = s.tick;
    uint32_t handled = 0u;
    uint32_t missed = 0u;

    while (seen - first < FRAMES) {
        if (!wait_tick(seen, &s)) {
            (void)uart_rx_pop();
            uart_puts("stopped by a key\r\n");
            return;
        }
        missed += s.tick - seen - 1u;
        seen = s.tick;
        handled++;
        spin_us(work_us);
    }

    cli_print_num("tick ", tick_period_us());
    cli_print_num(" us, work ", work_us);
    cli_print_num(" us per frame\r\n  ticks ", seen - first);
    cli_print_num("   frames run ", handled);
    cli_print_num("   ticks missed ", missed);
    uart_puts("\r\n");
}

/* A long critical section, once. DMA keeps writing the ring all the while;
   only the interrupt has to wait. */
static void cmd_block(char *args[])
{
    uint32_t us;

    if (!parse_u32(args[0], &us) || us > BLOCK_MAX_US) {
        uart_puts("usage: block <us 0-100000>\r\n");
        return;
    }
    stats_reset();
    if (!wait_ticks(SETTLE_TICKS)) {
        return;
    }
    __disable_irq();
    spin_us(us);
    __enable_irq();
    if (!wait_ticks(SETTLE_TICKS)) {
        return;
    }
    isr_stats_t st;
    stats_copy(&st);
    cli_print_num("interrupts were off for ", us);
    uart_puts(" us once\r\n");
    print_stats(&st);
}

static void cmd_regs(char *args[])
{
    (void)args;
    cli_print_reg("TIM3 CR1   ", TIM3->CR1);
    cli_print_reg("TIM3 CR2   ", TIM3->CR2);
    cli_print_reg("TIM3 PSC   ", TIM3->PSC);
    cli_print_reg("TIM3 ARR   ", TIM3->ARR);
    cli_print_reg("ADC CR1    ", ADC1->CR1);
    cli_print_reg("ADC CR2    ", ADC1->CR2);
    cli_print_reg("ADC SR     ", ADC1->SR);
    cli_print_reg("S0CR       ", DMA2_Stream0->CR);
    cli_print_reg("S0NDTR     ", DMA2_Stream0->NDTR);
    cli_print_reg("LISR       ", DMA2->LISR);
    cli_print_reg("NVIC ISER1 ", NVIC->ISER[1]);   /* bit 24 = IRQ 56, DMA2 stream 0 */
}

static const cli_cmd_t g_commands[] = {
    { "read",   0u, "read",           cmd_read },
    { "watch",  0u, "watch",          cmd_watch },
    { "stats",  0u, "stats",          cmd_stats },
    { "rate",   1u, "rate <hz>",      cmd_rate },
    { "frames", 1u, "frames <us>",    cmd_frames },
    { "block",  1u, "block <us>",     cmd_block },
    { "regs",   0u, "regs",           cmd_regs },
};

int main(void)
{
    clock_init();
    uart_init();
    clocks_init();
    pins_init();
    stopwatch_init();
    chain_start();

    cli_run(g_commands, sizeof g_commands / sizeof g_commands[0]);
}
