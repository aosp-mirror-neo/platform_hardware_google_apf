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
 * Reference firmware simulator: runs programs on the APFv8 reference interpreter
 * (hardware/google/apf/next/apf_interpreter.c) with a simulated clock, timer,
 * and TX/RX buffers. This is the behavior the real firmware must match.
 */
#ifndef APF_FW_TEST_REFSIM_H
#define APF_FW_TEST_REFSIM_H

#include <stdbool.h>
#include <stdint.h>

#define REFSIM_MAX_PKT_LEN 1514
#define REFSIM_MAX_PKTS 16

struct refsim_pkt {
    uint8_t data[REFSIM_MAX_PKT_LEN];
    uint32_t len;
    bool ingress; /* true: injected to the host (allocate_rx), false: sent on air */
    int tx_type;  /* egress only: the apf_transmit_type */
    uint8_t dscp;
};

/* apf_transmit_type UNICAST_OTHER (checked against apf_interpreter.h in refsim.c). */
#define REFSIM_TX_UNICAST_OTHER 2

/* Interpreter version (APF_VERSION) reported by apf_get_info(). */
uint32_t refsim_apf_version(void);
/* apf_enable(ram_size) on a fresh interface. Returns 0 on success. */
int refsim_start(uint32_t ram_size);
/* apf_disable(). */
void refsim_stop(void);
/* apf_write(-1, prog): installs the program; this arms an immediate timer run. */
int refsim_install(const uint8_t *prog, uint32_t len);
/* apf_run_full_data_packet(): 0 = drop, 1 = pass, 2 = firmware integration error. */
int refsim_run_packet(const uint8_t *pkt, uint32_t len);
/* apf_suspend() / apf_resume(), what the firmware calls when the host CPU sleeps / wakes. */
void refsim_set_suspended(bool suspended);
/* Advances the simulated clock; each timer that expires on the way runs at its expiry time. */
void refsim_advance_ms(uint32_t ms);
/* Runs the timer if due: loops apf_process_timer_event() until it returns false. */
void refsim_run_due_timers(void);
/* Moves the packets sent since the last call into out[] and returns how many. */
int refsim_take_packets(struct refsim_pkt *out, int max);
/* apf_read() of the whole RAM. Returns 0 on success. */
int refsim_read_ram(uint8_t *buf, uint32_t len);
/* apf_get_ram_size(): the requested size rounded up to the allocation granularity. */
uint32_t refsim_ram_size(void);
/* Returns whether a timer is armed, and its delay from now and precision in ticks. */
bool refsim_timer_armed(uint32_t *relative_ticks, uint32_t *precision_ticks);

#endif /* APF_FW_TEST_REFSIM_H */
