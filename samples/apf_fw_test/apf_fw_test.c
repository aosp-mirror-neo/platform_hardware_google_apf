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
 * apf_fw_test: generates APFv8 test programs for direct firmware testing, checks them on the
 * reference interpreter, and decodes counters from APF RAM dumps.
 *
 * The timer and inject_rx programs mirror the APFv8 CTS (ApfIntegrationTest#testTimer and
 * #testInjectPacketToHostV4). The standby program mirrors ApfFilter's IPv4 low power
 * standby filter (CPU state). See README.md.
 */
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "apf_generator.h"
#include "disassembler.h"
#include "refsim.h"

/* ---------------------------------------------------------------------------------------- */
/* Packet layout (Ethernet + IPv4 without options)                                          */
/* ---------------------------------------------------------------------------------------- */

#define ETH_HLEN 14
#define ETH_TYPE_OFS 12
#define ETH_P_IP 0x0800
#define ETH_P_ARP 0x0806
#define IP_OFS 14
#define IP_HLEN 20
#define IP_TOTAL_LEN_OFS 16
#define IP_FRAG_OFS 20
#define IP_PROTO_OFS 23
#define IP_SRC_OFS 26
#define IP_DST_OFS 30
#define L4_OFS 34
#define ICMP_TYPE_OFS 34
#define ICMP_CSUM_OFS 36
#define ICMP_ID_OFS 38
#define ICMP_HLEN 8
#define UDP_HLEN 8
#define UDP_CSUM_OFS 40
#define TCP_HLEN 20

#define IPPROTO_ICMP_ 1
#define IPPROTO_TCP_ 6
#define IPPROTO_UDP_ 17
#define ICMP_ECHO_REPLY 0
#define ICMP_ECHO_REQUEST 8

/* ---------------------------------------------------------------------------------------- */
/* Counters (index N is the u32 at APF RAM offset ram_size - 4 * N)                         */
/* ---------------------------------------------------------------------------------------- */

enum {
    CNT_TIMER_RUNS = 7,          /* timer: timer runs that sent the ping request */
    CNT_TIMER_PING_REPLIES = 8,  /* timer: ping replies to the timer pings (dropped) */
    CNT_INJECTED_UDP = 9,        /* inject_rx: triggers that injected the UDP packet (dropped) */
    CNT_STANDBY_ALLOWED = 10,    /* standby: CPU off, TCP to standby_tcp_port (passed) */
    CNT_STANDBY_DROPPED = 11,    /* standby: CPU off, any other IPv4 packet (dropped) */
    CNT_MAX_USED = 11,
};

static const char *counter_name(int n) {
    switch (n) {
        case 2: return "TOTAL_PACKETS";
        case 3: return "PASSED_ALLOCATE_FAILURE";
        case 4: return "PASSED_TRANSMIT_FAILURE";
        case CNT_TIMER_RUNS: return "TIMER_RUNS";
        case CNT_TIMER_PING_REPLIES: return "TIMER_PING_REPLIES";
        case CNT_INJECTED_UDP: return "INJECTED_UDP";
        case CNT_STANDBY_ALLOWED: return "STANDBY_ALLOWED";
        case CNT_STANDBY_DROPPED: return "STANDBY_DROPPED";
        default: return NULL;
    }
}

/* ---------------------------------------------------------------------------------------- */
/* Config                                                                                   */
/* ---------------------------------------------------------------------------------------- */

struct config {
    uint8_t dut_mac[6];
    uint8_t sut_mac[6];
    uint32_t dut_ip; /* host byte order */
    uint32_t sut_ip;
    uint32_t apf_version;
    uint32_t ram_size;
    char dut_iface[32];
    char sut_iface[32];
    uint32_t standby_tcp_port;
    uint32_t other_tcp_port;
    uint32_t inject_ping_size;
    uint32_t inject_udp_port;
    char install_cmd[256];
    char read_cmd[256];
};

static void die(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fputs("error: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(2);
}

static bool parse_mac(const char *s, uint8_t mac[6]) {
    unsigned int b[6];
    char tail;
    if (sscanf(s, "%x:%x:%x:%x:%x:%x%c", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5], &tail) != 6) {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        if (b[i] > 0xff) return false;
        mac[i] = (uint8_t)b[i];
    }
    return true;
}

/* Parses a dotted IPv4 address into a host-order value (10.0.0.1 -> 0x0a000001). */
static bool parse_ipv4(const char *s, uint32_t *ip) {
    unsigned int b[4];
    char tail;
    if (sscanf(s, "%u.%u.%u.%u%c", &b[0], &b[1], &b[2], &b[3], &tail) != 4) return false;
    if (b[0] > 255 || b[1] > 255 || b[2] > 255 || b[3] > 255) return false;
    *ip = (b[0] << 24) | (b[1] << 16) | (b[2] << 8) | b[3];
    return true;
}

static bool parse_u32(const char *s, uint32_t *v) {
    char *end;
    errno = 0;
    unsigned long long x = strtoull(s, &end, 0);
    if (errno || end == s || *end || x > 0xFFFFFFFFull) return false;
    *v = (uint32_t)x;
    return true;
}

static void copy_str(char *dst, size_t cap, const char *src, const char *key) {
    if (strlen(src) >= cap) die("config: %s is too long", key);
    strcpy(dst, src);
}

static char *trim(char *s) {
    while (isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = '\0';
    return s;
}

static void load_config(const char *path, struct config *c) {
    memset(c, 0, sizeof(*c));
    strcpy(c->dut_iface, "wlan0");
    strcpy(c->sut_iface, "eth0");
    c->standby_tcp_port = 8010;
    c->other_tcp_port = 9000;
    c->inject_ping_size = 120;
    c->inject_udp_port = 5555;
    strcpy(c->install_cmd, "apf_tool {iface} write $(cat {hex_file})");
    strcpy(c->read_cmd, "apf_tool {iface} read");

    FILE *f = fopen(path, "r");
    if (!f) die("cannot open config %s: %s", path, strerror(errno));
    bool have_dut_mac = false, have_sut_mac = false, have_dut_ip = false, have_sut_ip = false;
    bool have_version = false, have_ram = false;
    char line[512];
    int lineno = 0;
    while (fgets(line, sizeof(line), f)) {
        lineno++;
        char *hash = strchr(line, '#');
        if (hash) *hash = '\0';
        char *s = trim(line);
        if (!*s) continue;
        char *eq = strchr(s, '=');
        if (!eq) die("%s:%d: expected key = value", path, lineno);
        *eq = '\0';
        char *key = trim(s);
        char *val = trim(eq + 1);
        bool ok = true;
        if (!strcmp(key, "dut_mac")) {
            ok = have_dut_mac = parse_mac(val, c->dut_mac);
        } else if (!strcmp(key, "sut_mac")) {
            ok = have_sut_mac = parse_mac(val, c->sut_mac);
        } else if (!strcmp(key, "dut_ip")) {
            ok = have_dut_ip = parse_ipv4(val, &c->dut_ip);
        } else if (!strcmp(key, "sut_ip")) {
            ok = have_sut_ip = parse_ipv4(val, &c->sut_ip);
        } else if (!strcmp(key, "apf_version")) {
            ok = have_version = parse_u32(val, &c->apf_version);
        } else if (!strcmp(key, "ram_size")) {
            ok = have_ram = parse_u32(val, &c->ram_size);
        } else if (!strcmp(key, "dut_iface")) {
            copy_str(c->dut_iface, sizeof(c->dut_iface), val, key);
        } else if (!strcmp(key, "sut_iface")) {
            copy_str(c->sut_iface, sizeof(c->sut_iface), val, key);
        } else if (!strcmp(key, "standby_tcp_port")) {
            ok = parse_u32(val, &c->standby_tcp_port) && c->standby_tcp_port >= 1 &&
                 c->standby_tcp_port <= 65535;
        } else if (!strcmp(key, "other_tcp_port")) {
            ok = parse_u32(val, &c->other_tcp_port) && c->other_tcp_port >= 1 &&
                 c->other_tcp_port <= 65535;
        } else if (!strcmp(key, "inject_ping_size")) {
            /* Linux ping -s; the IPv4 total length must fit in one 1500-byte frame. */
            ok = parse_u32(val, &c->inject_ping_size) && c->inject_ping_size >= 16 &&
                 c->inject_ping_size <= 1472 && c->inject_ping_size != 56;
        } else if (!strcmp(key, "inject_udp_port")) {
            ok = parse_u32(val, &c->inject_udp_port) && c->inject_udp_port >= 1 &&
                 c->inject_udp_port <= 65535;
        } else if (!strcmp(key, "install_cmd")) {
            copy_str(c->install_cmd, sizeof(c->install_cmd), val, key);
        } else if (!strcmp(key, "read_cmd")) {
            copy_str(c->read_cmd, sizeof(c->read_cmd), val, key);
        } else {
            die("%s:%d: unknown key '%s'", path, lineno, key);
        }
        if (!ok) die("%s:%d: bad value for %s: '%s'", path, lineno, key, val);
    }
    fclose(f);
    if (!have_dut_mac) die("config: dut_mac is required");
    if (!have_sut_mac) die("config: sut_mac is required");
    if (!have_dut_ip) die("config: dut_ip is required");
    if (!have_sut_ip) die("config: sut_ip is required");
    if (!have_version) die("config: apf_version is required (Version of 'apf_tool <iface> get_info')");
    if (!have_ram) die("config: ram_size is required (output of 'apf_tool <iface> get_ram_size')");
    if (c->apf_version <= APF_VERSION_61) {
        die("config: apf_version %u is not APFv8 (must be > %d)", c->apf_version, APF_VERSION_61);
    }
    /* 65504: apf_tool's 64 KiB netlink message must also fit clear.hex and its headers. */
    if (c->ram_size < 1024 || c->ram_size > 65504 || c->ram_size % 4) {
        die("config: ram_size %u must be a multiple of 4 in [1024, 65504]", c->ram_size);
    }
    if (c->standby_tcp_port == c->other_tcp_port) {
        die("config: standby_tcp_port and other_tcp_port must differ");
    }
    if ((c->dut_mac[0] & 1) || (c->sut_mac[0] & 1)) die("config: dut_mac/sut_mac must be unicast");
    if (c->dut_ip == c->sut_ip) die("config: dut_ip and sut_ip must differ");
}

/* ---------------------------------------------------------------------------------------- */
/* Byte helpers                                                                             */
/* ---------------------------------------------------------------------------------------- */

struct buf {
    uint8_t d[1600];
    size_t n;
};

static void put(struct buf *b, const void *p, size_t n) {
    if (b->n + n > sizeof(b->d)) die("internal: buffer overflow");
    memcpy(b->d + b->n, p, n);
    b->n += n;
}
static void put8(struct buf *b, uint32_t v) {
    uint8_t x = (uint8_t)v;
    put(b, &x, 1);
}
static void put16be(struct buf *b, uint32_t v) {
    put8(b, v >> 8);
    put8(b, v);
}
static void put32be(struct buf *b, uint32_t v) {
    put16be(b, v >> 16);
    put16be(b, v);
}
static void set16be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}
static uint32_t get16be(const uint8_t *p) { return ((uint32_t)p[0] << 8) | p[1]; }
static uint32_t get32be(const uint8_t *p) { return (get16be(p) << 16) | get16be(p + 2); }
static uint32_t get32le(const uint8_t *p) {
    return ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];
}

/* Internet checksum (RFC 1071) over data, starting from a partial sum. It adds big-endian
 * 16-bit words, so the result is in host order: store it with set16be(). */
static uint16_t inet_csum(uint32_t sum, const uint8_t *p, size_t n) {
    for (size_t i = 0; i + 1 < n; i += 2) sum += get16be(p + i);
    if (n & 1) sum += (uint32_t)p[n - 1] << 8;
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)~sum;
}

/* Writes the IPv4 header at IP_OFS (checksum 0: the interpreter fills it in on transmit). */
static void put_ipv4_header(struct buf *b, uint32_t total_len, uint32_t flags_frag,
                            uint32_t ttl, uint32_t proto, uint32_t src, uint32_t dst) {
    put8(b, 0x45);        /* version 4, IHL 5 */
    put8(b, 0);           /* TOS */
    put16be(b, total_len);
    put16be(b, 0);          /* identification */
    put16be(b, flags_frag);
    put8(b, ttl);
    put8(b, proto);
    put16be(b, 0);          /* header checksum */
    put32be(b, src);
    put32be(b, dst);
}

static void put_eth(struct buf *b, const uint8_t dst[6], const uint8_t src[6], uint32_t type) {
    put(b, dst, 6);
    put(b, src, 6);
    put16be(b, type);
}

/* ---------------------------------------------------------------------------------------- */
/* Test programs                                                                            */
/* ---------------------------------------------------------------------------------------- */

/* ICMP identifier and payload of the timer ping: unique, readable in tcpdump -X. */
#define TIMER_ICMP_ID 0xAF08
static const char TIMER_PAYLOAD[] = "APFv8-timer-ping!!"; /* 18 bytes, as in CTS */
/* UDP payload injected to the host by inject_rx (readable in the DUT listener). */
static const char INJECT_PAYLOAD[] = "APFv8 inject_rx OK\n";
#define INJECT_UDP_SRC_PORT 12345

#define TIMER_PAYLOAD_LEN (sizeof(TIMER_PAYLOAD) - 1)
#define INJECT_PAYLOAD_LEN (sizeof(INJECT_PAYLOAD) - 1)

/* The 60-byte unicast ICMPv4 echo request that each timer run sends to the SUT. */
static void build_timer_ping(const struct config *c, struct buf *b) {
    b->n = 0;
    put_eth(b, c->sut_mac, c->dut_mac, ETH_P_IP);
    put_ipv4_header(b, IP_HLEN + ICMP_HLEN + TIMER_PAYLOAD_LEN, 0, 64, IPPROTO_ICMP_, c->dut_ip,
                    c->sut_ip);
    put8(b, ICMP_ECHO_REQUEST);
    put8(b, 0);           /* code */
    put16be(b, 0);          /* checksum: filled in by the interpreter */
    put16be(b, TIMER_ICMP_ID);
    put16be(b, 0);          /* sequence number */
    put(b, TIMER_PAYLOAD, TIMER_PAYLOAD_LEN);
}

enum test_id { TEST_INJECT_RX, TEST_TIMER, TEST_STANDBY, NUM_TESTS }; /* run in this order */
static const char *const TEST_NAMES[NUM_TESTS] = {"inject_rx", "timer", "standby"};

struct program {
    uint8_t bytes[65536];
    size_t len;
};

/*
 * Passes the packet unless it is unfragmented IPv4 without options carrying proto. Needed
 * before reading L4 fields at fixed offsets.
 *
 * No program checks APF_INTERNAL_STATE_TIMER unless it uses the timer, like the CTS: in the
 * timer run that every install triggers, the first packet read is out of bounds, which
 * ends the run with PASS and sends nothing.
 */
static void pass_if_not_ipv4_proto(struct apf_generator *g, uint32_t proto) {
    apf_gen_add_ldh(g, APF_REG_R0, ETH_TYPE_OFS);
    apf_gen_add_jne(g, ETH_P_IP, APF_LABEL_PASS);
    apf_gen_add_ldb(g, APF_REG_R0, IP_OFS);
    apf_gen_add_jne(g, 0x45, APF_LABEL_PASS);
    apf_gen_add_ldh(g, APF_REG_R0, IP_FRAG_OFS);
    apf_gen_add_jset(g, 0x3FFF, APF_LABEL_PASS); /* MF flag or fragment offset */
    apf_gen_add_ldb(g, APF_REG_R0, IP_PROTO_OFS);
    apf_gen_add_jne(g, proto, APF_LABEL_PASS);
}

/*
 * timer: mirrors ApfIntegrationTest#testTimer.
 *   if timer run (also right after install):
 *     arm the timer to run again in [1 s, 1.0625 s]
 *     send the unicast ping request to the SUT, count TIMER_RUNS, pass
 *   else if ICMPv4 echo reply with the timer ping's ICMP id:
 *     count TIMER_PING_REPLIES, drop. This counts the round trip without a ping socket on
 *     the DUT, and keeps the replies from waking the host while its CPU is off.
 *   else pass
 */
static void gen_timer(const struct config *c, struct apf_generator *g) {
    struct buf ping;
    build_timer_ping(c, &ping);
    apf_label not_timer = apf_gen_alloc_label(g);

    apf_gen_add_ldm(g, APF_REG_R0, APF_MEM_INTERNAL_STATE);
    apf_gen_add_jnset(g, APF_INTERNAL_STATE_TIMER, not_timer);
    /* Arm the timer first: a failed allocate or transmit ends the run. */
    apf_gen_add_settimer(g, APF_TICKS_PER_SECOND, APF_TICKS_PER_SECOND / 16);
    apf_gen_add_allocate(g, (uint16_t)ping.n);
    apf_gen_add_data_copy(g, ping.d, ping.n);
    apf_gen_add_transmit_l4(g, IP_OFS, ICMP_CSUM_OFS, ICMP_TYPE_OFS, 0, false);
    apf_gen_add_cnt_and_pass(g, CNT_TIMER_RUNS);

    apf_gen_define_label(g, not_timer);
    pass_if_not_ipv4_proto(g, IPPROTO_ICMP_);
    apf_gen_add_ldb(g, APF_REG_R0, ICMP_TYPE_OFS);
    apf_gen_add_jne(g, ICMP_ECHO_REPLY, APF_LABEL_PASS);
    apf_gen_add_ldh(g, APF_REG_R0, ICMP_ID_OFS);
    apf_gen_add_jne(g, TIMER_ICMP_ID, APF_LABEL_PASS);
    apf_gen_add_cnt_and_drop(g, CNT_TIMER_PING_REPLIES);
}

/*
 * inject_rx: mirrors ApfIntegrationTest#testInjectPacketToHostV4.
 *   if the packet is the trigger (ICMPv4 echo request with IPv4 total length
 *   20 + 8 + inject_ping_size, i.e. "ping -s <inject_ping_size>" from the SUT; the size
 *   plays the role of the CTS ping payload):
 *     inject UDP <trigger src>:12345 -> <trigger dst>:inject_udp_port into the host,
 *     count INJECTED_UDP, drop
 *   else pass
 */
static void gen_inject_rx(const struct config *c, struct apf_generator *g) {
    const uint32_t udp_len = UDP_HLEN + INJECT_PAYLOAD_LEN;
    const uint32_t ip_total_len = IP_HLEN + udp_len;

    pass_if_not_ipv4_proto(g, IPPROTO_ICMP_);
    apf_gen_add_ldb(g, APF_REG_R0, ICMP_TYPE_OFS);
    apf_gen_add_jne(g, ICMP_ECHO_REQUEST, APF_LABEL_PASS);
    apf_gen_add_ldh(g, APF_REG_R0, IP_TOTAL_LEN_OFS);
    apf_gen_add_jne(g, IP_HLEN + ICMP_HLEN + c->inject_ping_size, APF_LABEL_PASS);

    apf_gen_add_allocate_rx(g, (uint16_t)(ETH_HLEN + ip_total_len));
    /* Ethernet header: dst MAC (ours), src MAC and EtherType of the trigger. */
    apf_gen_add_pktcopy(g, 0, ETH_HLEN);
    apf_gen_add_write_u8(g, 0x45);           /* version 4, IHL 5 */
    apf_gen_add_write_u8(g, 0);              /* TOS */
    apf_gen_add_write_u16(g, (uint16_t)ip_total_len);
    apf_gen_add_write_u32(g, 0);             /* identification, flags, fragment offset */
    apf_gen_add_write_u32(g, (64u << 24) | (IPPROTO_UDP_ << 16)); /* TTL, UDP, checksum 0 */
    apf_gen_add_pktcopy(g, IP_SRC_OFS, 4);   /* src: the SUT */
    apf_gen_add_pktcopy(g, IP_DST_OFS, 4);   /* dst: us */
    apf_gen_add_write_u16(g, INJECT_UDP_SRC_PORT);
    apf_gen_add_write_u16(g, (uint16_t)c->inject_udp_port);
    apf_gen_add_write_u16(g, (uint16_t)udp_len);
    apf_gen_add_write_u16(g, 0);             /* checksum: filled in by transmit */
    apf_gen_add_data_copy(g, (const uint8_t *)INJECT_PAYLOAD, INJECT_PAYLOAD_LEN);
    apf_gen_add_transmit_l4(g, IP_OFS, UDP_CSUM_OFS, IP_SRC_OFS,
                            (uint16_t)(IPPROTO_UDP_ + udp_len), true);
    apf_gen_add_cnt_and_drop(g, CNT_INJECTED_UDP);
}

/*
 * standby: CPU state test, the IPv4 part of ApfFilter's low power standby filter with one
 * allowlisted local TCP port (like a Cast receiver registering port 8010).
 *   host CPU on (APF_INTERNAL_STATE_SUSPENDED clear)  -> pass everything
 *   host CPU off:
 *     not IPv4 (e.g. ARP)                            -> pass
 *     TCP to standby_tcp_port                        -> count STANDBY_ALLOWED, pass
 *     any other IPv4 packet                          -> count STANDBY_DROPPED, drop
 */
static void gen_standby(const struct config *c, struct apf_generator *g) {
    apf_gen_add_ldm(g, APF_REG_R0, APF_MEM_INTERNAL_STATE);
    apf_gen_add_jnset(g, APF_INTERNAL_STATE_SUSPENDED, APF_LABEL_PASS);
    apf_gen_add_ldh(g, APF_REG_R0, ETH_TYPE_OFS);
    apf_gen_add_jne(g, ETH_P_IP, APF_LABEL_PASS);
    apf_gen_add_ldb(g, APF_REG_R0, IP_PROTO_OFS);
    apf_gen_add_jne(g, IPPROTO_TCP_, apf_gen_cnt_drop_label(CNT_STANDBY_DROPPED));
    /* TCP dst port = packet[14 + IPv4 header length + 2], as in ApfFilter. */
    apf_gen_add_ldm(g, APF_REG_R1, APF_MEM_IPV4_HEADER_SIZE);
    apf_gen_add_ldhx(g, APF_REG_R0, ETH_HLEN + 2);
    apf_gen_add_jeq(g, c->standby_tcp_port, apf_gen_cnt_pass_label(CNT_STANDBY_ALLOWED));
    apf_gen_add_cnt_and_drop(g, CNT_STANDBY_DROPPED);
}

static void generate(const struct config *c, enum test_id t, struct program *p) {
    struct apf_generator *g = apf_generator_alloc(c->apf_version, c->ram_size);
    if (!g) die("apf_generator_alloc(%u, %u) failed", c->apf_version, c->ram_size);
    switch (t) {
        case TEST_TIMER: gen_timer(c, g); break;
        case TEST_INJECT_RX: gen_inject_rx(c, g); break;
        case TEST_STANDBY: gen_standby(c, g); break;
        default: die("internal: bad test");
    }
    size_t insn = 0;
    if (apf_gen_generate(g, p->bytes, sizeof(p->bytes), &p->len) != 0) {
        enum apf_gen_err err = apf_gen_get_error(g, &insn);
        die("%s: generator error %d at instruction %zu (does the program fit in ram_size %u?)",
            TEST_NAMES[t], (int)err, insn, c->ram_size);
    }
    apf_generator_free(g);
}

/* ---------------------------------------------------------------------------------------- */
/* gen: write program hex + step-by-step instructions                                       */
/* ---------------------------------------------------------------------------------------- */

/* Formats a host-order IPv4 value as a dotted string. */
static void fmt_ip(uint32_t ip, char out[16]) {
    snprintf(out, 16, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
}

static void fmt_mac(const uint8_t m[6], char out[18]) {
    snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
}

/* Expands {iface} and {hex_file} in a command template. */
static void expand_cmd(const char *tmpl, const char *iface, const char *hex_file, char *out,
                       size_t cap) {
    size_t n = 0;
    for (const char *p = tmpl; *p;) {
        const char *val = NULL;
        size_t skip = 1;
        if (!strncmp(p, "{iface}", 7)) {
            val = iface;
            skip = 7;
        } else if (!strncmp(p, "{hex_file}", 10)) {
            val = hex_file;
            skip = 10;
        }
        if (val) {
            size_t l = strlen(val);
            if (n + l >= cap) die("command too long");
            memcpy(out + n, val, l);
            n += l;
        } else {
            if (n + 1 >= cap) die("command too long");
            out[n++] = *p;
        }
        p += skip;
    }
    out[n] = '\0';
}

static void write_hex_file(const char *path, const uint8_t *d, size_t n) {
    FILE *f = fopen(path, "w");
    if (!f) die("cannot write %s: %s", path, strerror(errno));
    for (size_t i = 0; i < n; i++) fprintf(f, "%02x", d[i]);
    fputc('\n', f);
    if (fclose(f)) die("cannot write %s", path);
}

static void print_disasm(FILE *f, const struct program *p) {
    uint32_t pc = 0;
    while (pc < p->len) {
        disas_ret r = apf_disassemble(p->bytes, (uint32_t)p->len, &pc, true);
        fprintf(f, "  %s%s\n", r.prefix, r.content);
    }
}

static void write_steps(FILE *f, const struct config *c, enum test_id t, const char *dir,
                        const struct program *p) {
    char dut_ip[16], sut_ip[16], dut_mac[18], sut_mac[18];
    fmt_ip(c->dut_ip, dut_ip);
    fmt_ip(c->sut_ip, sut_ip);
    fmt_mac(c->dut_mac, dut_mac);
    fmt_mac(c->sut_mac, sut_mac);
    char hex_file[512], clear_file[512], stop_file[512], install[1024], clear[1024], stop[1024];
    char read[1024];
    snprintf(hex_file, sizeof(hex_file), "%s/%s.hex", dir, TEST_NAMES[t]);
    snprintf(clear_file, sizeof(clear_file), "%s/clear.hex", dir);
    snprintf(stop_file, sizeof(stop_file), "%s/stop.hex", dir);
    expand_cmd(c->install_cmd, c->dut_iface, hex_file, install, sizeof(install));
    expand_cmd(c->install_cmd, c->dut_iface, clear_file, clear, sizeof(clear));
    expand_cmd(c->install_cmd, c->dut_iface, stop_file, stop, sizeof(stop));
    expand_cmd(c->read_cmd, c->dut_iface, "", read, sizeof(read));

    fprintf(f, "%s test    (read README.md first)\n", TEST_NAMES[t]);
    fprintf(f, "DUT %s %s %s    SUT %s %s %s    program %s (%zu bytes)\n\n", dut_ip,
            dut_mac, c->dut_iface, sut_ip, sut_mac, c->sut_iface, hex_file, p->len);
    char read_steps[1400];
    snprintf(read_steps, sizeof(read_steps),
             "   [DUT] %s > ram.txt      (then copy ram.txt to the SUT)\n"
             "   [SUT] ./apf_fw_test decode ram.txt\n",
             read);

    /* Steps shared by the two tests that put the DUT host to sleep. */
    char sleep_prep[512], cleanup_sut[256];
    snprintf(sleep_prep, sizeof(sleep_prep),
             "   [SUT] sudo systemctl stop avahi-daemon.socket avahi-daemon   (if installed)\n"
             "   [SUT] sudo ip neigh replace %s lladdr %s dev %s nud permanent\n"
             "   This keeps mDNS and ARP traffic from waking the sleeping DUT host.\n",
             dut_ip, dut_mac, c->sut_iface);
    snprintf(cleanup_sut, sizeof(cleanup_sut),
             "   [SUT] sudo ip neigh del %s dev %s\n"
             "   [SUT] sudo systemctl start avahi-daemon.socket   (if you stopped it)\n",
             dut_ip, c->sut_iface);

    switch (t) {
        case TEST_TIMER:
            fprintf(f,
                "What the program does\n"
                "  On install, and then every 1 s (a timer run: no packet needed):\n"
                "    send ICMP echo request %s -> %s (ICMP id %u), count TIMER_RUNS\n"
                "  On an ICMP echo reply with id %u:\n"
                "    count TIMER_PING_REPLIES, drop it (so it cannot wake the host)\n"
                "  Anything else: pass\n\n",
                dut_ip, sut_ip, TIMER_ICMP_ID, TIMER_ICMP_ID);
            fprintf(f,
                "Steps\n"
                "1. Prepare the SUT\n"
                "%s\n"
                "2. Start the capture and leave it running\n"
                "   [SUT, terminal 1] sudo tcpdump -l -ni %s -tt 'icmp and host %s' | tee tcpdump.txt\n\n"
                "3. Install\n"
                "   [DUT] %s\n"
                "   [DUT] %s\n"
                "   Watch tcpdump for 10 s.\n"
                "   PASS: the first echo request shows up as soon as the install command returns\n"
                "   (within 1 s), then one every 0.9 to 1.2 s (see the -tt time stamps), each\n"
                "   followed by an echo reply.\n\n"
                "4. CPU off: suspend the DUT host for 30 s, then wake it\n"
                "   PASS: the host stays asleep for the 30 s, and tcpdump keeps showing an\n"
                "   echo request every 0.9 to 1.2 s during that time.\n\n"
                "5. Stop the timer (stop.hex keeps the counters)\n"
                "   [DUT] %s\n"
                "   Wait 3 s. PASS: no new echo request. Then stop tcpdump with Ctrl-C.\n\n"
                "6. Compare the counters with the capture\n"
                "   [SUT] grep -c 'echo request, id %u' tcpdump.txt\n"
                "   [SUT] grep -c 'echo reply, id %u' tcpdump.txt\n"
                "%s"
                "   PASS: TIMER_RUNS = the request count, TIMER_PING_REPLIES = the reply count.\n"

                "   If they differ, look for lost frames in tcpdump.txt and run the test again.\n"
                "   If they differ again, FAIL.\n\n"
                "7. Clean up\n"
                "   [DUT] %s\n"
                "%s\n",
                sleep_prep, c->sut_iface, dut_ip, clear, install, stop, TIMER_ICMP_ID,
                TIMER_ICMP_ID, read_steps, clear, cleanup_sut);
            fprintf(f,
                "If it fails\n"
                "  No echo request: check sut_mac in your config ('ip neigh' on the DUT). If it is\n"
                "    right, the firmware does not run the program on install.\n"
                "  Only one echo request: the firmware does not arm the timer (apf_set_timer()).\n"
                "  Requests stop while the host sleeps: the timer or Wi-Fi stops during suspend.\n"
                "  The replies wake the host: the firmware passed packets the program dropped.\n"
                "  Requests go on after stop.hex: installing a program did not cancel the timer.\n");
            break;
        case TEST_INJECT_RX:
            fprintf(f,
                "What the program does\n"
                "  On an ICMP echo request with %u data bytes (\"ping -s %u\"):\n"
                "    drop it, build the UDP packet <sender>:%d -> %s:%u \"APFv8 inject_rx OK\",\n"
                "    give it to the DUT host as a received packet (it is never sent on air),\n"
                "    count INJECTED_UDP\n"
                "  Anything else: pass\n\n",
                c->inject_ping_size, c->inject_ping_size, INJECT_UDP_SRC_PORT, dut_ip,
                c->inject_udp_port);
            fprintf(f,
                "Steps\n"
                "1. Install\n"
                "   [DUT] %s\n"
                "   [DUT] %s\n\n"
                "2. Start a UDP listener and leave it running\n"
                "   [DUT, terminal 2] nc -4 -u -l %u     (Android: nc -u -l -p %u; or: socat -u UDP4-RECV:%u -)\n\n"
                "3. Send the trigger\n"
                "   [SUT] ping -c 3 -W 1 -s %u %s\n"
                "   PASS: ping shows \"100%% packet loss\", and the listener prints\n"
                "   \"APFv8 inject_rx OK\" 3 times.\n\n"
                "4. Check that other pings are not touched\n"
                "   [SUT] ping -c 3 -W 1 %s\n"
                "   PASS: ping shows \"0%% packet loss\", and the listener prints nothing new.\n\n"
                "5. Read the counters\n"
                "%s"
                "   PASS: INJECTED_UDP = 3.\n\n"
                "6. Clean up\n"
                "   Stop the listener with Ctrl-C.\n"
                "   [DUT] %s\n\n",
                clear, install, c->inject_udp_port, c->inject_udp_port, c->inject_udp_port,
                c->inject_ping_size, dut_ip, dut_ip, read_steps, clear);
            fprintf(f,
                "If it fails\n"
                "  Step 4 fails too: the SUT cannot reach the DUT. Fix the setup first.\n"
                "  Step 3 gets replies: the program is not installed, or inject_ping_size is wrong.\n"
                "  INJECTED_UDP = 3 but the listener printed nothing: the firmware did not give\n"
                "    the packet to the host (apf_transmit_rx_buffer()), or a firewall blocks UDP %u.\n",
                c->inject_udp_port);
            break;
        case TEST_STANDBY:
            fprintf(f,
                "What the program does\n"
                "  Host awake: pass everything.\n"
                "  Host asleep (the firmware called apf_suspend()):\n"
                "    TCP to port %u: pass (this wakes the host), count STANDBY_ALLOWED\n"
                "    any other IPv4 packet: drop, count STANDBY_DROPPED\n"
                "    other packets (ARP, IPv6): pass\n\n"
                "How to read nc: \"succeeded\" or \"Connection refused\" means the DUT host got\n"
                "the packet and answered (no server is needed). \"timed out\" means no answer\n"
                "came; the counters confirm that APF dropped the packet.\n\n",
                c->standby_tcp_port);
            fprintf(f,
                "Steps\n"
                "1. Prepare the SUT\n"
                "%s\n"
                "2. Install\n"
                "   [DUT] %s\n"
                "   [DUT] %s\n\n"
                "3. Host awake\n"
                "   [SUT] ping -c 3 -W 1 %s\n"
                "   [SUT] nc -nvz -w 3 %s %u\n"
                "   [SUT] nc -nvz -w 3 %s %u\n"
                "   PASS: \"0%% packet loss\", and both nc get an answer.\n\n"
                "4. Suspend the DUT host. Wait until it is asleep.\n\n"
                "5. Host asleep\n"
                "   [SUT] ping -c 3 -W 1 %s\n"
                "   [SUT] nc -nvz -w 3 %s %u\n"
                "   PASS: \"100%% packet loss\", nc times out, and the host is still asleep.\n"
                "   [SUT] nc -nvz -w 15 %s %u\n"
                "   PASS: nc gets an answer, and this is what woke the host up.\n\n"
                "6. Host awake again (the firmware must call apf_resume() on wake)\n"
                "   [SUT] nc -nvz -w 3 %s %u\n"
                "   PASS: nc gets an answer.\n\n"
                "7. Read the counters\n"
                "%s"
                "   PASS: STANDBY_DROPPED >= 4 (3 pings and at least 1 TCP try; TCP retries\n"
                "   add more) and STANDBY_ALLOWED >= 1.\n"
                "   Example: STANDBY_DROPPED 6, STANDBY_ALLOWED 1.\n\n"
                "8. Clean up\n"
                "   [DUT] %s\n"
                "%s\n",
                sleep_prep, clear, install, dut_ip, dut_ip, c->other_tcp_port, dut_ip,
                c->standby_tcp_port, dut_ip, dut_ip, c->other_tcp_port, dut_ip,
                c->standby_tcp_port, dut_ip, c->other_tcp_port, read_steps, clear, cleanup_sut);
            fprintf(f,
                "If it fails\n"
                "  Both counters are 0: the firmware did not call apf_suspend() when the host\n"
                "    went to sleep, or something replaced the program.\n"
                "  Step 6 times out: the firmware did not call apf_resume() when the host woke.\n"
                "  The host woke up before the port %u check: check the wake reason. If the ping\n"
                "    or TCP %u woke it, FAIL. If other traffic woke it, quiet the network and\n"
                "    run the test again.\n",
                c->standby_tcp_port, c->other_tcp_port);
            break;
        default:
            break;
    }
}

static int cmd_gen(const struct config *c, const char *dir) {
    if (mkdir(dir, 0755) && errno != EEXIST) die("cannot create %s: %s", dir, strerror(errno));
    char path[1100];
    uint8_t *zeros = calloc(1, c->ram_size);
    if (!zeros) die("out of memory");
    snprintf(path, sizeof(path), "%s/clear.hex", dir);
    write_hex_file(path, zeros, c->ram_size);
    free(zeros);
    printf("wrote %s/clear.hex   all-zero program: passes everything, resets the counters\n", dir);
    static const uint8_t stop_prog[1] = {0}; /* PASS; installing it keeps the counters */
    snprintf(path, sizeof(path), "%s/stop.hex", dir);
    write_hex_file(path, stop_prog, sizeof(stop_prog));
    printf("wrote %s/stop.hex    1-byte program: passes everything, keeps the counters\n", dir);
    char debug_dir[512];
    snprintf(debug_dir, sizeof(debug_dir), "%s/debug", dir);
    if (mkdir(debug_dir, 0755) && errno != EEXIST) {
        die("cannot create %s: %s", debug_dir, strerror(errno));
    }

    for (int t = 0; t < NUM_TESTS; t++) {
        static struct program p;
        generate(c, (enum test_id)t, &p);
        snprintf(path, sizeof(path), "%s/%s.hex", dir, TEST_NAMES[t]);
        write_hex_file(path, p.bytes, p.len);
        snprintf(path, sizeof(path), "%s/%s.steps.txt", dir, TEST_NAMES[t]);
        FILE *f = fopen(path, "w");
        if (!f) die("cannot write %s: %s", path, strerror(errno));
        write_steps(f, c, (enum test_id)t, dir, &p);
        if (fclose(f)) die("cannot write %s", path);
        snprintf(path, sizeof(path), "%s/%s.disasm.txt", debug_dir, TEST_NAMES[t]);
        f = fopen(path, "w");
        if (!f) die("cannot write %s: %s", path, strerror(errno));
        print_disasm(f, &p);
        if (fclose(f)) die("cannot write %s", path);
        printf("wrote %s/%s.hex %*s %3zu-byte test program, steps in %s/%s.steps.txt\n", dir,
               TEST_NAMES[t], (int)(9 - strlen(TEST_NAMES[t])), "", p.len, dir, TEST_NAMES[t]);
    }
    printf("wrote %s/debug/      disassembly of each program (only for firmware debugging)\n"
           "Next: copy %s/ to the DUT, then follow %s/inject_rx.steps.txt, %s/timer.steps.txt\n"
           "and %s/standby.steps.txt in this order.\n",
           dir, dir, dir, dir, dir);
    return 0;
}

/* ---------------------------------------------------------------------------------------- */
/* decode: counters from an APF RAM dump                                                    */
/* ---------------------------------------------------------------------------------------- */

static int hexval(int ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

/* Prints the counters; the endianness marker (counter 1) tells the byte order. */
static int decode_ram(const uint8_t *ram, size_t len, FILE *out) {
    if (len < 4 * CNT_MAX_USED) {
        fprintf(out, "RAM dump too short (%zu bytes)\n", len);
        return 1;
    }
    const uint8_t *m = ram + len - 4;
    bool le;
    if (get32be(m) == 0x12345678) {
        le = false;
    } else if (get32le(m) == 0x12345678) {
        le = true;
    } else {
        fprintf(out, "ENDIANNESS counter is %02x%02x%02x%02x, not 0x12345678: no program ran\n"
                     "since the RAM was cleared, or the dump is not the whole RAM.\n",
                m[0], m[1], m[2], m[3]);
        return 1;
    }
    fprintf(out, "Counters (%zu-byte RAM dump):\n", len);
    static const int shown[] = {2, 3, 4, CNT_TIMER_RUNS, CNT_TIMER_PING_REPLIES,
                                CNT_INJECTED_UDP, CNT_STANDBY_ALLOWED, CNT_STANDBY_DROPPED};
    for (size_t i = 0; i < sizeof(shown) / sizeof(shown[0]); i++) {
        const int n = shown[i];
        const uint8_t *q = ram + len - 4 * (size_t)n;
        uint32_t v = le ? get32le(q) : get32be(q);
        fprintf(out, "  %-24s %u\n", counter_name(n), v);
    }
    return 0;
}

/* Returns the RAM bytes in the longest run of hex digits in text (e.g. the data line of
 * 'apf_tool <if> read'), or NULL. */
static uint8_t *parse_hex_dump(const char *text, size_t n, size_t *out_len) {
    size_t best_start = 0, best_len = 0, run_start = 0;
    for (size_t i = 0; i <= n; i++) {
        if (i < n && hexval((unsigned char)text[i]) >= 0) continue;
        if (i - run_start > best_len) {
            best_start = run_start;
            best_len = i - run_start;
        }
        run_start = i + 1;
    }
    if (best_len < 2 || best_len % 2) return NULL;
    size_t len = best_len / 2;
    uint8_t *ram = malloc(len);
    if (!ram) die("out of memory");
    for (size_t i = 0; i < len; i++) {
        ram[i] = (uint8_t)(hexval((unsigned char)text[best_start + 2 * i]) << 4 |
                           hexval((unsigned char)text[best_start + 2 * i + 1]));
    }
    *out_len = len;
    return ram;
}

static int cmd_decode(const char *path) {
    FILE *f = strcmp(path, "-") ? fopen(path, "r") : stdin;
    if (!f) die("cannot open %s: %s", path, strerror(errno));
    size_t cap = 1 << 20, n = 0, len = 0;
    char *text = malloc(cap);
    if (!text) die("out of memory");
    int ch;
    while ((ch = fgetc(f)) != EOF && n < cap) text[n++] = (char)ch;
    if (f != stdin) fclose(f);
    uint8_t *ram = parse_hex_dump(text, n, &len);
    if (!ram) die("no even-length hex string found in %s", path);
    int ret = decode_ram(ram, len, stdout);
    free(ram);
    free(text);
    return ret;
}

/* ---------------------------------------------------------------------------------------- */
/* selftest: run the programs on the reference interpreter                                 */
/* ---------------------------------------------------------------------------------------- */

static int g_failures;
static const struct config *g_cfg;

#define EXPECT(cond, ...)                                              \
    do {                                                               \
        if (!(cond)) {                                                 \
            g_failures++;                                              \
            printf("    FAIL (line %d): %s: ", __LINE__, #cond);       \
            printf(__VA_ARGS__);                                       \
            printf("\n");                                              \
        }                                                              \
    } while (0)

/* Reads counter n in native byte order. The RAM size is what apf_enable() allocated (the
 * config value rounded up to the host's allocation granularity). */
static uint32_t counter(int n) {
    static uint8_t ram[65536];
    const uint32_t ram_size = refsim_ram_size();
    if (refsim_read_ram(ram, ram_size)) die("apf_read failed");
    uint32_t v;
    memcpy(&v, ram + ram_size - 4 * (size_t)n, 4);
    return v;
}

static void start_and_install(const struct program *p) {
    if (refsim_start(g_cfg->ram_size)) die("apf_enable(%u) failed", g_cfg->ram_size);
    if (refsim_install(p->bytes, (uint32_t)p->len)) die("apf_write(-1) failed");
}

/* Checks that the IPv4 header checksum and the L4 checksum of a packet are valid. */
static bool checksums_ok(const uint8_t *pkt, size_t len) {
    if (len < L4_OFS || inet_csum(0, pkt + IP_OFS, IP_HLEN) != 0) return false;
    size_t total_len = get16be(pkt + IP_TOTAL_LEN_OFS);
    if (total_len < IP_HLEN || total_len > len - IP_OFS) return false;
    size_t l4_len = total_len - IP_HLEN;
    const uint8_t proto = pkt[IP_PROTO_OFS];
    if (l4_len < (proto == IPPROTO_TCP_ ? 20u : 8u)) return false;
    if (proto == IPPROTO_ICMP_) return inet_csum(0, pkt + L4_OFS, l4_len) == 0;
    /* A UDP checksum of 0 means "none"; transmitters must send 0xFFFF instead. */
    if (proto == IPPROTO_UDP_ && get16be(pkt + UDP_CSUM_OFS) == 0) return false;
    /* TCP/UDP: pseudo header (addresses, protocol, length) + L4 segment. */
    uint32_t sum = proto + (uint32_t)l4_len;
    return inet_csum(sum, pkt + IP_SRC_OFS, 8 + l4_len) == 0;
}

/* Expected packet with the checksums the interpreter fills in (any old values are replaced). */
static void fill_checksums(uint8_t *pkt) {
    size_t l4_len = get16be(pkt + IP_TOTAL_LEN_OFS) - IP_HLEN;
    set16be(pkt + IP_OFS + 10, 0);
    if (pkt[IP_PROTO_OFS] == IPPROTO_ICMP_) {
        set16be(pkt + ICMP_CSUM_OFS, 0);
        set16be(pkt + ICMP_CSUM_OFS, inet_csum(0, pkt + L4_OFS, l4_len));
    } else if (pkt[IP_PROTO_OFS] == IPPROTO_TCP_) {
        set16be(pkt + L4_OFS + 16, 0);
        set16be(pkt + L4_OFS + 16, inet_csum(IPPROTO_TCP_ + (uint32_t)l4_len, pkt + IP_SRC_OFS,
                                           8 + l4_len));
    } else {
        set16be(pkt + UDP_CSUM_OFS, 0);
        uint16_t c = inet_csum(IPPROTO_UDP_ + (uint32_t)l4_len, pkt + IP_SRC_OFS, 8 + l4_len);
        set16be(pkt + UDP_CSUM_OFS, c ? c : 0xFFFF);
    }
    set16be(pkt + IP_OFS + 10, inet_csum(0, pkt + IP_OFS, IP_HLEN));
}

/* Ethernet + IPv4 header for a packet from src to dst; returns the IPv4 header offset. */
static void eth_ipv4(struct buf *b, const uint8_t dmac[6], const uint8_t smac[6], uint32_t proto,
                     uint32_t l4_len, uint32_t src, uint32_t dst) {
    b->n = 0;
    put_eth(b, dmac, smac, ETH_P_IP);
    put_ipv4_header(b, IP_HLEN + l4_len, 0, 64, proto, src, dst);
}

static void icmp_pkt(struct buf *b, uint32_t type, uint32_t src, uint32_t dst, uint32_t id,
                     const void *payload, size_t payload_len) {
    eth_ipv4(b, g_cfg->dut_mac, g_cfg->sut_mac, IPPROTO_ICMP_, ICMP_HLEN + payload_len, src, dst);
    put8(b, type);
    put8(b, 0);
    put16be(b, 0);
    put16be(b, id);
    put16be(b, 1);
    put(b, payload, payload_len);
    fill_checksums(b->d);
}

/* TCP SYN from the SUT to dport. With options, the IPv4 header has 4 option bytes (IHL 6). */
static void tcp_syn_opt(struct buf *b, uint32_t dport, bool ipv4_options) {
    const uint32_t opt_len = ipv4_options ? 4 : 0;
    eth_ipv4(b, g_cfg->dut_mac, g_cfg->sut_mac, IPPROTO_TCP_, opt_len + TCP_HLEN, g_cfg->sut_ip,
             g_cfg->dut_ip);
    if (ipv4_options) {
        b->d[IP_OFS] = 0x46;
        put32be(b, 0x01010100); /* NOP, NOP, NOP, end of options */
    }
    const size_t tcp_ofs = b->n;
    put16be(b, 40000);   /* src port */
    put16be(b, dport);
    put32be(b, 1);       /* seq */
    put32be(b, 0);       /* ack */
    put16be(b, 0x5002);  /* data offset 5, SYN */
    put16be(b, 65535);   /* window */
    put16be(b, 0);       /* checksum */
    put16be(b, 0);       /* urgent */
    if (ipv4_options) {
        /* fill_checksums() assumes IHL 5; compute these two by hand. */
        set16be(b->d + IP_OFS + 10, inet_csum(0, b->d + IP_OFS, IP_HLEN + opt_len));
        uint32_t sum = IPPROTO_TCP_ + TCP_HLEN;
        for (int i = 0; i < 8; i += 2) sum += get16be(b->d + IP_SRC_OFS + i);
        set16be(b->d + tcp_ofs + 16, inet_csum(sum, b->d + tcp_ofs, TCP_HLEN));
    } else {
        fill_checksums(b->d);
    }
}

static void tcp_syn(struct buf *b, uint32_t dport) { tcp_syn_opt(b, dport, false); }

static void udp_pkt(struct buf *b, const uint8_t dmac[6], uint32_t dst, uint32_t sport,
                    uint32_t dport, const uint8_t *payload, size_t payload_len) {
    eth_ipv4(b, dmac, g_cfg->sut_mac, IPPROTO_UDP_, UDP_HLEN + payload_len, g_cfg->sut_ip, dst);
    put16be(b, sport);
    put16be(b, dport);
    put16be(b, UDP_HLEN + payload_len);
    put16be(b, 0);
    put(b, payload, payload_len);
    fill_checksums(b->d);
}

static void arp_request(struct buf *b) {
    static const uint8_t bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    b->n = 0;
    put_eth(b, bcast, g_cfg->sut_mac, ETH_P_ARP);
    put16be(b, 1); put16be(b, ETH_P_IP); put8(b, 6); put8(b, 4); put16be(b, 1);
    put(b, g_cfg->sut_mac, 6); put32be(b, g_cfg->sut_ip);
    put(b, (const uint8_t[6]){0}, 6); put32be(b, g_cfg->dut_ip);
}

static struct refsim_pkt g_pkts[REFSIM_MAX_PKTS];

/* Runs a packet and checks the verdict (0 = drop, 1 = pass) and how many packets it sent. */
static int run_expect(const char *what, const struct buf *pkt, int verdict, int sent) {
    int v = refsim_run_packet(pkt->d, (uint32_t)pkt->n);
    int n = refsim_take_packets(g_pkts, REFSIM_MAX_PKTS);
    EXPECT(v == verdict, "%s: verdict %d, want %d (0 = drop, 1 = pass)", what, v, verdict);
    EXPECT(n == sent, "%s: sent %d packets, want %d", what, n, sent);
    return n;
}

/* A packet the program acts on, changed so that it must pass untouched instead: IPv4 options,
 * first fragment, another EtherType, or another IP protocol. Covers the header checks. */
static void expect_variants_pass(const char *what, const struct buf *base) {
    char name[128];
    for (int v = 0; v < 4; v++) {
        struct buf pkt = *base;
        const char *how;
        switch (v) {
            case 0: how = "IPv4 options"; pkt.d[IP_OFS] = 0x46; break;
            case 1: how = "first fragment"; set16be(pkt.d + IP_FRAG_OFS, 0x2000); break;
            case 2: how = "EtherType IPv6"; set16be(pkt.d + ETH_TYPE_OFS, 0x86DD); break;
            default: how = "IP protocol UDP"; pkt.d[IP_PROTO_OFS] = IPPROTO_UDP_; break;
        }
        snprintf(name, sizeof(name), "%s with %s", what, how);
        run_expect(name, &pkt, 1, 0);
    }
}

static void test_timer(const struct program *p) {
    const struct config *c = g_cfg;
    struct buf expect, pkt;
    build_timer_ping(c, &expect);
    fill_checksums(expect.d);

    /* Install: one timer run right away sends the ping and arms SETTIMER(1 s, 1/16 s). */
    start_and_install(p);
    refsim_run_due_timers();
    int n = refsim_take_packets(g_pkts, REFSIM_MAX_PKTS);
    EXPECT(n == 1, "install timer run sent %d packets, want 1", n);
    if (n == 1) {
        EXPECT(!g_pkts[0].ingress, "the ping must be sent on air, not injected");
        EXPECT(g_pkts[0].tx_type == REFSIM_TX_UNICAST_OTHER && g_pkts[0].dscp == 0,
               "timer ping sent with type %d dscp %u, want UNICAST_OTHER and 0",
               g_pkts[0].tx_type, g_pkts[0].dscp);
        EXPECT(g_pkts[0].len == expect.n && !memcmp(g_pkts[0].data, expect.d, expect.n),
               "the timer ping differs from the expected bytes");
        EXPECT(checksums_ok(g_pkts[0].data, g_pkts[0].len), "bad ping checksums");
    }
    EXPECT(counter(CNT_TIMER_RUNS) == 1, "TIMER_RUNS %u, want 1", counter(CNT_TIMER_RUNS));
    EXPECT(counter(2) == 0, "timer runs must not count as packets: TOTAL_PACKETS %u", counter(2));
    uint32_t delay = 0, precision = 0;
    EXPECT(refsim_timer_armed(&delay, &precision) && delay == APF_TICKS_PER_SECOND &&
           precision == APF_TICKS_PER_SECOND / 16,
           "SETTIMER armed delay %u precision %u ticks, want %d and %d", delay, precision,
           APF_TICKS_PER_SECOND, APF_TICKS_PER_SECOND / 16);

    /* The timer re-arms itself and keeps running while the host CPU is off. */
    refsim_set_suspended(true);
    refsim_advance_ms(3000);
    n = refsim_take_packets(g_pkts, REFSIM_MAX_PKTS);
    EXPECT(n == 3, "suspended: %d timer pings in 3 s, want 3", n);
    EXPECT(counter(CNT_TIMER_RUNS) == 4, "TIMER_RUNS %u, want 4", counter(CNT_TIMER_RUNS));

    /* Replies to the timer ping (ICMP id) are dropped; everything else passes. */
    struct buf reply;
    icmp_pkt(&reply, ICMP_ECHO_REPLY, c->sut_ip, c->dut_ip, TIMER_ICMP_ID, TIMER_PAYLOAD,
             TIMER_PAYLOAD_LEN);
    run_expect("timer ping reply", &reply, 0, 0);
    EXPECT(counter(CNT_TIMER_PING_REPLIES) == 1, "TIMER_PING_REPLIES %u, want 1",
           counter(CNT_TIMER_PING_REPLIES));
    icmp_pkt(&pkt, ICMP_ECHO_REPLY, c->sut_ip, c->dut_ip, 0x1234, TIMER_PAYLOAD, TIMER_PAYLOAD_LEN);
    run_expect("reply with another ICMP id", &pkt, 1, 0);
    icmp_pkt(&pkt, ICMP_ECHO_REQUEST, c->sut_ip, c->dut_ip, TIMER_ICMP_ID, TIMER_PAYLOAD,
             TIMER_PAYLOAD_LEN);
    run_expect("echo request with the timer ICMP id", &pkt, 1, 0);
    expect_variants_pass("timer ping reply", &reply);
    tcp_syn(&pkt, 80);
    run_expect("TCP", &pkt, 1, 0);
    arp_request(&pkt);
    run_expect("ARP", &pkt, 1, 0);

    /* Installing stop.hex (1 byte, as in the steps) stops the timer and keeps the counters. */
    static const uint8_t stop_prog[1] = {0};
    EXPECT(refsim_install(stop_prog, sizeof(stop_prog)) == 0, "install stop.hex");
    refsim_advance_ms(3000);
    n = refsim_take_packets(g_pkts, REFSIM_MAX_PKTS);
    EXPECT(n == 0, "timer still sends after stop.hex was installed: %d", n);
    EXPECT(!refsim_timer_armed(&delay, &precision), "timer still armed after stop.hex");
    run_expect("timer ping reply after stop.hex", &reply, 1, 0);
    EXPECT(counter(CNT_TIMER_RUNS) == 4 && counter(CNT_TIMER_PING_REPLIES) == 1,
           "stop.hex changed the counters: TIMER_RUNS %u, TIMER_PING_REPLIES %u, want 4 and 1",
           counter(CNT_TIMER_RUNS), counter(CNT_TIMER_PING_REPLIES));

    /* Installing clear.hex (RAM size zero bytes, as in the steps files) stops the timer,
     * clears the counters, and passes every packet. */
    const uint32_t ram_size = refsim_ram_size();
    uint8_t *zeros = calloc(1, ram_size);
    if (!zeros) die("out of memory");
    EXPECT(refsim_install(zeros, ram_size) == 0, "install clear.hex");
    free(zeros);
    refsim_advance_ms(3000);
    n = refsim_take_packets(g_pkts, REFSIM_MAX_PKTS);
    EXPECT(n == 0, "timer still sends after clear.hex was installed: %d", n);
    EXPECT(!refsim_timer_armed(&delay, &precision), "timer still armed after clear.hex");
    run_expect("timer ping reply after clear.hex", &reply, 1, 0);
    for (int i = 1; i <= CNT_MAX_USED; i++) {
        EXPECT(counter(i) == 0, "counter %d is %u after clear.hex, want 0", i, counter(i));
    }
    refsim_stop();
}

static void test_inject_rx(const struct program *p) {
    const struct config *c = g_cfg;
    uint8_t payload[1500];
    for (uint32_t i = 0; i < sizeof(payload); i++) payload[i] = (uint8_t)i;
    struct buf trigger, pkt;

    /* The install timer run has no packet: nothing is sent. */
    start_and_install(p);
    refsim_run_due_timers();
    EXPECT(refsim_take_packets(g_pkts, REFSIM_MAX_PKTS) == 0, "install timer run sent packets");

    icmp_pkt(&trigger, ICMP_ECHO_REQUEST, c->sut_ip, c->dut_ip, 0x77, payload,
             c->inject_ping_size);
    if (run_expect("trigger ping", &trigger, 0, 1) == 1) {
        const struct refsim_pkt *r = &g_pkts[0];
        struct buf expect;
        udp_pkt(&expect, c->dut_mac, c->dut_ip, INJECT_UDP_SRC_PORT, c->inject_udp_port,
                (const uint8_t *)INJECT_PAYLOAD, INJECT_PAYLOAD_LEN);
        EXPECT(r->ingress, "the UDP packet must be injected to the host (allocate_rx)");
        EXPECT(r->len == expect.n && !memcmp(r->data, expect.d, expect.n),
               "the injected packet differs from the expected bytes");
        EXPECT(checksums_ok(r->data, r->len), "bad checksums in the injected packet");
    }
    EXPECT(counter(CNT_INJECTED_UDP) == 1, "INJECTED_UDP %u, want 1", counter(CNT_INJECTED_UDP));

    icmp_pkt(&pkt, ICMP_ECHO_REQUEST, c->sut_ip, c->dut_ip, 0x77, payload, 56);
    run_expect("default-size ping", &pkt, 1, 0);
    icmp_pkt(&pkt, ICMP_ECHO_REPLY, c->sut_ip, c->dut_ip, 0x77, payload, c->inject_ping_size);
    run_expect("trigger-size echo reply", &pkt, 1, 0);
    expect_variants_pass("trigger", &trigger);
    EXPECT(counter(CNT_INJECTED_UDP) == 1, "INJECTED_UDP %u, want 1", counter(CNT_INJECTED_UDP));
    EXPECT(counter(3) == 0 && counter(4) == 0, "allocate/transmit failures %u/%u", counter(3),
           counter(4));
    refsim_stop();
}

static void test_standby(const struct program *p) {
    const struct config *c = g_cfg;
    struct buf pkt;
    const uint32_t allowed = c->standby_tcp_port, other = c->other_tcp_port;

    /* The install timer run sends nothing. */
    start_and_install(p);
    refsim_run_due_timers();
    EXPECT(refsim_take_packets(g_pkts, REFSIM_MAX_PKTS) == 0, "install timer run sent packets");

    /* CPU on: everything passes and nothing is counted. */
    tcp_syn(&pkt, other);
    run_expect("CPU on, TCP to other_tcp_port", &pkt, 1, 0);
    icmp_pkt(&pkt, ICMP_ECHO_REQUEST, c->sut_ip, c->dut_ip, 1, "ping", 4);
    run_expect("CPU on, ping", &pkt, 1, 0);
    EXPECT(counter(CNT_STANDBY_ALLOWED) == 0 && counter(CNT_STANDBY_DROPPED) == 0,
           "CPU on: STANDBY_ALLOWED %u, STANDBY_DROPPED %u, want 0 and 0",
           counter(CNT_STANDBY_ALLOWED), counter(CNT_STANDBY_DROPPED));

    /* CPU off (apf_suspend()): only TCP to standby_tcp_port passes among IPv4 packets. */
    refsim_set_suspended(true);
    tcp_syn(&pkt, allowed);
    run_expect("CPU off, TCP to standby_tcp_port", &pkt, 1, 0);
    tcp_syn_opt(&pkt, allowed, true);
    run_expect("CPU off, TCP to standby_tcp_port with IPv4 options", &pkt, 1, 0);
    EXPECT(counter(CNT_STANDBY_ALLOWED) == 2, "STANDBY_ALLOWED %u, want 2",
           counter(CNT_STANDBY_ALLOWED));
    tcp_syn(&pkt, other);
    run_expect("CPU off, TCP to other_tcp_port", &pkt, 0, 0);
    tcp_syn_opt(&pkt, other, true);
    run_expect("CPU off, TCP to other_tcp_port with IPv4 options", &pkt, 0, 0);
    icmp_pkt(&pkt, ICMP_ECHO_REQUEST, c->sut_ip, c->dut_ip, 1, "ping", 4);
    run_expect("CPU off, ping", &pkt, 0, 0);
    udp_pkt(&pkt, c->dut_mac, c->dut_ip, 40000, allowed, (const uint8_t *)"x", 1);
    run_expect("CPU off, UDP to standby_tcp_port", &pkt, 0, 0);
    EXPECT(counter(CNT_STANDBY_DROPPED) == 4, "STANDBY_DROPPED %u, want 4",
           counter(CNT_STANDBY_DROPPED));
    arp_request(&pkt);
    run_expect("CPU off, ARP (not IPv4)", &pkt, 1, 0);

    /* CPU on again (apf_resume()): everything passes again. */
    refsim_set_suspended(false);
    tcp_syn(&pkt, other);
    run_expect("CPU on again, TCP to other_tcp_port", &pkt, 1, 0);
    EXPECT(counter(CNT_STANDBY_ALLOWED) == 2 && counter(CNT_STANDBY_DROPPED) == 4,
           "CPU on again: STANDBY_ALLOWED %u, STANDBY_DROPPED %u, want 2 and 4",
           counter(CNT_STANDBY_ALLOWED), counter(CNT_STANDBY_DROPPED));
    refsim_stop();
}

/* Checks that decode reads the counters of a real RAM dump in both byte orders. */
static void test_decode(const struct program *p) {
    start_and_install(p);
    refsim_run_due_timers();
    refsim_take_packets(g_pkts, REFSIM_MAX_PKTS);
    const uint32_t ram_size = refsim_ram_size();
    static uint8_t ram[65536];
    EXPECT(refsim_read_ram(ram, ram_size) == 0, "apf_read");
    char *text = NULL;
    size_t text_len = 0;
    FILE *out = open_memstream(&text, &text_len);
    /* The dump as printed by 'apf_tool <if> read'. */
    fprintf(out, "APF RAM Data (%u bytes):\n", ram_size);
    for (uint32_t i = 0; i < ram_size; i++) fprintf(out, "%02x", ram[i]);
    fprintf(out, "\n");
    fflush(out);
    size_t parsed_len = 0;
    uint8_t *parsed = parse_hex_dump(text, text_len, &parsed_len);
    EXPECT(parsed && parsed_len == ram_size && !memcmp(parsed, ram, ram_size),
           "parse_hex_dump of apf_tool output");
    free(parsed);
    fclose(out);
    free(text);
    text = NULL;

    out = open_memstream(&text, &text_len);
    EXPECT(decode_ram(ram, ram_size, out) == 0, "decode native dump");
    /* Byte-swap every counter word: decode must detect the other byte order. */
    for (uint32_t ofs = ram_size - 4 * CNT_MAX_USED; ofs < ram_size; ofs += 4) {
        uint8_t t = ram[ofs];
        ram[ofs] = ram[ofs + 3];
        ram[ofs + 3] = t;
        t = ram[ofs + 1];
        ram[ofs + 1] = ram[ofs + 2];
        ram[ofs + 2] = t;
    }
    EXPECT(decode_ram(ram, ram_size, out) == 0, "decode byte-swapped dump");
    fclose(out);
    char line[64];
    snprintf(line, sizeof(line), "%-24s %u\n", "TIMER_RUNS", 1u);
    const char *first = strstr(text, line);
    EXPECT(first && strstr(first + 1, line), "decode output lacks 'TIMER_RUNS 1' twice:\n%s", text);
    free(text);
    refsim_stop();
}

static int cmd_selftest(const struct config *c) {
    g_cfg = c;
    printf("Reference interpreter APF_VERSION %u; programs generated for apf_version %u, "
           "ram_size %u\n", refsim_apf_version(), c->apf_version, c->ram_size);
    static struct program progs[NUM_TESTS];
    for (int t = 0; t < NUM_TESTS; t++) generate(c, (enum test_id)t, &progs[t]);
    struct {
        const char *name;
        void (*fn)(const struct program *);
        enum test_id prog;
    } tests[] = {
        {"timer", test_timer, TEST_TIMER},
        {"inject_rx", test_inject_rx, TEST_INJECT_RX},
        {"standby", test_standby, TEST_STANDBY},
        {"decode", test_decode, TEST_TIMER},
    };
    int failed_tests = 0;
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        int before = g_failures;
        printf("[ RUN  ] %s\n", tests[i].name);
        tests[i].fn(&progs[tests[i].prog]);
        bool ok = g_failures == before;
        failed_tests += !ok;
        printf("[ %s ] %s\n", ok ? "  OK" : "FAIL", tests[i].name);
    }
    printf(failed_tests ? "%d test(s) FAILED\n" : "All tests passed.\n", failed_tests);
    return failed_tests ? 1 : 0;
}

/* ---------------------------------------------------------------------------------------- */

static void usage(void) {
    fprintf(stderr,
        "Usage:\n"
        "  apf_fw_test -c CONFIG selftest        run the programs on the reference interpreter\n"
        "  apf_fw_test -c CONFIG gen [-o DIR]    write the programs and test steps to DIR\n"
        "                                        (default: out)\n"
        "  apf_fw_test decode FILE|-             print the counters of an APF RAM dump\n"
        "                                        (the output of 'apf_tool wlan0 read')\n"
        "See README.md and example.conf.\n");
    exit(2);
}

int main(int argc, char **argv) {
    const char *config_path = NULL, *dir = "out";
    int i = 1;
    if (i + 1 < argc && !strcmp(argv[i], "-c")) {
        config_path = argv[i + 1];
        i += 2;
    }
    if (i >= argc) usage();
    const char *cmd = argv[i++];
    if (!strcmp(cmd, "decode")) {
        if (i + 1 != argc) usage();
        return cmd_decode(argv[i]);
    }
    if (!config_path) usage();
    struct config c;
    load_config(config_path, &c);
    if (!strcmp(cmd, "selftest")) {
        if (i != argc) usage();
        return cmd_selftest(&c);
    }
    if (!strcmp(cmd, "gen")) {
        for (; i < argc; i++) {
            if (!strcmp(argv[i], "-o") && i + 1 < argc) {
                dir = argv[++i];
            } else {
                usage();
            }
        }
        return cmd_gen(&c, dir);
    }
    usage();
    return 2;
}
