/* Shared-memory ring between the game (Wine, 32-bit) and hta-vk (native, 64-bit).
 * File: /dev/shm/hta_vk_ring (Wine: Z:\dev\shm\hta_vk_ring), RING_FILE_SIZE bytes.
 * Data area starts at RING_DATA_OFFSET; positions are monotonically increasing byte counters,
 * offset = pos % data_size. A record (u32 op, u32 len, payload) never wraps: when it does not fit
 * before the end, the writer puts RING_WRAP there (if 8 bytes fit) and continues at offset 0. */
#pragma once
#include <stdint.h>

#define RING_MAGIC 0x474e4952u /* 'RING' */
#define RING_VERSION 2
#define RING_DATA_OFFSET 4096u
#define RING_DATA_SIZE (256u << 20)
#define RING_FILE_SIZE (RING_DATA_OFFSET + RING_DATA_SIZE)
#define RING_WRAP 0xFFFFFFFFu

typedef struct {
    uint32_t magic, version;
    uint32_t data_size, pad0;
    volatile uint64_t wpos;      /* written by the game */
    volatile uint64_t rpos;      /* written by the host */
    volatile uint32_t host_ready;    /* host: 1 = waiting for / reading a stream */
    volatile uint32_t game_attached; /* game: 1 = streaming, 2 = gave up (host stalled) */
    volatile uint32_t host_heartbeat;/* host increments while alive */
    volatile uint32_t host_frame;    /* host: last frame number shown in the window */
} ring_header;
