/*
 * Real-Time Signal Monitor — CPTR 480 Final Project
 * Jeffrey Piner & Gavin Isimbi — WWU 2026 SDR board (YD-RP2040)
 *
 * Captures PCM1808 I2S audio via DMA, computes peak/RMS/clip on Core 1,
 * and reports the level over USB CDC, the SSD1306 OLED, and the WS2812 LEDs.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "hardware/clocks.h"
#include "hardware/pio.h"
#include "hardware/dma.h"
#include "hardware/irq.h"
#include "hardware/i2c.h"
#include "i2s_rx.pio.h"
#include "ws2812.pio.h"
#include "si5351.h"
#include "ssd1306.h"

/* ---------- Board pin definitions ---------- */
#define I2S_DATA_PIN   14
#define I2S_BCK_PIN    15
#define I2S_LRCK_PIN   16

#define I2S_FMT_PIN    10
#define I2S_MD1_PIN    11

#define WS2812_PIN     22   /* four addressable RGB LEDs on GPIO 22 */
#define WS2812_COUNT   4

/* ---------- Signal level thresholds (runtime-configurable via CDC) ---------- */
/* PCM1808 gives 24-bit signed samples; full scale = 0x7FFFFF = 8,388,607.
   clip_threshold defaults to ~90% of full scale; THRESH command updates it. */
#define FULL_SCALE   8388607u
static volatile uint32_t clip_threshold   = 7549741u;  /* ~90% of full scale */
static volatile uint32_t level_interval_ms = 500u;     /* CDC report interval */

/* ---------- WS2812 PIO handles (set in main, read in consumer loop) ---------- */
static PIO  ws_pio;
static uint ws_sm;

/* ---------- Audio buffers ---------- */
/* 96 stereo pairs per half-buffer = 1 ms at 96 kHz.
   Each buffer holds WORDS_PER_BUF uint32_t words interleaved L/R/L/R/...  */
#define SAMPLES_PER_HALF   96
#define WORDS_PER_BUF      (SAMPLES_PER_HALF * 2)   /* 192 x 4 bytes = 768 bytes */

static uint32_t buf_a[WORDS_PER_BUF];
static uint32_t buf_b[WORDS_PER_BUF];

/* Scratch buffer: DMA1 copies the completed ping-pong buffer here so Core 1
   can scan for the peak without touching the live capture buffers.           */
static uint32_t scratch_buf[WORDS_PER_BUF];

/* ---------- DMA channel handles ---------- */
static int dma0_ch_a, dma0_ch_b;   /* DMA0: PIO FIFO → ping-pong audio buffers */
static int dma1_ch;                 /* DMA1: completed audio buffer → scratch_buf */

/* ---------- Result struct pushed over inter-core FIFO ---------- */
typedef struct {
    uint32_t peak;    /* max absolute sample value in the buffer */
    uint32_t rms;     /* root-mean-square of all samples in the buffer */
    uint32_t clips;   /* number of samples that exceeded clip_threshold */
} signal_level_t;

/* Single static result; Core 1 fills it and pushes its address to Core 0.
   Core 0 must read the fields before the next buffer completes (~1 ms). */
static signal_level_t result;

/* ============================================================
   PIO init — identical to Lab 4
   ============================================================ */
static void i2s_rx_init(PIO pio, uint sm) {
    uint offset = pio_add_program(pio, &i2s_rx_program);
    pio_sm_config c = i2s_rx_program_get_default_config(offset);

    sm_config_set_in_pins(&c, I2S_DATA_PIN);
    sm_config_set_in_shift(&c, false, false, 32);
    sm_config_set_clkdiv(&c, 1.0f);

    pio_sm_set_consecutive_pindirs(pio, sm, I2S_DATA_PIN, 2, false);
    pio_gpio_init(pio, I2S_DATA_PIN);
    pio_gpio_init(pio, I2S_BCK_PIN);

    gpio_init(I2S_LRCK_PIN);
    gpio_set_dir(I2S_LRCK_PIN, GPIO_IN);

    pio_sm_init(pio, sm, offset, &c);
    pio_sm_set_enabled(pio, sm, true);
}

/* ============================================================
   DMA0 ping-pong configuration — ported from Lab 4
   PIO RX FIFO → buf_a / buf_b, chained A→B→A
   Do NOT start here; core1_entry() arms IRQ and starts DMA.
   ============================================================ */
static void dma0_configure(PIO pio, uint sm) {
    dma0_ch_a = dma_claim_unused_channel(true);
    dma0_ch_b = dma_claim_unused_channel(true);

    dma_channel_config ca = dma_channel_get_default_config(dma0_ch_a);
    channel_config_set_transfer_data_size(&ca, DMA_SIZE_32);
    channel_config_set_read_increment(&ca, false);
    channel_config_set_write_increment(&ca, true);
    channel_config_set_dreq(&ca, pio_get_dreq(pio, sm, false));
    channel_config_set_chain_to(&ca, dma0_ch_b);

    dma_channel_configure(dma0_ch_a, &ca,
        buf_a,
        &pio->rxf[sm],
        WORDS_PER_BUF,
        false);

    dma_channel_config cb = dma_channel_get_default_config(dma0_ch_b);
    channel_config_set_transfer_data_size(&cb, DMA_SIZE_32);
    channel_config_set_read_increment(&cb, false);
    channel_config_set_write_increment(&cb, true);
    channel_config_set_dreq(&cb, pio_get_dreq(pio, sm, false));
    channel_config_set_chain_to(&cb, dma0_ch_a);

    dma_channel_configure(dma0_ch_b, &cb,
        buf_b,
        &pio->rxf[sm],
        WORDS_PER_BUF,
        false);
}

/* ============================================================
   DMA1 configuration — memory-to-memory scratch copy
   Source and destination are reconfigured in the ISR each time.
   Do NOT start here.
   ============================================================ */
static void dma1_configure(void) {
    dma1_ch = dma_claim_unused_channel(true);

    dma_channel_config c = dma_channel_get_default_config(dma1_ch);
    channel_config_set_transfer_data_size(&c, DMA_SIZE_32);
    channel_config_set_read_increment(&c, true);
    channel_config_set_write_increment(&c, true);
    /* No DREQ: memory-to-memory runs at full bus speed by default. */
    channel_config_set_chain_to(&c, dma1_ch);  /* chain to self = no auto-chain */

    dma_channel_configure(dma1_ch, &c,
        scratch_buf,
        buf_a,          /* placeholder; overwritten per-buffer in ISR */
        WORDS_PER_BUF,
        false);
}

/* ============================================================
   DMA1 ISR (DMA_IRQ_1) — runs on Core 1
   Fires when the scratch buffer copy is complete.
   Scans scratch_buf for the peak absolute sample value and
   pushes the result to Core 0 via the inter-core FIFO.
   ============================================================ */
static void dma1_irq_handler(void) {
    dma_channel_acknowledge_irq1(dma1_ch);

    uint32_t peak   = 0;
    uint32_t clips  = 0;
    uint64_t sum_sq = 0;
    uint32_t thresh = clip_threshold;

    for (int i = 0; i < WORDS_PER_BUF; i++) {
        /* PCM1808 delivers 24 valid bits in bits[31:8]; sign-extend by shifting. */
        int32_t s     = (int32_t)scratch_buf[i] >> 8;
        uint32_t abs_s = s < 0 ? (uint32_t)(-s) : (uint32_t)s;
        if (abs_s > peak)    peak = abs_s;
        if (abs_s >= thresh) clips++;
        sum_sq += (uint64_t)abs_s * abs_s;
    }

    result.peak  = peak;
    result.rms   = (uint32_t)sqrtf((float)(sum_sq / WORDS_PER_BUF));
    result.clips = clips;

    /* Push pointer to the result struct; Core 0 reads it before the next buffer. */
    multicore_fifo_push_timeout_us((uint32_t)(uintptr_t)&result, 0);
}

/* ============================================================
   DMA0 ISR (DMA_IRQ_0) — runs on Core 1
   Fires ~1000 times/sec (once per 1 ms half-buffer fill).
   Re-arms the completed DMA0 channel, then kicks off DMA1 to
   copy the completed buffer into scratch_buf.
   ============================================================ */
static void dma0_irq_handler(void) {
    uint32_t *completed_buf = NULL;

    if (dma_channel_get_irq0_status(dma0_ch_a)) {
        dma_channel_acknowledge_irq0(dma0_ch_a);
        dma_channel_set_write_addr(dma0_ch_a, buf_a, false);
        dma_channel_set_trans_count(dma0_ch_a, WORDS_PER_BUF, false);
        completed_buf = buf_a;
    }

    if (dma_channel_get_irq0_status(dma0_ch_b)) {
        dma_channel_acknowledge_irq0(dma0_ch_b);
        dma_channel_set_write_addr(dma0_ch_b, buf_b, false);
        dma_channel_set_trans_count(dma0_ch_b, WORDS_PER_BUF, false);
        completed_buf = buf_b;
    }

    if (completed_buf) {
        /* Point DMA1 at the just-completed buffer and fire it. */
        dma_channel_set_read_addr(dma1_ch, completed_buf, false);
        dma_channel_set_write_addr(dma1_ch, scratch_buf, false);
        dma_channel_set_trans_count(dma1_ch, WORDS_PER_BUF, true);  /* true = start */
    }
}

/* ============================================================
   WS2812 helpers
   ============================================================ */

/* Send one GRB color to all WS2812_COUNT LEDs.
   WS2812 wire format: 24-bit GRB, MSB first, left-justified in a 32-bit word. */
static void ws2812_set_all(uint8_t r, uint8_t g, uint8_t b) {
    uint32_t grb = ((uint32_t)g << 24) | ((uint32_t)r << 16) | ((uint32_t)b << 8);
    for (int i = 0; i < WS2812_COUNT; i++) {
        pio_sm_put_blocking(ws_pio, ws_sm, grb);
    }
}

/* Map a peak value (0 .. FULL_SCALE) to LED brightness:
   - Above CLIP_THRESHOLD: solid red (clipping indicator)
   - Otherwise: cyan scaled linearly from off to full brightness             */
static void ws2812_update_peak(uint32_t peak) {
    uint32_t thresh = clip_threshold;
    if (peak >= thresh) {
        ws2812_set_all(255, 0, 0);
    } else {
        uint8_t brightness = (uint8_t)((peak * 255u) / thresh);
        ws2812_set_all(0, brightness, brightness);
    }
}

/* ============================================================
   CDC command parser — Core 0
   Handles lines received over USB CDC serial.
   Recognized commands:
     THRESH,<value>   — set the clipping threshold (0 .. FULL_SCALE)
     INTERVAL,<ms>    — set the LEVEL report interval in milliseconds
   ============================================================ */
static void parse_command(const char *cmd) {
    unsigned long val;
    if (sscanf(cmd, "THRESH,%lu", &val) == 1) {
        clip_threshold = (uint32_t)val;
        printf("OK THRESH=%lu\r\n", val);
    } else if (sscanf(cmd, "INTERVAL,%lu", &val) == 1) {
        level_interval_ms = (uint32_t)val;
        printf("OK INTERVAL=%lu\r\n", val);
    } else {
        printf("ERR unknown: %s\r\n", cmd);
    }
}

/* ============================================================
   Core 1 entry
   Registers both DMA IRQs on Core 1's NVIC, then starts DMA0.
   ============================================================ */
static void core1_entry(void) {
    multicore_fifo_drain();

    /* DMA_IRQ_0: fires when a DMA0 audio capture buffer completes. */
    dma_channel_set_irq0_enabled(dma0_ch_a, true);
    dma_channel_set_irq0_enabled(dma0_ch_b, true);
    irq_set_exclusive_handler(DMA_IRQ_0, dma0_irq_handler);
    irq_set_enabled(DMA_IRQ_0, true);

    /* DMA_IRQ_1: fires when DMA1 finishes copying into scratch_buf. */
    dma_channel_set_irq1_enabled(dma1_ch, true);
    irq_set_exclusive_handler(DMA_IRQ_1, dma1_irq_handler);
    irq_set_enabled(DMA_IRQ_1, true);

    /* Start channel A. A chains to B, B chains back to A, forever. */
    dma_channel_start(dma0_ch_a);

    while (true) {
        tight_loop_contents();
    }
}

/* ============================================================
   main — Core 0
   ============================================================ */
int main(void) {
    stdio_init_all();
    while (!stdio_usb_connected()) { sleep_ms(10); }
    sleep_ms(500);
    printf("Final Project — Real-Time Signal Monitor\n");

    /* Drive FMT and MD1 before enabling SCKI so PCM1808 latches mode pins correctly. */
    gpio_init(I2S_FMT_PIN);
    gpio_set_dir(I2S_FMT_PIN, GPIO_OUT);
    gpio_put(I2S_FMT_PIN, 0);

    gpio_init(I2S_MD1_PIN);
    gpio_set_dir(I2S_MD1_PIN, GPIO_OUT);
    gpio_put(I2S_MD1_PIN, 1);

    /* Si5351a: provide SCKI to PCM1808 at 24.576 MHz via CLK2.
       I2C on GPIO 12 (SDA) and GPIO 13 (SCL), shared with OLED (added later). */
    i2c_init(i2c0, 400 * 1000);
    gpio_set_function(12, GPIO_FUNC_I2C);
    gpio_set_function(13, GPIO_FUNC_I2C);
    gpio_pull_up(12);
    gpio_pull_up(13);

    bool si_ok = si5351_init(i2c0);
    uint32_t scki_hz = 0;
    if (!si_ok) {
        printf("Si5351a init FAILED\n");
    } else {
        scki_hz = si5351_set_clk2_hz(i2c0, 24576000);
        printf("Si5351a CLK2 (SCKI) = %u Hz\n", (unsigned)scki_hz);
    }

    /* OLED: shares the I2C bus already initialized above. */
    ssd1306_init(i2c0);
    ssd1306_puts(0, 0, "Signal Monitor");
    ssd1306_puts(1, 0, "Waiting...");
    ssd1306_flush();

    /* WS2812 LEDs on PIO1 — must be initialized before Core 1 starts so the LEDs
       are ready by the time the first peak arrives from the inter-core FIFO.     */
    ws_pio = pio1;
    ws_sm  = pio_claim_unused_sm(ws_pio, true);
    uint ws_offset = pio_add_program(ws_pio, &ws2812_program);
    ws2812_program_init(ws_pio, ws_sm, ws_offset, WS2812_PIN, 800000.f, false);
    ws2812_set_all(0, 0, 0);   /* start with all LEDs off */

    /* Start PIO I2S receiver on PIO0. */
    PIO pio = pio0;
    uint sm = pio_claim_unused_sm(pio, true);
    i2s_rx_init(pio, sm);

    /* Configure DMA0 ping-pong and DMA1 scratch copy. */
    dma0_configure(pio, sm);
    dma1_configure();

    /* Launch Core 1: it arms both DMA IRQs on its own NVIC and starts DMA0. */
    multicore_launch_core1(core1_entry);

    /* Core 0 consumer loop */
    uint32_t  ptr_raw;
    uint32_t  heartbeat    = 0;
    uint32_t  last_oled_ms = 0;
    uint32_t  last_lvl_ms  = 0;
    char      cmd_buf[32];
    int       cmd_len      = 0;

    while (true) {

        /* --- CDC command input (non-blocking) --- */
        int ch = getchar_timeout_us(0);
        if (ch != PICO_ERROR_TIMEOUT) {
            if (ch == '\n' || ch == '\r') {
                if (cmd_len > 0) {
                    cmd_buf[cmd_len] = '\0';
                    parse_command(cmd_buf);
                    cmd_len = 0;
                }
            } else if (cmd_len < (int)sizeof(cmd_buf) - 1) {
                cmd_buf[cmd_len++] = (char)ch;
            }
        }

        /* --- Audio peak result from Core 1 --- */
        if (multicore_fifo_pop_timeout_us(10000, &ptr_raw)) {
            signal_level_t *lvl = (signal_level_t *)(uintptr_t)ptr_raw;
            uint32_t peak  = lvl->peak;
            uint32_t rms   = lvl->rms;
            uint32_t clips = lvl->clips;

            ws2812_update_peak(peak);

            uint32_t now_ms = to_ms_since_boot(get_absolute_time());

            /* Rate-limit OLED updates to ~10 Hz to avoid congesting the I2C bus. */
            if (now_ms - last_oled_ms >= 100) {
                last_oled_ms = now_ms;
                char line_peak[20], line_rms[20];
                const char *status = (peak >= clip_threshold) ? "CLIP" : "  OK";
                snprintf(line_peak, sizeof(line_peak), "PEAK:%7lu", (unsigned long)peak);
                snprintf(line_rms,  sizeof(line_rms),  "RMS: %7lu", (unsigned long)rms);
                ssd1306_clear();
                ssd1306_puts(0, 0, "Signal Monitor");
                ssd1306_puts(2, 0, line_peak);
                ssd1306_puts(3, 0, line_rms);
                ssd1306_puts(5, 0, status);
                ssd1306_flush();
            }

            /* Rate-limited CDC LEVEL report. */
            if (now_ms - last_lvl_ms >= level_interval_ms) {
                last_lvl_ms = now_ms;
                printf("LEVEL,%lu,%lu,%lu\r\n",
                       (unsigned long)peak,
                       (unsigned long)rms,
                       (unsigned long)clips);
            }

        } else {
            if (++heartbeat >= 100) {
                heartbeat = 0;
                printf("waiting for audio...  si5351=%s scki=%u Hz\r\n",
                       si_ok ? "OK" : "FAILED", (unsigned)scki_hz);
            }
        }
    }
}
