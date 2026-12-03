/* Shared-memory ring between the game (Wine, 32-bit) and hta-vk (native, 64-bit).
 * File: /dev/shm/hta_vk_ring (Wine: Z:\dev\shm\hta_vk_ring), RING_FILE_SIZE bytes.
 * Data area starts at RING_DATA_OFFSET; positions are monotonically increasing byte counters,
 * offset = pos % data_size. A record (u32 op, u32 len, payload) never wraps: when it does not fit
 * before the end, the writer puts RING_WRAP there (if 8 bytes fit) and continues at offset 0. */
#pragma once
#include <stdint.h>

#define RING_MAGIC 0x474e4952u /* 'RING' */
#define RING_VERSION 3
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

/* Input from the Vulkan window to the game: single-producer (host) / single-consumer (game) queue
 * placed inside the header page at RING_INPUT_OFFSET. */
#define RING_INPUT_OFFSET 1024u
#define RING_INPUT_EVENTS 128u
enum {
    IN_KEY = 1,     /* a = DirectInput scancode (DIK_*), b = pressed */
    IN_CURSOR = 2,  /* a = x, b = y in game back-buffer pixels */
    IN_REL = 3,     /* a = dx, b = dy (int32), relative mouse for the camera */
    IN_BUTTONS = 4, /* a = bitmask: 1 left, 2 right, 4 middle */
    IN_WHEEL = 5,   /* a = delta (int32, 120 per notch) */
};
typedef struct {
    volatile uint32_t head; /* written by the host */
    volatile uint32_t tail; /* written by the game */
    uint32_t pad[2];
    struct { uint32_t type, a, b, c; } ev[RING_INPUT_EVENTS];
} ring_input;
