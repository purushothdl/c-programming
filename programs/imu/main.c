#include "stm32f4xx.h"
#include "clock.h"
#include "cli.h"
#include "cycles.h"
#include "delay.h"
#include "dma.h"
#include "fmt.h"
#include "mpu6500.h"
#include "spi.h"
#include "uart.h"

/*
 * The MPU-6500 over SPI. The sensor is reset at start-up, so every run begins
 * from its default settings. WHO_AM_I (register 117, reset value 0x70, register
 * map p.44) proves wiring, SPI mode and framing. Was programs/imu_whoami.
 *
 *   IMU module   Nucleo
 *   VCC          3V3
 *   GND          GND
 *   SCL (SCLK)   PB3   D3
 *   SDA (SDI)    PB5   D4   MOSI
 *   AD0 (SDO)    PB4   D5   MISO
 *   NCS          PB6   D10  (same pin as the RC522: unplug the RC522 first)
 *   INT, FSYNC, EDA, ECL   not connected (FSYNC to GND if it floats, product spec p.19)
 *
 *   whoami         read register 117: 0x70 = MPU-6500
 *   sample         read all measurements in one burst; print bytes, counts, units
 *   watch          one line of units about 5 times a second; any key stops
 *   dma            one sample like `sample`, with DMA moving the bytes
 *   time           time one polled read and one DMA read
 *   stream <hz>    read at a fixed rate: TIM3 starts each read, the DMA
 *                  interrupt finishes it; any key stops
 *   reset          the SPI reset sequence (about 200 ms), then SPI-only mode
 *   read <reg>     read any register (0-0x7F)
 *   write <reg> <value>
 *   speed <6-7>    SPI rate: 6 = 703 kHz, 7 = 351 kHz. The limit is 1 MHz (p.16).
 *
 * Mode 0 is an assumption: the datasheet says data is latched on the rising
 * edge and changes on the falling edge (p.34) and gives no mode number.
 */

#define IMU_SPI_MODE    0u
#define REG_MAX         0x7Fu                   /* 7-bit address field */
#define BR_FASTEST      6u                      /* 90 MHz / 2^7 = 703 kHz, the first rate under 1 MHz */
#define POWER_UP_MS     100u                    /* register access is valid within 100 ms (p.12) */

/* Counts per unit at the ranges the sensor has after a reset, +-2 g and
   +-250 deg/s (product spec p.9-10). The units printed are wrong if `write` has
   changed a range. */
#define ACCEL_PER_G     16384
#define GYRO_PER_DPS    131

#define WATCH_PAUSE_MS  200u                    /* between lines, so about 5 a second */

/* A DMA read is one address byte and the sample: 15 bytes each way. rx[0]
   arrives while the address goes out and means nothing, so the data starts at
   rx[1]. */
#define DMA_LEN         (1u + MPU6500_SAMPLE_LEN)
#define DMA_POLL_LIMIT  1000000u                /* bounds a stuck wait: far above one read */
#define DRAIN_MS        5u                      /* lets the command's echo leave the UART first */

#define RX_NO_IRQ       0u                      /* dma_read_start(): the caller polls */
#define RX_IRQS         (DMA_SxCR_TCIE | DMA_SxCR_TEIE | DMA_SxCR_DMEIE)

#define TIM3_TICK_HZ    1000000u                /* TIM3 counts microseconds */
#define STREAM_MIN_HZ   20u                     /* keeps ARR inside 16 bits */
#define STREAM_MAX_HZ   5000u                   /* faster than a read can finish, on purpose */
#define STREAM_PRINTS   5u                      /* lines per second */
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

static uint32_t g_br = SPI_BR_SLOWEST;

/* DMA's buffers: from dma_read_start() until dma_read_finish() returns, the CPU
   leaves both alone. */
static uint8_t g_dma_tx[DMA_LEN];           /* address byte, then zeros that only make the clock */
static uint8_t g_dma_rx[DMA_LEN];

/* One finished read, as the DMA interrupt hands it to main(). */
typedef struct {
    uint32_t number;                        /* counts good reads; 0 = none yet */
    uint8_t bytes[MPU6500_SAMPLE_LEN];
} stream_sample_t;

static volatile stream_sample_t g_latest;   /* writer: the DMA interrupt */
static volatile int g_busy;                 /* a timed read is running: SPI1 is taken */
static volatile uint32_t g_skipped;         /* timer beats that found g_busy set */
static volatile uint32_t g_failed;          /* reads that ended with an error */

static void cmd_whoami(char *args[])
{
    (void)args;
    uint8_t v = mpu6500_read(MPU6500_REG_WHO_AM_I);

    uart_puts("WHO_AM_I = ");
    print_hex8(uart_putc, v);
    if (v == MPU6500_WHO_AM_I_VALUE) {
        uart_puts("  MPU-6500\r\n");
    } else if (v == 0x00u || v == 0xFFu) {
        uart_puts("  no answer: check wiring, 3.3 V and NCS\r\n");
    } else {
        uart_puts("  a different chip id (this module may not be an MPU-6500)\r\n");
    }
}

/* ---------- reading by DMA ---------- */

/* Starts a read of one sample and returns while the bytes are still moving.
   Chip select goes low here and stays low until dma_read_finish(). rx_irqs is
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

/* Waits until all received bytes are in g_dma_rx, ends the transfer and gives
   SPI1 back to the polled driver. Returns 0 on a DMA error or a timeout. */
static int dma_read_finish(void)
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

/* ---------- decoding: the only place that knows the bytes and the scales ---------- */

typedef struct {
    int32_t accel_raw[3];                   /* X, Y, Z in counts */
    int32_t gyro_raw[3];
    int32_t accel_mg[3];                    /* 1000 mg = 1 g */
    int32_t gyro_tenths[3];                 /* tenths of a deg/s: -57 is -5.7 */
} imu_values_t;

/* Two bytes, high first, make one signed (two's complement) value. */
static int32_t join(const uint8_t *p)
{
    return (int16_t)(((uint16_t)p[0] << 8) | p[1]);
}

/* b holds registers 59-72: accel at 0, temperature at 6 (skipped), gyro at 8. */
static void decode(const uint8_t *b, imu_values_t *v)
{
    for (uint32_t i = 0u; i < 3u; i++) {
        v->accel_raw[i] = join(&b[2u * i]);
        v->gyro_raw[i] = join(&b[8u + 2u * i]);
        v->accel_mg[i] = v->accel_raw[i] * 1000 / ACCEL_PER_G;
        v->gyro_tenths[i] = v->gyro_raw[i] * 10 / GYRO_PER_DPS;
    }
}

/* ---------- printing values ---------- */

static const char AXIS[] = "XYZ";

static void print_signed(int32_t v)
{
    if (v < 0) {
        uart_putc('-');
        v = -v;
    }
    print_dec32(uart_putc, (uint32_t)v);
}

/* A value given in tenths, e.g. -57 prints as -5.7. */
static void print_tenths(int32_t v)
{
    if (v < 0) {
        uart_putc('-');
        v = -v;
    }
    print_dec32(uart_putc, (uint32_t)v / 10u);
    uart_putc('.');
    uart_putc((char)('0' + (uint32_t)v % 10u));
}

/* "accel X  raw 348  = " */
static void print_row_start(const char *sensor, uint32_t axis, int32_t raw)
{
    uart_puts(sensor);
    uart_putc(AXIS[axis]);
    uart_puts("  raw ");
    print_signed(raw);
    uart_puts("  = ");
}

/* One line per axis, with counts and units. */
static void print_long(const imu_values_t *v)
{
    for (uint32_t i = 0u; i < 3u; i++) {
        print_row_start("accel ", i, v->accel_raw[i]);
        print_signed(v->accel_mg[i]);
        uart_puts(" mg\r\n");
    }
    for (uint32_t i = 0u; i < 3u; i++) {
        print_row_start("gyro  ", i, v->gyro_raw[i]);
        print_tenths(v->gyro_tenths[i]);
        uart_puts(" deg/s\r\n");
    }
}

/* " X ..  Y ..  Z .." with each number printed by print_value. */
static void print_xyz(const int32_t *xyz, void (*print_value)(int32_t))
{
    for (uint32_t i = 0u; i < 3u; i++) {
        uart_putc(' ');
        uart_putc(AXIS[i]);
        uart_putc(' ');
        print_value(xyz[i]);
    }
}

/* Everything on one line, units only. */
static void print_short(const imu_values_t *v)
{
    uart_puts("accel mg");
    print_xyz(v->accel_mg, print_signed);
    uart_puts("   |   gyro deg/s");
    print_xyz(v->gyro_tenths, print_tenths);
    uart_puts("\r\n");
}

/* ---------- reading commands ---------- */

static void cmd_sample(char *args[])
{
    uint8_t buf[MPU6500_SAMPLE_LEN];
    imu_values_t values;
    (void)args;

    mpu6500_read_burst(MPU6500_REG_ACCEL_XOUT_H, buf, MPU6500_SAMPLE_LEN);
    decode(buf, &values);

    print_bytes(uart_putc, buf, MPU6500_SAMPLE_LEN, MPU6500_SAMPLE_LEN);
    print_long(&values);
}

static void cmd_watch(char *args[])
{
    uint8_t buf[MPU6500_SAMPLE_LEN];
    imu_values_t values;
    (void)args;

    uart_puts("any key stops\r\n");
    while (uart_rx_empty()) {
        mpu6500_read_burst(MPU6500_REG_ACCEL_XOUT_H, buf, MPU6500_SAMPLE_LEN);
        decode(buf, &values);
        print_short(&values);
        delay_ms(WATCH_PAUSE_MS);
    }
    (void)uart_rx_pop();                    /* the key that stopped it */
}

static void cmd_dma(char *args[])
{
    imu_values_t values;
    (void)args;

    dma_read_start(RX_NO_IRQ);
    if (!dma_read_finish()) {
        uart_puts("DMA read failed (error flag or timeout)\r\n");
        return;
    }
    decode(&g_dma_rx[1], &values);

    print_bytes(uart_putc, &g_dma_rx[1], MPU6500_SAMPLE_LEN, MPU6500_SAMPLE_LEN);
    print_long(&values);
}

/* ---------- timing ---------- */

/* "  label 12.3 us" from a count of CPU cycles. */
static void print_time(const char *label, uint32_t cycles)
{
    uart_puts(label);
    print_tenths((int32_t)(cycles * 10u / (clock_sysclk_hz() / 1000000u)));
    uart_puts(" us\r\n");
}

/* Times both ways of reading one sample. Nothing is printed until both are
   done: the UART's interrupts would add to the times. */
static void cmd_time(char *args[])
{
    uint8_t buf[MPU6500_SAMPLE_LEN];
    uint32_t passes = 0u;
    (void)args;

    delay_ms(DRAIN_MS);
    cycles_start();                         /* after delay_ms, which stops SysTick */

    /* polled: the CPU is inside the call from the first byte to the last */
    uint32_t t0 = cycles_now();
    mpu6500_read_burst(MPU6500_REG_ACCEL_XOUT_H, buf, MPU6500_SAMPLE_LEN);
    uint32_t polled = cycles_since(t0);

    /* DMA: busy in start, free while the bytes move, busy again in finish */
    t0 = cycles_now();
    dma_read_start(RX_NO_IRQ);
    uint32_t started = cycles_since(t0);
    while ((DMA2->LISR & (DMA_LISR_TCIF0 | DMA_ERRORS)) == 0u && passes < DMA_POLL_LIMIT) {
        passes++;                           /* stands for other work the CPU could do */
    }
    uint32_t arrived = cycles_since(t0);
    int ok = dma_read_finish();
    uint32_t total = cycles_since(t0);

    if (!ok) {
        uart_puts("DMA read failed (error flag or timeout)\r\n");
        return;
    }
    print_time("polled read, CPU busy throughout   ", polled);
    print_time("DMA read, total                    ", total);
    print_time("  start (CPU busy)                 ", started);
    print_time("  bytes moving (CPU free)          ", arrived - started);
    print_time("  finish (CPU busy)                ", total - arrived);
    cli_print_num("  loop passes while free           ", passes);
    uart_puts("\r\n");
}

/* ---------- reading at a fixed rate ----------

   TIM3 update --> TIM3_IRQHandler: dma_read_start()
   DMA receive complete --> DMA2_Stream0_IRQHandler: finish, publish in g_latest
   main(): copy g_latest, decode, print

   Only cmd_stream() turns these interrupts on, and it returns only after they
   are off and no read is running. So the polled commands never share SPI1. */

void TIM3_IRQHandler(void)
{
    TIM3->SR = ~TIM_SR_UIF;                 /* write 0 clears; the 1s change nothing */

    if (g_busy) {
        g_skipped++;                        /* starting now would cut the running read off */
        return;
    }
    g_busy = 1;
    dma_read_start(RX_IRQS);
}

void DMA2_Stream0_IRQHandler(void)
{
    if (dma_read_finish()) {                /* the flag is already set: no waiting here */
        for (uint32_t i = 0u; i < MPU6500_SAMPLE_LEN; i++) {
            g_latest.bytes[i] = g_dma_rx[1u + i];
        }
        g_latest.number++;
    } else {
        g_failed++;
    }
    g_busy = 0;
}

/* A copy whose number and bytes belong to the same read: the DMA interrupt
   cannot change g_latest while interrupts are off. */
static void latest_copy(stream_sample_t *s)
{
    __disable_irq();
    s->number = g_latest.number;
    for (uint32_t i = 0u; i < MPU6500_SAMPLE_LEN; i++) {
        s->bytes[i] = g_latest.bytes[i];
    }
    __enable_irq();
}

static void stream_start(uint32_t hz)
{
    g_latest.number = 0u;
    g_busy = 0;
    g_skipped = 0u;
    g_failed = 0u;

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
static void stream_stop(void)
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
        (void)dma_read_finish();
        g_busy = 0;
        uart_puts("the last read never completed\r\n");
    }
}

static void cmd_stream(char *args[])
{
    uint32_t hz;

    if (!parse_u32(args[0], &hz) || hz < STREAM_MIN_HZ || hz > STREAM_MAX_HZ) {
        uart_puts("usage: stream <20-5000>\r\n");
        return;
    }
    uint32_t every = hz / STREAM_PRINTS;    /* reads between printed lines */
    uint32_t printed = 0u;
    stream_sample_t s;
    imu_values_t values;

    uart_puts("any key stops\r\n");
    stream_start(hz);

    while (uart_rx_empty()) {
        latest_copy(&s);
        if (s.number - printed >= every) {
            printed = s.number;
            decode(s.bytes, &values);
            cli_print_num("#", s.number);
            uart_puts("  ");
            print_short(&values);
        } else {
            __WFI();                        /* the timer keeps waking this up */
        }
    }
    stream_stop();
    (void)uart_rx_pop();                    /* the key that stopped it */

    latest_copy(&s);
    cli_print_num("stopped: reads ", s.number);
    cli_print_num("   skipped starts ", g_skipped);
    cli_print_num("   failed ", g_failed);
    uart_puts("\r\n");
}

static void cmd_reset(char *args[])
{
    (void)args;
    mpu6500_reset();
    uart_puts("reset done, SPI-only mode set\r\n");
}

static void cmd_read(char *args[])
{
    uint32_t reg;

    if (!parse_u32(args[0], &reg) || reg > REG_MAX) {
        uart_puts("usage: read <0-0x7F>\r\n");
        return;
    }
    print_hex8(uart_putc, (uint8_t)reg);
    uart_puts(" = ");
    print_hex8(uart_putc, mpu6500_read((uint8_t)reg));
    uart_puts("\r\n");
}

static void cmd_write(char *args[])
{
    uint32_t reg;
    uint32_t value;

    if (!parse_u32(args[0], &reg) || reg > REG_MAX || !parse_u32(args[1], &value) || value > 0xFFu) {
        uart_puts("usage: write <0-0x7F> <0-0xFF>\r\n");
        return;
    }
    mpu6500_write((uint8_t)reg, (uint8_t)value);
    uart_puts("wrote ");
    print_hex8(uart_putc, (uint8_t)value);
    uart_puts(" to ");
    print_hex8(uart_putc, (uint8_t)reg);
    uart_puts(", reads back ");
    print_hex8(uart_putc, mpu6500_read((uint8_t)reg));
    uart_puts("\r\n");
}

static void cmd_speed(char *args[])
{
    uint32_t br;

    if (!parse_u32(args[0], &br) || br < BR_FASTEST || br > SPI_BR_SLOWEST) {
        uart_puts("usage: speed <6-7>\r\n");
        return;
    }
    g_br = br;
    spi_configure(g_br, IMU_SPI_MODE);
    uart_puts("SCK ");
    print_dec32(uart_putc, spi_sck_hz(g_br));
    uart_puts(" Hz\r\n");
}

static const cli_cmd_t g_commands[] = {
    { "whoami", 0u, "whoami",              cmd_whoami },
    { "sample", 0u, "sample",              cmd_sample },
    { "watch",  0u, "watch",               cmd_watch },
    { "dma",    0u, "dma",                 cmd_dma },
    { "time",   0u, "time",                cmd_time },
    { "stream", 1u, "stream <hz>",         cmd_stream },
    { "reset",  0u, "reset",               cmd_reset },
    { "read",   1u, "read <reg>",          cmd_read },
    { "write",  2u, "write <reg> <value>", cmd_write },
    { "speed",  1u, "speed <6-7>",         cmd_speed },
};

int main(void)
{
    clock_init();
    uart_init();
    spi_init(g_br, IMU_SPI_MODE);
    RCC->AHB1ENR |= RCC_AHB1ENR_DMA2EN;
    (void)RCC->AHB1ENR;                     /* let the clock enable settle */
    delay_ms(POWER_UP_MS);
    mpu6500_reset();
    uart_puts("\r\nMPU-6500 reset done\r\n");

    cli_start(g_commands, sizeof g_commands / sizeof g_commands[0]);

    for (;;) {
        __disable_irq();
        if (uart_rx_empty()) {
            __WFI();
            __enable_irq();
            continue;
        }
        __enable_irq();

        cli_feed((char)uart_rx_pop());
    }
}
