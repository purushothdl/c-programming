#ifndef IMU_DMA_H
#define IMU_DMA_H

#include <stdint.h>
#include "mpu6500.h"

/*
 * Reading the MPU-6500 sample by DMA: one read at a time, or a stream at a fixed
 * rate. SPI1 must already be set up (spi_init). While a read or a stream is
 * running, SPI1 belongs to this module: no polled sensor access.
 */
void imu_dma_init(void);                    /* once: the DMA clock */

/* One read. start() returns while the bytes are still moving. arrived() turns
   true when the transfer has ended, well or with an error. finish() waits for
   that, frees SPI1 and returns 0 on an error or a timeout. */
void imu_dma_start(void);
int imu_dma_arrived(void);
int imu_dma_finish(void);
const uint8_t *imu_dma_data(void);          /* the sample bytes, valid after a good finish() */

/* A stream: TIM3 starts each read, the DMA interrupt finishes it. */
#define IMU_STREAM_MIN_HZ   20u             /* keeps TIM3's ARR inside 16 bits */
#define IMU_STREAM_MAX_HZ   5000u           /* faster than a read can finish, on purpose */

typedef struct {
    uint32_t number;                        /* counts good reads; 0 = none yet */
    uint8_t bytes[MPU6500_SAMPLE_LEN];
} imu_sample_t;

void imu_stream_start(uint32_t hz);         /* also zeroes the counts */

/* Returns 0 if the last read never completed (it has been cleaned up). */
int imu_stream_stop(void);

void imu_stream_latest(imu_sample_t *s);    /* number and bytes of the same read */
uint32_t imu_stream_skipped(void);          /* timer beats that found a read running */
uint32_t imu_stream_failed(void);           /* reads that ended with an error */

#endif
