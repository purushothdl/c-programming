#include "stm32f4xx.h"
#include "clock.h"
#include "cycles.h"
#include "dma.h"
#include "imu_dma.h"
#include "spi.h"

/* A DMA read is one address byte and the sample: 15 bytes each way. rx[0]
   arrives while the address goes out and means nothing, so the data starts at
   rx[1]. */
#define DMA_LEN         (1u + MPU6500_SAMPLE_LEN)
#define DMA_POLL_LIMIT  1000000u                /* bounds a stuck wait: far above one read */

#define RX_NO_IRQ       0u                      /* dma_read_start(): the caller polls */
#define RX_IRQS         (DMA_SxCR_TCIE | DMA_SxCR_TEIE | DMA_SxCR_DMEIE)

#define TIM3_TICK_HZ    1000000u                /* TIM3 counts microseconds */
#define STREAM_IRQ_PRIO 1u                      /* both the same: neither interrupts the other */
#define STOP_LIMIT      1000000u                /* bounds the wait for the last read */

/* SPI1_RX is DMA2 stream 0 and SPI1_TX is stream 3, both channel 3 (RM0390
   Table 29, p.204). Bytes on both sides, memory address goes up. */
#define SPI1_CHANNEL    (DMA_SxCR_CHSEL_0 | DMA_SxCR_CHSEL_1)
#define RX_CONFIG       (SPI1_CHANNEL | DMA_SxCR_MINC)                  /* DIR 00 */
#define TX_CONFIG       (SPI1_CHANNEL | DMA_SxCR_MINC | DMA_SxCR_DIR_0) /* memory to SPI */
#define RX_FLAGS        (DMA_LIFCR_CTCIF0 | DMA_LIFCR_CHTIF0 | DMA_LIFCR_CTEIF0 | \
                         DMA_LIFCR_CDMEIF0 | DMA_LIFCR_CFEIF0)
#define TX_FLAGS        (DMA_LIFCR_CTCIF3 | DMA_LIFCR_CHTIF3 | DMA_LIFCR_CTEIF3 | \
                         DMA_LIFCR_CDMEIF3 | DMA_LIFCR_CFEIF3)
#define DMA_ERRORS      (DMA_LISR_TEIF0 | DMA_LISR_DMEIF0 | DMA_LISR_TEIF3 | DMA_LISR_DMEIF3)

/* DMA's buffers: from dma_read_start() until imu_dma_finish() returns, the CPU
   leaves both alone. */
static uint8_t g_dma_tx[DMA_LEN];           /* address byte, then zeros that only make the clock */
static uint8_t g_dma_rx[DMA_LEN];

static volatile imu_sample_t g_latest;      /* writer: the DMA interrupt */
static volatile int g_busy;                 /* a timed read is running: SPI1 is taken */
static volatile uint32_t g_skipped;         /* timer beats that found g_busy set */
static volatile uint32_t g_failed;          /* reads that ended with an error */

/* Times, in CPU cycles. Written by the two handlers (same priority, so one at a
   time); read by others only after the stream has stopped. */
static imu_stream_stats_t g_stats;
static volatile uint32_t g_beats;
static uint32_t g_beat_time;                /* when the last TIM3 handler ran */
static uint32_t g_read_began;               /* when the running read was started */

/* ---------- one read ---------- */

void imu_dma_init(void)
{
    RCC->AHB1ENR |= RCC_AHB1ENR_DMA2EN;
    (void)RCC->AHB1ENR;                     /* let the clock enable settle */
}

/* Starts a read of one sample and returns while the bytes are still moving.
   Chip select goes low here and stays low until imu_dma_finish(). rx_irqs is
   RX_NO_IRQ or RX_IRQS. */
static void dma_read_start(uint32_t rx_irqs)
{
    g_dma_tx[0] = (uint8_t)(MPU6500_ADDR_READ | MPU6500_REG_ACCEL_XOUT_H);

    while ((SPI1->SR & SPI_SR_BSY) != 0u) {
    }
    SPI1->CR1 &= ~SPI_CR1_SPE;              /* SPE goes last (RM0390 p.840) */

    dma_stream_stop(DMA2_Stream0);
    dma_stream_stop(DMA2_Stream3);
    DMA2->LIFCR = RX_FLAGS | TX_FLAGS;      /* an old TCIF0 would end the wait at once */

    DMA2_Stream0->PAR = (uint32_t)&SPI1->DR;
    DMA2_Stream0->M0AR = (uint32_t)g_dma_rx;
    DMA2_Stream0->NDTR = DMA_LEN;
    DMA2_Stream0->FCR = 0u;                 /* direct mode */
    DMA2_Stream0->CR = RX_CONFIG | rx_irqs;

    DMA2_Stream3->PAR = (uint32_t)&SPI1->DR;
    DMA2_Stream3->M0AR = (uint32_t)g_dma_tx;
    DMA2_Stream3->NDTR = DMA_LEN;
    DMA2_Stream3->FCR = 0u;
    DMA2_Stream3->CR = TX_CONFIG;

    spi_cs_low();
    __DMB();                                /* g_dma_tx is written before DMA may read it */

    /* the manual's order (p.840): receive side ready before anything is sent */
    SPI1->CR2 |= SPI_CR2_RXDMAEN;
    DMA2_Stream0->CR = RX_CONFIG | rx_irqs | DMA_SxCR_EN;
    DMA2_Stream3->CR = TX_CONFIG | DMA_SxCR_EN;
    SPI1->CR2 |= SPI_CR2_TXDMAEN;
    SPI1->CR1 |= SPI_CR1_SPE;               /* the bytes start to move */
}

void imu_dma_start(void)
{
    dma_read_start(RX_NO_IRQ);
}

int imu_dma_arrived(void)
{
    return (DMA2->LISR & (DMA_LISR_TCIF0 | DMA_ERRORS)) != 0u;
}

const uint8_t *imu_dma_data(void)
{
    return &g_dma_rx[1];
}

/* Waits until all received bytes are in g_dma_rx, ends the transfer and gives
   SPI1 back to the polled driver. */
int imu_dma_finish(void)
{
    int ok = 0;

    for (uint32_t i = 0u; i < DMA_POLL_LIMIT; i++) {
        uint32_t flags = DMA2->LISR;

        if ((flags & DMA_ERRORS) != 0u) {
            break;
        }
        if ((flags & DMA_LISR_TCIF0) != 0u) {     /* receive complete: the later one */
            ok = 1;
            break;
        }
    }
    __DMB();                                /* g_dma_rx is read only after DMA is seen complete */
    DMA2->LIFCR = RX_FLAGS | TX_FLAGS;      /* a flag left set would raise the interrupt again */

    spi_cs_high();                          /* waits for SPI to be idle first */
    SPI1->CR2 &= ~(SPI_CR2_TXDMAEN | SPI_CR2_RXDMAEN);
    dma_stream_stop(DMA2_Stream0);          /* already off, unless the read failed */
    dma_stream_stop(DMA2_Stream3);
    (void)SPI1->DR;                         /* DR then SR: nothing stale is left for a */
    (void)SPI1->SR;                         /* polled read, even after a failure */
    return ok;
}

/* ---------- reading at a fixed rate ----------

   TIM3 update --> TIM3_IRQHandler: dma_read_start()
   DMA receive complete --> DMA2_Stream0_IRQHandler: finish, publish in g_latest
   caller: imu_stream_latest() copies g_latest

   These interrupts are on only between imu_stream_start() and imu_stream_stop(),
   and stop() returns only after they are off and no read is running. */

static void span_clear(imu_span_t *s)
{
    s->count = 0u;
    s->min = 0xFFFFFFFFu;
    s->max = 0u;
    s->sum = 0u;
}

static void span_add(imu_span_t *s, uint32_t cycles)
{
    s->count++;
    s->sum += cycles;
    if (cycles < s->min) {
        s->min = cycles;
    }
    if (cycles > s->max) {
        s->max = cycles;
    }
}

void TIM3_IRQHandler(void)
{
    uint32_t now = cycles_now();            /* first, before any other work */

    TIM3->SR = ~TIM_SR_UIF;                 /* write 0 clears; the 1s change nothing */

    if (g_beats != 0u) {
        span_add(&g_stats.period, (g_beat_time - now) & CYCLES_MASK);   /* counts down */
    }
    g_beat_time = now;
    g_beats++;

    if (g_busy) {
        g_skipped++;                        /* starting now would cut the running read off */
        return;
    }
    g_busy = 1;
    g_read_began = now;
    dma_read_start(RX_IRQS);
}

void DMA2_Stream0_IRQHandler(void)
{
    if (imu_dma_finish()) {                 /* the flag is already set: no waiting here */
        for (uint32_t i = 0u; i < MPU6500_SAMPLE_LEN; i++) {
            g_latest.bytes[i] = g_dma_rx[1u + i];
        }
        g_latest.number++;
        span_add(&g_stats.ready, cycles_since(g_read_began));
    } else {
        g_failed++;
    }
    g_busy = 0;
}

/* A copy whose number and bytes belong to the same read: the DMA interrupt
   cannot change g_latest while interrupts are off. */
void imu_stream_latest(imu_sample_t *s)
{
    __disable_irq();
    s->number = g_latest.number;
    for (uint32_t i = 0u; i < MPU6500_SAMPLE_LEN; i++) {
        s->bytes[i] = g_latest.bytes[i];
    }
    __enable_irq();
}

void imu_stream_start(uint32_t hz)
{
    g_latest.number = 0u;
    g_busy = 0;
    g_skipped = 0u;
    g_failed = 0u;
    g_beats = 0u;
    span_clear(&g_stats.period);
    span_clear(&g_stats.ready);
    cycles_start();

    RCC->APB1ENR |= RCC_APB1ENR_TIM3EN;
    (void)RCC->APB1ENR;
    TIM3->CR1 = 0u;
    TIM3->PSC = clock_tim_apb1_hz() / TIM3_TICK_HZ - 1u;
    TIM3->ARR = TIM3_TICK_HZ / hz - 1u;
    TIM3->EGR = TIM_EGR_UG;                 /* loads PSC, and sets UIF... */
    TIM3->SR = 0u;                          /* ...which must not count as a beat */
    TIM3->DIER = TIM_DIER_UIE;

    NVIC_SetPriority(DMA2_Stream0_IRQn, STREAM_IRQ_PRIO);
    NVIC_SetPriority(TIM3_IRQn, STREAM_IRQ_PRIO);
    NVIC_ClearPendingIRQ(DMA2_Stream0_IRQn);
    NVIC_ClearPendingIRQ(TIM3_IRQn);
    NVIC_EnableIRQ(DMA2_Stream0_IRQn);      /* the finisher is ready first */
    NVIC_EnableIRQ(TIM3_IRQn);
    
    TIM3->CR1 = TIM_CR1_CEN;                /* the beat starts */
}

/* Stops new reads first, then lets a running one finish. */
int imu_stream_stop(void)
{
    TIM3->CR1 = 0u;
    TIM3->DIER = 0u;
    NVIC_DisableIRQ(TIM3_IRQn);

    for (uint32_t i = 0u; i < STOP_LIMIT && g_busy; i++) {
    }
    NVIC_DisableIRQ(DMA2_Stream0_IRQn);
    __DSB();
    __ISB();                                /* the disable has taken effect (PM0214) */

    if (g_busy) {                           /* its interrupt never came: clean up here */
        (void)imu_dma_finish();
        g_busy = 0;
        return 0;
    }
    return 1;
}

uint32_t imu_stream_skipped(void)
{
    return g_skipped;
}

uint32_t imu_stream_failed(void)
{
    return g_failed;
}

uint32_t imu_stream_beats(void)
{
    return g_beats;
}

const imu_stream_stats_t *imu_stream_stats(void)
{
    g_stats.beats = g_beats;
    return &g_stats;
}
