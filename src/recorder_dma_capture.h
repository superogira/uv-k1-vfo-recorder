#ifndef VFOREC_RECORDER_DMA_CAPTURE_H
#define VFOREC_RECORDER_DMA_CAPTURE_H

#include <stdint.h>

#define REC_DMA_PERIOD_CYCLES 6000u  /* nominal 48 MHz / 8 kHz */
#define REC_DMA_HALF_SAMPLES  256u
#define REC_DMA_RING_SAMPLES  (2u * REC_DMA_HALF_SAMPLES)

typedef enum {
    REC_DMA_OK,                /* started or stopped cleanly */
    REC_DMA_WAIT,              /* no whole half yet; poll again */
    REC_DMA_HALF,              /* exactly 256 validated 12-bit PCM samples */
    REC_DMA_IDLE,
    REC_DMA_BAD_ARG,
    REC_DMA_UNSUPPORTED,       /* all ARM entry points, including sizing builds */
    REC_DMA_BUSY,              /* ownership/configuration guard refused */
    REC_DMA_GAP_RING,          /* missed, pending at stop, or ambiguous half */
    REC_DMA_GAP_CLOCK,         /* elapsed time inconsistent with DMA progress */
    REC_DMA_GAP_ADC,           /* ADC overrun */
    REC_DMA_GAP_DMA,           /* DMA transfer error */
    REC_DMA_GAP_SAMPLE,        /* not a right-aligned 12-bit PCM sample */
    REC_DMA_GAP_STATE,         /* leased peripheral did not read back as expected */
    REC_DMA_CLEANUP_PENDING    /* not restored; keep all memory and retry stop */
} recorder_dma_result_t;

/* Injected PY32F071 register bus, for the model only. dma_address maps the
 * actual ring to a halfword DMA destination in modeled xB SRAM. The clock
 * must be a coherent, free-running 32-bit count at 48 MHz, including during
 * foreground/interrupt stalls. It is NOT the unchecked resident cycles API. */
typedef struct {
    void *ctx;
    uint32_t (*read32)(void *ctx, uint32_t addr);
    void (*write32)(void *ctx, uint32_t addr, uint32_t value);
    uint32_t (*cycles_48mhz)(void *ctx);
    uint32_t (*dma_address)(void *ctx, volatile uint16_t *ring);
} recorder_dma_io_t;

typedef struct {
    _Alignas(4) volatile uint16_t ring[REC_DMA_RING_SAMPLES];
    /* Private lease/snapshot. Zero-initialize before first use. */
    const recorder_dma_io_t *io;
    uint32_t adc_cr2, dma_ccr, dma_ndtr, dma_par, dma_mar, dma_map;
    uint32_t tim_arr, tim_cnt, tim_gate, ring_addr, epoch, last_cycles;
    uint16_t progress;
    uint8_t expected, lease;
    recorder_dma_result_t fault;
} recorder_dma_capture_t;

/* Single foreground owner (including across capture objects). Caller owns the
 * prepared/settled FM PA4 audio path and must exclude resident ADC access,
 * timer/trigger consumers, other register writers and new DMA users. The
 * model refuses unqualified DMA activity except the pinned UART RX shape.
 * No NVIC/vector changes. No resident audio calls or storage IO. */
recorder_dma_result_t recorder_dma_capture_start(recorder_dma_capture_t *cap,
                                                 const recorder_dma_io_t *io);

/* Nonblocking. Provide 512 bytes of distinct, caller-owned PCM scratch;
 * contents are valid ONLY on HALF. Poll promptly: after a half completes,
 * its nominal lifetime before reuse starts is 32 ms. A GAP ends the pulse
 * and is sticky until a new pulse is acquired. Stopping and restarting for
 * synchronous writes also creates an intentional gap, not continuous audio. */
recorder_dma_result_t recorder_dma_capture_read(recorder_dma_capture_t *cap,
                                                uint16_t pcm[REC_DMA_HALF_SAMPLES]);

/* Stop and restore the leased registers. A clean stop drops only the trailing
 * incomplete half. A pending full half is reported as GAP_RING, not silently
 * lost. After CLEANUP_PENDING the pulse is invalid; retain cap/io and retry
 * stop before closing the audio path, reusing memory or accessing storage.
 * ADC data/status are not a replayable snapshot: the guard requires clean
 * status and the old data word (which had no EOC) is not restored. */
recorder_dma_result_t recorder_dma_capture_stop(recorder_dma_capture_t *cap);

#endif
