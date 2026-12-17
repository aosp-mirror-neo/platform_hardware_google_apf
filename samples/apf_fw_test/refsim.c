/*
 * Copyright (C) 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * Minimal single-threaded firmware for the APFv8 reference interpreter. It implements the
 * firmware hooks declared in next/apf_interpreter.h the same way real firmware should:
 * a 16384 Hz clock, one timer that calls apf_process_timer_event() until it returns false,
 * and one TX/RX buffer per run.
 */
#include "refsim.h"

#include <stdlib.h>
#include <string.h>

#include "apf_interpreter.h"

struct apf_fw_ctx {
    int unused;
};

_Static_assert(UNICAST_OTHER == REFSIM_TX_UNICAST_OTHER, "apf_transmit_type changed");

static struct apf_fw_ctx g_ctx;
static struct apf_state *g_state;
static uint32_t g_now_ticks;
static uint64_t g_now_ms;
static bool g_timer_armed;
static uint32_t g_timer_abs_ticks;
static uint32_t g_timer_precision_ticks;

static uint8_t g_buf[REFSIM_MAX_PKT_LEN];
static bool g_buf_busy;
static bool g_buf_ingress;
static struct refsim_pkt g_sent[REFSIM_MAX_PKTS];
static int g_sent_count;

/* ----- Firmware hooks called by the interpreter ----- */

void apf_global_lock(void) {}
void apf_global_unlock(void) {}

uint32_t apf_get_time_in_ticks(void) { return g_now_ticks; }

void apf_set_timer(uint32_t relative_ticks, uint32_t precision_ticks) {
    if (relative_ticks == 0xFFFFFFFF) {
        g_timer_armed = false;
        return;
    }
    g_timer_armed = true;
    g_timer_abs_ticks = g_now_ticks + relative_ticks;
    /* Firing at the start of the window is valid; the precision is kept for the tests. */
    g_timer_precision_ticks = precision_ticks;
}

void *apf_allocate_state(struct apf_fw_ctx *ctx, uint32_t size) {
    (void)ctx;
    return calloc(1, size);
}

void apf_free_state(struct apf_fw_ctx *ctx, void *ptr, uint32_t size) {
    (void)ctx;
    (void)size;
    free(ptr);
}

static uint8_t *allocate(uint32_t size, bool ingress) {
    if (g_buf_busy || size > sizeof(g_buf)) return NULL;
    g_buf_busy = true;
    g_buf_ingress = ingress;
    memset(g_buf, 0, sizeof(g_buf));
    return g_buf;
}

uint8_t *apf_allocate_tx_buffer(struct apf_fw_ctx *ctx, uint32_t size) {
    (void)ctx;
    return allocate(size, false);
}

uint8_t *apf_allocate_rx_buffer(struct apf_fw_ctx *ctx, uint32_t size) {
    (void)ctx;
    return allocate(size, true);
}

static int transmit(uint8_t *ptr, uint32_t len, bool ingress, int tx_type, uint8_t dscp) {
    if (!g_buf_busy || ptr != g_buf || g_buf_ingress != ingress || len > sizeof(g_buf)) {
        abort(); /* the interpreter broke the buffer contract */
    }
    g_buf_busy = false;
    if (len == 0) return 0;
    if (g_sent_count >= REFSIM_MAX_PKTS) return -1;
    struct refsim_pkt *p = &g_sent[g_sent_count++];
    memcpy(p->data, ptr, len);
    p->len = len;
    p->ingress = ingress;
    p->tx_type = tx_type;
    p->dscp = dscp;
    return 0;
}

int apf_transmit_tx_buffer(struct apf_fw_ctx *ctx, uint8_t *ptr, uint32_t len, uint8_t dscp,
                           apf_transmit_type type) {
    (void)ctx;
    return transmit(ptr, len, false, (int)type, dscp);
}

int apf_transmit_rx_buffer(struct apf_fw_ctx *ctx, uint8_t *ptr, uint32_t len, uint8_t dscp) {
    (void)ctx;
    return transmit(ptr, len, true, -1, dscp);
}

/* ----- Simulator API ----- */

uint32_t refsim_apf_version(void) {
    struct apf_info info;
    apf_get_info(&info);
    return info.apf_version;
}

int refsim_start(uint32_t ram_size) {
    refsim_stop();
    g_now_ticks = 0;
    g_now_ms = 0;
    g_timer_armed = false;
    g_sent_count = 0;
    g_state = apf_enable(&g_ctx, ram_size);
    return g_state ? 0 : -1;
}

void refsim_stop(void) {
    if (g_state) apf_disable(g_state);
    g_state = NULL;
    g_timer_armed = false;
}

int refsim_install(const uint8_t *prog, uint32_t len) {
    return apf_write(g_state, -1, prog, len);
}

int refsim_run_packet(const uint8_t *pkt, uint32_t len) {
    return apf_run_full_data_packet(g_state, pkt, len);
}

void refsim_set_suspended(bool suspended) {
    if (suspended) {
        apf_suspend(g_state);
    } else {
        apf_resume(g_state);
    }
}

void refsim_run_due_timers(void) {
    if (!g_timer_armed || (int32_t)(g_now_ticks - g_timer_abs_ticks) < 0) return;
    g_timer_armed = false; /* the final apf_process_timer_event() re-arms it */
    while (apf_process_timer_event()) {
    }
}

void refsim_advance_ms(uint32_t ms) {
    /* Exact u64 milliseconds to ticks, as documented for apf_get_time_in_ticks(). */
    g_now_ms += ms;
    const uint32_t target = (uint32_t)((g_now_ms << 11) / 125);
    /* Fire every timer that expires on the way, at its expiry time, like real firmware. */
    while (g_timer_armed && (int32_t)(target - g_timer_abs_ticks) >= 0) {
        if ((int32_t)(g_timer_abs_ticks - g_now_ticks) > 0) g_now_ticks = g_timer_abs_ticks;
        refsim_run_due_timers();
    }
    g_now_ticks = target;
}

int refsim_take_packets(struct refsim_pkt *out, int max) {
    int n = g_sent_count < max ? g_sent_count : max;
    memcpy(out, g_sent, (size_t)n * sizeof(*out));
    g_sent_count = 0;
    return n;
}

int refsim_read_ram(uint8_t *buf, uint32_t len) {
    return apf_read(g_state, 0, buf, len);
}

uint32_t refsim_ram_size(void) { return apf_get_ram_size(g_state); }

bool refsim_timer_armed(uint32_t *relative_ticks, uint32_t *precision_ticks) {
    if (!g_timer_armed) return false;
    *relative_ticks = g_timer_abs_ticks - g_now_ticks;
    *precision_ticks = g_timer_precision_ticks;
    return true;
}
