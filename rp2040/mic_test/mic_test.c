/*
 * Minimal PIO I2S receiver test for the 6+1 MEMS microphone board.
 *
 * Currently captures D0 (GPIO 6) and D1 (GPIO 7), which each carry a
 * left/right microphone pair. D2/D3 are not connected yet.
 *
 * CK = GPIO 10, WS = GPIO 11.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

#include "pico/stdlib.h"
#include "hardware/clocks.h"
#include "hardware/dma.h"
#include "hardware/pio.h"

#include "i2s.pio.h"

#define PIN_D0 6
#define PIN_D1 7
#define PIN_D2 8
#define PIN_D3 9
#define PIN_CK 10
#define PIN_WS 11
#define PIN_LED_CK 2
#define PIN_LED_DA 3

// PIO clock divider for the CK/WS generator. 20 gives CK ~= 3.125 MHz and
// fs ~= 48 kHz.
#define CLOCK_DIV 20.0f

#define BLOCK_WORDS 4096      // 2 words per stereo frame -> ~42 ms at 48.8 kHz

static PIO pio = pio0;      // clock generators
static PIO pio_rx = pio1;   // data receivers
static uint sm_ck;
static uint sm_ws;
static uint sm_d0;
static uint sm_d1;
static uint sm_d2;
static uint sm_d3;
static uint offset_ck;
static uint offset_ws;
static uint offset_rx;

static pio_sm_config ck_cfg;
static pio_sm_config ws_cfg;

static int dma_d0;
static int dma_d1;
static int dma_d2;
static int dma_d3;

static uint32_t buf_d0[BLOCK_WORDS];
static uint32_t buf_d1[BLOCK_WORDS];
static uint32_t buf_d2[BLOCK_WORDS];
static uint32_t buf_d3[BLOCK_WORDS];

typedef struct {
    int32_t min;
    int32_t max;
    uint64_t sum_abs;
    uint32_t count;
} stats_t;

static stats_t calc_stats(const uint32_t *buf, size_t words, unsigned parity) {
    stats_t s = { .min = INT32_MAX, .max = INT32_MIN, .sum_abs = 0, .count = 0 };

    for (size_t i = parity; i < words; i += 2) {
        // Captured word: delay bit at bit 31, 24-bit sample at bits 30..7.
        int32_t v = (int32_t)(buf[i] << 1) >> 8;

        if (v < s.min) s.min = v;
        if (v > s.max) s.max = v;
        s.sum_abs += (uint64_t)abs(v);
        s.count++;
    }
    return s;
}

static void print_stats(const char *name, const stats_t *s) {
    uint32_t mean_abs = s->count ? (uint32_t)(s->sum_abs / s->count) : 0;
    printf("%s min=%7d max=%7d pp=%7d mean|x|=%6u\n",
           name, (int)s->min, (int)s->max,
           (int)(s->max - s->min), (unsigned)mean_abs);
}

static void setup_pio(void) {
    offset_ck = pio_add_program(pio, &i2s_ck_program);
    offset_ws = pio_add_program(pio, &i2s_ws_program);
    offset_rx = pio_add_program(pio_rx, &i2s_rx_program);

    sm_ck = pio_claim_unused_sm(pio, true);
    sm_ws = pio_claim_unused_sm(pio, true);
    sm_d0 = pio_claim_unused_sm(pio_rx, true);
    sm_d1 = pio_claim_unused_sm(pio_rx, true);
    sm_d2 = pio_claim_unused_sm(pio_rx, true);
    sm_d3 = pio_claim_unused_sm(pio_rx, true);

    ck_cfg = i2s_ck_program_get_default_config(offset_ck);
    sm_config_set_sideset_pins(&ck_cfg, PIN_CK);
    sm_config_set_clkdiv(&ck_cfg, CLOCK_DIV);

    ws_cfg = i2s_ws_program_get_default_config(offset_ws);
    sm_config_set_set_pins(&ws_cfg, PIN_WS, 1);
    sm_config_set_clkdiv(&ws_cfg, 1.0f);

    // CK and WS are PIO outputs.
    pio_gpio_init(pio, PIN_CK);
    pio_gpio_init(pio, PIN_WS);
    pio_sm_set_consecutive_pindirs(pio, sm_ck, PIN_CK, 1, true);
    pio_sm_set_consecutive_pindirs(pio, sm_ws, PIN_WS, 1, true);

    // Data lines are PIO inputs, on the other PIO block.
    const uint data_pins[4] = { PIN_D0, PIN_D1, PIN_D2, PIN_D3 };
    const uint data_sms[4] = { sm_d0, sm_d1, sm_d2, sm_d3 };
    for (int i = 0; i < 4; i++) {
        pio_gpio_init(pio_rx, data_pins[i]);
        // Weak internal pull-downs: the mic data lines are tri-stated between
        // slots, so this keeps them defined when the board has no external ones.
        gpio_pull_down(data_pins[i]);
        pio_sm_set_consecutive_pindirs(pio_rx, data_sms[i], data_pins[i], 1, false);
    }

    // Start CK first; the WS counter waits for its edges.
    pio_sm_init(pio, sm_ck, offset_ck, &ck_cfg);
    pio_sm_init(pio, sm_ws, offset_ws, &ws_cfg);
    pio_sm_set_enabled(pio, sm_ck, true);
    pio_sm_set_enabled(pio, sm_ws, true);

    printf("PIO loaded: ck off %u, ws off %u, rx off %u\n",
           offset_ck, offset_ws, offset_rx);
}

static void setup_dma(void) {
    dma_d0 = dma_claim_unused_channel(true);
    dma_d1 = dma_claim_unused_channel(true);
    dma_d2 = dma_claim_unused_channel(true);
    dma_d3 = dma_claim_unused_channel(true);
}

static void clock_check(void) {
    int ck_changes = 0;
    int ws_changes = 0;
    int last_ck = gpio_get(PIN_CK);
    int last_ws = gpio_get(PIN_WS);

    for (int i = 0; i < 2000; i++) {
        int ck = gpio_get(PIN_CK);
        int ws = gpio_get(PIN_WS);
        if (ck != last_ck) {
            ck_changes++;
            last_ck = ck;
        }
        if (ws != last_ws) {
            ws_changes++;
            last_ws = ws;
        }
        busy_wait_us_32(1);
    }

    uint32_t ck_pc = pio_sm_get_pc(pio, sm_ck);
    uint32_t ws_pc = pio_sm_get_pc(pio, sm_ws);

    printf("Clock check: CK changes=%d WS changes=%d, CK=%d WS=%d\n",
           ck_changes, ws_changes, last_ck, last_ws);
    printf("Clock SM PC: ck=%u ws=%u, ctrl=0x%08x\n",
           (unsigned)ck_pc, (unsigned)ws_pc, (unsigned)pio->ctrl);
    printf("SM ids: ck=%u ws=%u d0=%u d1=%u d2=%u d3=%u\n",
           sm_ck, sm_ws, sm_d0, sm_d1, sm_d2, sm_d3);
    printf("Offsets: ck=%u ws=%u rx=%u\n", offset_ck, offset_ws, offset_rx);
}

static bool wait_dma_timeout(int channel, uint32_t timeout_ms) {
    absolute_time_t deadline = make_timeout_time_ms(timeout_ms);
    while (dma_channel_is_busy(channel)) {
        if (time_reached(deadline)) return false;
        tight_loop_contents();
    }
    return true;
}

static void print_capture_status(void) {
    const int dmas[4] = { dma_d0, dma_d1, dma_d2, dma_d3 };
    const uint sms[4] = { sm_d0, sm_d1, sm_d2, sm_d3 };

    printf("PIO ctrl: clk=0x%08x rx=0x%08x, rx SM ids %u %u %u %u\n",
           (unsigned)pio->ctrl, (unsigned)pio_rx->ctrl,
           sm_d0, sm_d1, sm_d2, sm_d3);
    for (int i = 0; i < 4; i++) {
        printf("D%d: dma busy=%d remaining=%u pc=%u fifo=%u\n",
               i, dma_channel_is_busy(dmas[i]),
               (unsigned)dma_channel_hw_addr(dmas[i])->transfer_count,
               (unsigned)pio_sm_get_pc(pio_rx, sms[i]),
               (unsigned)pio_sm_get_rx_fifo_level(pio_rx, sms[i]));
    }
    printf("fdebug=0x%08x, pins CK=%d WS=%d D0=%d D1=%d D2=%d D3=%d\n",
           (unsigned)pio_rx->fdebug,
           gpio_get(PIN_CK), gpio_get(PIN_WS),
           gpio_get(PIN_D0), gpio_get(PIN_D1),
           gpio_get(PIN_D2), gpio_get(PIN_D3));
}

static void init_rx_sm(uint sm, uint pin) {
    // Every receiver uses the same program with a different input base.
    // The PIO program pushes explicitly after exactly 32 bits; autopush with a
    // 32-bit threshold did not produce a stable 32-bit word boundary here.
    pio_sm_config cfg = i2s_rx_program_get_default_config(offset_rx);
    sm_config_set_in_shift(&cfg, false, false, 32);
    sm_config_set_clkdiv(&cfg, 1.0f);
    sm_config_set_in_pins(&cfg, pin);
    pio_sm_init(pio_rx, sm, offset_rx, &cfg);
}

static void start_dma(int channel, uint sm, uint32_t *buf) {
    dma_channel_config c = dma_channel_get_default_config(channel);
    channel_config_set_transfer_data_size(&c, DMA_SIZE_32);
    channel_config_set_read_increment(&c, false);
    channel_config_set_write_increment(&c, true);
    channel_config_set_dreq(&c, pio_get_dreq(pio_rx, sm, false));
    dma_channel_configure(channel, &c, buf, &pio_rx->rxf[sm], BLOCK_WORDS, true);
}

static bool capture_block(void) {
    const int dmas[4] = { dma_d0, dma_d1, dma_d2, dma_d3 };
    const uint sms[4] = { sm_d0, sm_d1, sm_d2, sm_d3 };
    const uint pins[4] = { PIN_D0, PIN_D1, PIN_D2, PIN_D3 };
    uint32_t *bufs[4] = { buf_d0, buf_d1, buf_d2, buf_d3 };

    // Stop the data state machines and reset them to the start of their program.
    for (int i = 0; i < 4; i++) {
        pio_sm_set_enabled(pio_rx, sms[i], false);
        pio_sm_clear_fifos(pio_rx, sms[i]);
        init_rx_sm(sms[i], pins[i]);
    }

    for (int i = 0; i < 4; i++) {
        start_dma(dmas[i], sms[i], bufs[i]);
    }

    for (int i = 0; i < 4; i++) {
        pio_sm_set_enabled(pio_rx, sms[i], true);
    }

    bool ok = true;
    for (int i = 0; i < 4; i++) {
        if (!wait_dma_timeout(dmas[i], 1000)) ok = false;
    }

    if (!ok) {
        print_capture_status();
        for (int i = 0; i < 4; i++) {
            dma_channel_abort(dmas[i]);
            pio_sm_set_enabled(pio_rx, sms[i], false);
        }
        return false;
    }

    for (int i = 0; i < 4; i++) {
        pio_sm_set_enabled(pio_rx, sms[i], false);
    }
    return true;
}

int main(void) {
    // Keep the unused LED clock/data lines from floating.
    gpio_put(PIN_LED_CK, 0);
    gpio_init(PIN_LED_CK);
    gpio_set_dir(PIN_LED_CK, GPIO_OUT);
    gpio_put(PIN_LED_DA, 0);
    gpio_init(PIN_LED_DA);
    gpio_set_dir(PIN_LED_DA, GPIO_OUT);

    stdio_init_all();
    sleep_ms(2000);

    printf("\nI2S mic array test\n");
    printf("D0=GP%d D1=GP%d D2=GP%d D3=GP%d CK=GP%d WS=GP%d\n",
           PIN_D0, PIN_D1, PIN_D2, PIN_D3, PIN_CK, PIN_WS);

    setup_pio();
    clock_check();
    setup_dma();

    while (true) {
        uint32_t t0 = time_us_32();
        bool ok = capture_block();
        uint32_t dt = time_us_32() - t0;
        printf("capture: %s, %u us, %.1f kwords/s\n",
               ok ? "ok" : "timeout", (unsigned)dt,
               dt ? (BLOCK_WORDS * 1000.0f / dt) : 0.0f);
        if (!ok) {
            printf("----\n");
            sleep_ms(500);
            continue;
        }

        const char *names[4] = { "D0", "D1", "D2", "D3" };
        const uint32_t *bufs[4] = { buf_d0, buf_d1, buf_d2, buf_d3 };
        for (int i = 0; i < 4; i++) {
            stats_t left = calc_stats(bufs[i], BLOCK_WORDS, 0);
            stats_t right = calc_stats(bufs[i], BLOCK_WORDS, 1);
            char label[8];
            snprintf(label, sizeof(label), "%s L", names[i]);
            print_stats(label, &left);
            snprintf(label, sizeof(label), "%s R", names[i]);
            print_stats(label, &right);
        }
        printf("----\n");

        sleep_ms(500);
    }
}
