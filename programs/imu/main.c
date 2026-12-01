#include "stm32f4xx.h"
#include "clock.h"
#include "cli.h"
#include "delay.h"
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

static uint32_t g_br = SPI_BR_SLOWEST;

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
