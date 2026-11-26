#ifndef DMA_H
#define DMA_H

#include "stm32f4xx.h"

/*
 * The one DMA step every program repeats. Stream setup and flags stay in the
 * programs: they differ per use, and the register writes are worth seeing.
 */

/* The configuration bits are write-protected while EN = 1 (RM0390 p.227), and
   EN reads 1 until a running transfer has finished: clear it, then wait. */
static inline void dma_stream_stop(DMA_Stream_TypeDef *stream)
{
    stream->CR &= ~DMA_SxCR_EN;
    while ((stream->CR & DMA_SxCR_EN) != 0u) {
    }
}

#endif
