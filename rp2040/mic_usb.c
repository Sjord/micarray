/*
 * Continuous I2S capture + simple USB Audio Class 2 microphone.
 *
 * Captures all four I2S data lines from the Sipeed 6+1 array and exposes the
 * seven microphones as a 48 kHz, 16-bit, 7-channel USB microphone:
 *
 *   ch0 = M0 (D0 left)    ch1 = M1 (D0 right)
 *   ch2 = M2 (D1 left)    ch3 = M3 (D1 right)
 *   ch4 = M4 (D2 left)    ch5 = M5 (D2 right)
 *   ch6 = M6 (D3 right; D3 left is unused/zero)
 */

#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

#include "pico/stdlib.h"
#include "hardware/dma.h"
#include "hardware/pio.h"

#include "tusb.h"
#include "class/audio/audio.h"

#include "i2s.pio.h"

#define PIN_D0 6
#define PIN_D1 7
#define PIN_D2 8
#define PIN_D3 9
#define PIN_CK 10
#define PIN_WS 11
#define PIN_LED_CK 2
#define PIN_LED_DA 3

#define N_LINES 4

// Tuned so the captured frame rate lands close to 48 kHz.
#define CLOCK_DIV 19.71f

#define USB_RATE 48000
#define USB_FRAMES_PER_MS (USB_RATE / 1000)  // 48
#define USB_CHANNELS 7
#define USB_BUF_SAMPLES (USB_FRAMES_PER_MS * USB_CHANNELS)

// 2048 words = 1024 stereo frames = about 21 ms at 48 kHz.
#define CAP_WORDS 2048
#define CAP_MASK  (CAP_WORDS - 1)
#define CAP_RING_BYTES (CAP_WORDS * 4)
#define CAP_RING_BITS 13

static PIO pio = pio0;
static PIO pio_rx = pio1;
static uint sm_ck, sm_ws;
static uint sm_rx[N_LINES];
static uint offset_ck, offset_ws, offset_rx;

static int dma_cap[N_LINES];
static uint32_t cap_ring[N_LINES][CAP_WORDS] __attribute__((aligned(CAP_RING_BYTES)));
static uint32_t read_idx;
static bool capture_started;

static int16_t usb_buf[USB_BUF_SAMPLES];
static int16_t last_frame[USB_CHANNELS];

static uint32_t stream_packets;
static uint32_t stream_frames;
static volatile uint32_t reconnect_at_us;
static volatile bool stream_started;

static bool mute[USB_CHANNELS + 1];
static uint16_t volume[USB_CHANNELS + 1];
static uint32_t samp_freq = USB_RATE;
static uint8_t clk_valid = 1;
static audio_control_range_4_n_t(1) sample_freq_rng;

#ifndef MIC_USB_GAIN_DB
#define MIC_USB_GAIN_DB 12
#endif

// Linear gain in Q16, computed once at boot. A gain of 1.0 is 65536.
static int32_t gain_q16 = 65536;

static void init_gain(void) {
#if MIC_USB_GAIN_DB != 0
    float g = powf(10.0f, (float)MIC_USB_GAIN_DB / 20.0f);
    gain_q16 = (int32_t)(g * 65536.0f + 0.5f);
    if (gain_q16 < 1) gain_q16 = 1;
#endif
}

static int32_t word_to_pcm24(uint32_t word) {
    return (int32_t)(word << 1) >> 8;
}

// Apply gain in the 24-bit domain before truncating to 16-bit, so the low
// bits of the 24-bit sample are used instead of being discarded first.
static int16_t word_to_pcm16(uint32_t word) {
    int64_t x = ((int64_t)word_to_pcm24(word) * gain_q16) >> 24;
    if (x > 32767) x = 32767;
    else if (x < -32768) x = -32768;
    return (int16_t)x;
}

// The array board's LED shift register is not used yet. Drive LED_CK and
// LED_DA low so the LED controller does not see floating inputs and light
// random LEDs. Keeping them as ordinary GPIOs leaves them free for a future
// APA102/clocked-LED driver.
static void init_led_pins(void) {
    gpio_put(PIN_LED_CK, 0);
    gpio_init(PIN_LED_CK);
    gpio_set_dir(PIN_LED_CK, GPIO_OUT);

    gpio_put(PIN_LED_DA, 0);
    gpio_init(PIN_LED_DA);
    gpio_set_dir(PIN_LED_DA, GPIO_OUT);
}

static void init_capture(void) {
    offset_ck = pio_add_program(pio, &i2s_ck_program);
    offset_ws = pio_add_program(pio, &i2s_ws_program);
    offset_rx = pio_add_program(pio_rx, &i2s_rx_program);

    sm_ck = pio_claim_unused_sm(pio, true);
    sm_ws = pio_claim_unused_sm(pio, true);

    pio_sm_config ck_cfg = i2s_ck_program_get_default_config(offset_ck);
    sm_config_set_sideset_pins(&ck_cfg, PIN_CK);
    sm_config_set_clkdiv(&ck_cfg, CLOCK_DIV);

    pio_sm_config ws_cfg = i2s_ws_program_get_default_config(offset_ws);
    sm_config_set_set_pins(&ws_cfg, PIN_WS, 1);
    sm_config_set_clkdiv(&ws_cfg, 1.0f);

    pio_gpio_init(pio, PIN_CK);
    pio_gpio_init(pio, PIN_WS);
    pio_sm_set_consecutive_pindirs(pio, sm_ck, PIN_CK, 1, true);
    pio_sm_set_consecutive_pindirs(pio, sm_ws, PIN_WS, 1, true);

    pio_sm_init(pio, sm_ck, offset_ck, &ck_cfg);
    pio_sm_init(pio, sm_ws, offset_ws, &ws_cfg);
    pio_sm_set_enabled(pio, sm_ck, true);
    pio_sm_set_enabled(pio, sm_ws, true);

    // One receiver per data line. Each waits for the WS falling edge, so all
    // four start on a left-frame boundary.
    for (uint i = 0; i < N_LINES; i++) {
        sm_rx[i] = pio_claim_unused_sm(pio_rx, true);

        pio_gpio_init(pio_rx, PIN_D0 + i);
        gpio_pull_down(PIN_D0 + i);
        pio_sm_set_consecutive_pindirs(pio_rx, sm_rx[i], PIN_D0 + i, 1, false);

        pio_sm_config rx_cfg = i2s_rx_program_get_default_config(offset_rx);
        sm_config_set_in_shift(&rx_cfg, false, false, 32);
        sm_config_set_clkdiv(&rx_cfg, 1.0f);
        sm_config_set_in_pins(&rx_cfg, PIN_D0 + i);
        pio_sm_init(pio_rx, sm_rx[i], offset_rx, &rx_cfg);
    }

    for (uint i = 0; i < N_LINES; i++) {
        dma_cap[i] = dma_claim_unused_channel(true);
        dma_channel_config dc = dma_channel_get_default_config(dma_cap[i]);
        channel_config_set_transfer_data_size(&dc, DMA_SIZE_32);
        channel_config_set_read_increment(&dc, false);
        channel_config_set_write_increment(&dc, true);
        channel_config_set_ring(&dc, true, CAP_RING_BITS);
        channel_config_set_dreq(&dc, pio_get_dreq(pio_rx, sm_rx[i], false));
        dma_channel_configure(dma_cap[i], &dc, cap_ring[i],
                              &pio_rx->rxf[sm_rx[i]], 0xffffffffu, false);
    }

    // Start the DMA channels first so no receiver FIFO overruns, then enable
    // all four receivers on the same PIO clock cycle. Synchronised start plus
    // the shared WS signal means every ring is frame-aligned at index 0.
    for (uint i = 0; i < N_LINES; i++) dma_channel_start(dma_cap[i]);

    uint32_t mask = 0;
    for (uint i = 0; i < N_LINES; i++) mask |= 1u << sm_rx[i];
    pio_enable_sm_mask_in_sync(pio_rx, mask);

    read_idx = 0;
    capture_started = false;
}

static uint32_t ring_write_index(uint line) {
    uint32_t addr = (uint32_t)dma_channel_hw_addr(dma_cap[line])->write_addr;
    return ((addr - (uint32_t)cap_ring[line]) >> 2) & CAP_MASK;
}

// The four DMA channels keep the rings within a word of each other. Using the
// smallest write index as the watermark guarantees every ring has the word.
static uint32_t min_write_index(void) {
    uint32_t m = ring_write_index(0);
    for (uint i = 1; i < N_LINES; i++) {
        uint32_t w = ring_write_index(i);
        if (w < m) m = w;
    }
    return m;
}

// TinyUSB calls this once per 1 ms packet while the host is streaming.
// It must put a full packet into the EP FIFO here: the audio driver schedules
// the very first isochronous transfer immediately after SET_INTERFACE(alt=1),
// and an empty FIFO makes that setup transfer fail, which hangs the host.
bool tud_audio_tx_done_pre_load_cb(uint8_t rhport, uint8_t func_id,
                                   uint8_t ep_in, uint8_t cur_alt_setting) {
    (void)rhport;
    (void)func_id;
    (void)ep_in;

    if (cur_alt_setting != 1) return true;

    // A host reconfiguration can briefly close and reopen the stream; cancel
    // any pending re-enumeration so it does not interrupt the recording.
    reconnect_at_us = 0;

    uint32_t frames = 0;

    if (!capture_started) {
        uint32_t m = min_write_index();
        if (m >= 16) {
            // Each frame is two words: even = left slot, odd = right slot.
            // Start on an even index so the mono channel reads D3's right
            // slot rather than its always-zero left slot.
            read_idx = m & ~1u;
            capture_started = true;
        }
    }

    if (capture_started) {
        uint32_t wr = min_write_index();
        uint32_t avail = (wr - read_idx) & CAP_MASK;

        if (avail > (CAP_WORDS / 2)) {
            read_idx = (wr - 2 * USB_FRAMES_PER_MS) & CAP_MASK;
            // Backlog drops must preserve frame parity: each frame is two
            // words (even = left, odd = right). An odd read index swaps every
            // stereo pair and makes the mono channel read D3's zero left slot.
            read_idx &= ~1u;
            avail = (wr - read_idx) & CAP_MASK;
        }

        frames = avail / 2;
        if (frames > USB_FRAMES_PER_MS) frames = USB_FRAMES_PER_MS;

        for (uint32_t i = 0; i < frames; i++) {
            uint32_t p = read_idx;
            uint32_t q = (p + 1) & CAP_MASK;
            int16_t *out = &usb_buf[i * USB_CHANNELS];

            out[0] = word_to_pcm16(cap_ring[0][p]);
            out[1] = word_to_pcm16(cap_ring[0][q]);

            out[2] = word_to_pcm16(cap_ring[1][p]);
            out[3] = word_to_pcm16(cap_ring[1][q]);

            out[4] = word_to_pcm16(cap_ring[2][p]);
            out[5] = word_to_pcm16(cap_ring[2][q]);

            // D3 only has the center mic on its right slot.
            out[6] = word_to_pcm16(cap_ring[3][q]);

            read_idx = (read_idx + 2) & CAP_MASK;
        }

        if (frames > 0) {
            memcpy(last_frame, &usb_buf[(frames - 1) * USB_CHANNELS],
                   sizeof(last_frame));
        }
    }

    // Underflow: repeat the last frame rather than emitting a hard zero.
    for (uint32_t i = frames; i < USB_FRAMES_PER_MS; i++) {
        memcpy(&usb_buf[i * USB_CHANNELS], last_frame, sizeof(last_frame));
    }

#ifdef MIC_USB_TONE
    // Debug build: proves the USB audio path independently of I2S capture.
    static uint32_t phase;
    for (uint32_t i = 0; i < USB_FRAMES_PER_MS; i++) {
        phase += (440u * 65536u) / USB_RATE;
        int16_t v = (phase & 0x8000u) ? 2000 : -2000;
        for (uint c = 0; c < USB_CHANNELS; c++) usb_buf[i * USB_CHANNELS + c] = v;
    }
#endif

    tud_audio_write(usb_buf, sizeof(usb_buf));
    stream_packets++;
    stream_frames += frames;
    stream_started = true;
    return true;
}

bool tud_audio_tx_done_post_load_cb(uint8_t rhport, uint16_t n_bytes_copied,
                                    uint8_t func_id, uint8_t ep_in,
                                    uint8_t cur_alt_setting) {
    (void)rhport; (void)n_bytes_copied; (void)func_id;
    (void)ep_in; (void)cur_alt_setting;
    return true;
}

//--------------------------------------------------------------------+
// Audio control callbacks
//--------------------------------------------------------------------+

bool tud_audio_set_req_ep_cb(uint8_t rhport, tusb_control_request_t const *p_request, uint8_t *pBuff) {
    (void)rhport; (void)p_request; (void)pBuff;
    return false;
}

bool tud_audio_set_req_itf_cb(uint8_t rhport, tusb_control_request_t const *p_request, uint8_t *pBuff) {
    (void)rhport; (void)p_request; (void)pBuff;
    return false;
}

bool tud_audio_set_req_entity_cb(uint8_t rhport, tusb_control_request_t const *p_request, uint8_t *pBuff) {
    (void)rhport;
    TU_VERIFY(p_request->bRequest == AUDIO_CS_REQ_CUR);

    uint8_t channelNum = TU_U16_LOW(p_request->wValue);
    uint8_t ctrlSel = TU_U16_HIGH(p_request->wValue);
    uint8_t entityID = TU_U16_HIGH(p_request->wIndex);

    if (entityID == 2) {  // feature unit
        switch (ctrlSel) {
            case AUDIO_FU_CTRL_MUTE:
                TU_VERIFY(p_request->wLength == sizeof(audio_control_cur_1_t));
                mute[channelNum] = ((audio_control_cur_1_t *)pBuff)->bCur;
                return true;
            case AUDIO_FU_CTRL_VOLUME:
                TU_VERIFY(p_request->wLength == sizeof(audio_control_cur_2_t));
                volume[channelNum] = (uint16_t)((audio_control_cur_2_t *)pBuff)->bCur;
                return true;
            default:
                return false;
        }
    }
    return false;
}

bool tud_audio_get_req_ep_cb(uint8_t rhport, tusb_control_request_t const *p_request) {
    (void)rhport; (void)p_request;
    return false;
}

bool tud_audio_get_req_itf_cb(uint8_t rhport, tusb_control_request_t const *p_request) {
    (void)rhport; (void)p_request;
    return false;
}

bool tud_audio_get_req_entity_cb(uint8_t rhport, tusb_control_request_t const *p_request) {
    uint8_t channelNum = TU_U16_LOW(p_request->wValue);
    uint8_t ctrlSel = TU_U16_HIGH(p_request->wValue);
    uint8_t entityID = TU_U16_HIGH(p_request->wIndex);

    if (entityID == 1) {  // input terminal
        if (ctrlSel == AUDIO_TE_CTRL_CONNECTOR) {
            audio_desc_channel_cluster_t ret;
            ret.bNrChannels = USB_CHANNELS;
            ret.bmChannelConfig = (audio_channel_config_t)0;
            ret.iChannelNames = 0;
            return tud_audio_buffer_and_schedule_control_xfer(rhport, p_request, &ret, sizeof(ret));
        }
        return false;
    }

    if (entityID == 2) {  // feature unit
        switch (ctrlSel) {
            case AUDIO_FU_CTRL_MUTE:
                return tud_control_xfer(rhport, p_request, &mute[channelNum], 1);
            case AUDIO_FU_CTRL_VOLUME:
                if (p_request->bRequest == AUDIO_CS_REQ_CUR) {
                    return tud_control_xfer(rhport, p_request, &volume[channelNum], sizeof(volume[channelNum]));
                } else if (p_request->bRequest == AUDIO_CS_REQ_RANGE) {
                    audio_control_range_2_n_t(1) ret;
                    ret.wNumSubRanges = 1;
                    ret.subrange[0].bMin = -90;
                    ret.subrange[0].bMax = 90;
                    ret.subrange[0].bRes = 1;
                    return tud_audio_buffer_and_schedule_control_xfer(rhport, p_request, &ret, sizeof(ret));
                }
                return false;
            default:
                return false;
        }
    }

    if (entityID == 4) {  // clock source
        switch (ctrlSel) {
            case AUDIO_CS_CTRL_SAM_FREQ:
                if (p_request->bRequest == AUDIO_CS_REQ_CUR) {
                    return tud_control_xfer(rhport, p_request, &samp_freq, sizeof(samp_freq));
                } else if (p_request->bRequest == AUDIO_CS_REQ_RANGE) {
                    return tud_audio_buffer_and_schedule_control_xfer(rhport, p_request,
                        &sample_freq_rng, sizeof(sample_freq_rng));
                }
                return false;
            case AUDIO_CS_CTRL_CLK_VALID:
                return tud_control_xfer(rhport, p_request, &clk_valid, sizeof(clk_valid));
            default:
                return false;
        }
    }

    return false;
}

bool tud_audio_set_itf_close_EP_cb(uint8_t rhport, tusb_control_request_t const *p_request) {
    (void)rhport; (void)p_request;

    // The RP2040 DCD leaves the ISO endpoint in a stale state when the host
    // stops streaming, so a second open of the device hangs until replug.
    // Re-enumerate from the main loop to give the next session a clean start.
#ifdef MIC_USB_RECONNECT_ON_CLOSE
    if (stream_started) {
        // Do not disconnect immediately: the host may just be reconfiguring.
        // If it does not reopen the stream within 500 ms, re-enumerate so the
        // next session starts from a clean ISO endpoint state.
        reconnect_at_us = time_us_32() + 500000u;
        stream_started = false;
    }
#endif

#ifndef MIC_USB_NO_CAPTURE
    read_idx = min_write_index() & ~1u;
    capture_started = false;
#endif
    memset(last_frame, 0, sizeof(last_frame));
    return true;
}

//--------------------------------------------------------------------+
// Debug diagnostics over the CDC serial interface
//--------------------------------------------------------------------+

static void diag_task(void) {
    static uint32_t next_us;
    static uint32_t last_wr;
    uint32_t now = time_us_32();
    if ((int32_t)(now - next_us) < 0) return;
    next_us = now + 1000000;

    uint32_t wr = 0;
    uint32_t delta = 0;
    int32_t peak[N_LINES] = {0, 0, 0, 0};
#ifndef MIC_USB_NO_CAPTURE
    wr = min_write_index();
    delta = (wr - last_wr) & CAP_MASK;
    last_wr = wr;

    // Peak of the last few milliseconds on each data line.
    uint32_t n = delta < 480 ? delta : 480;
    for (uint line = 0; line < N_LINES; line++) {
        uint32_t w = ring_write_index(line);
        for (uint32_t i = 0; i < n; i++) {
            int32_t v = word_to_pcm24(cap_ring[line][(w - 1 - i) & CAP_MASK]);
            if (v < 0) v = -v;
            if (v > peak[line]) peak[line] = v;
        }
    }
#endif

    {
        char buf[192];
        int len = snprintf(buf, sizeof(buf),
                           "cap=%lu w/s p0=%ld p1=%ld p2=%ld p3=%ld ring=%lu pkt=%lu frames=%lu\r\n",
                           (unsigned long)delta,
                           (long)peak[0], (long)peak[1], (long)peak[2], (long)peak[3],
                           (unsigned long)wr,
                           (unsigned long)stream_packets,
                           (unsigned long)stream_frames);
        if (len > 0) {
            tud_cdc_write(buf, (size_t)len);
            tud_cdc_write_flush();
        }
    }
}

//--------------------------------------------------------------------+
// Main
//--------------------------------------------------------------------+

int main(void) {
    init_led_pins();
    init_gain();

#ifndef MIC_USB_NO_CAPTURE
    init_capture();
#endif

    samp_freq = USB_RATE;
    clk_valid = 1;
    sample_freq_rng.wNumSubRanges = 1;
    sample_freq_rng.subrange[0].bMin = USB_RATE;
    sample_freq_rng.subrange[0].bMax = USB_RATE;
    sample_freq_rng.subrange[0].bRes = 0;

    tusb_init();

    while (true) {
        tud_task();
        diag_task();

        uint32_t rt = reconnect_at_us;
        if (rt && (int32_t)(time_us_32() - rt) >= 0) {
            reconnect_at_us = 0;
            tud_disconnect();
            sleep_ms(100);
            tud_connect();
        }
    }
}
