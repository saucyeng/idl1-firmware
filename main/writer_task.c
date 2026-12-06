/* Single-consumer SD writer — see writer_task.h. */

#include "writer_task.h"

#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "diag_log.h"
#include "sd_logger.h"

static const char *TAG = "writer";

#define WRITER_FLUSH_PERIOD_US (1000 * 1000)   /* durability flush cadence (~1 s) */

static RingbufHandle_t s_rb   = NULL;
static TaskHandle_t    s_task = NULL;
/* Held by the writer task around each receive/append/return, and by
 * idl0_writer_release() while it deletes the buffer — so the buffer is
 * never deleted under the writer. Producers never take it (the logging hot
 * path stays lock-free); they only run during sessions, and a session
 * never overlaps a release (WiFi mode). */
static SemaphoreHandle_t s_rb_lock = NULL;

/* Tasks waiting in release/restore for s_rb_lock. The writer (priority 5)
 * gives the lock and takes it straight back, and a FreeRTOS mutex is not
 * handed to a waiter on give, so a lower-priority waiter never got it: the
 * button task (priority 4) hung in idl0_writer_restore() at session start
 * for good (2026-10-21, JTAG backtrace). While this is non-zero the writer
 * sleeps one tick after each give to let the waiter in. Zero all through a
 * session, so the logging path is unchanged. */
static volatile uint32_t s_rb_waiters;

static void rb_lock_take_waiting(void)
{
    __atomic_add_fetch(&s_rb_waiters, 1, __ATOMIC_SEQ_CST);
    xSemaphoreTake(s_rb_lock, portMAX_DELAY);
    __atomic_sub_fetch(&s_rb_waiters, 1, __ATOMIC_SEQ_CST);
}

/* T05 diag: idl0_sd_append failures, counted not logged per-item — the writer
 * is the sole consumer draining at producer batch rate (~20 ms); a per-item
 * ESP_LOGW would throttle the pipeline during the very failure it reports.
 * Plain uint32_t — single-core chip, increment-only diagnostics. */
static uint32_t s_append_fail_count;
static bool     s_append_fail_logged;  /* true once ESP_LOGW fired for this failing run */

/* T04: latched once an append failure lines up with SD FULL/ERROR. Written
 * only here (writer task); read by idl0_writer_sd_fault() from the esp_timer
 * task (status.c's 1 Hz publish callback). volatile makes that cross-task
 * read see the write promptly; no atomics needed for the bool itself — the
 * C6 is single-core, so a plain bool store/load can't tear. */
static volatile bool s_sd_fault;

/* Slow SD operations (2026-12-05 stall hunt): an append or flush longer
 * than WRITER_SLOW_OP_US, with its stage times, so a stalled IMU pass in
 * idl0_debug.log can be matched to the SD call that ran at the same time
 * (both stamp esp_timer). RAM only during a session; written by
 * idl0_writer_diag_flush() after the session file closes. */
#define WRITER_SLOW_OP_US  50000   /* us; a normal append is well under 1 ms,
                                    * a cluster write-through a few ms */
#define WRITER_SLOW_OP_MAX 32      /* kept per session; the rest only counted */
typedef struct {
    int64_t             start_us;   /* esp_timer at the call */
    uint32_t            dur_us;
    bool                is_flush;   /* idl0_sd_flush, else idl0_sd_append */
    idl0_sd_op_timing_t stages;
} writer_slow_op_t;
static writer_slow_op_t s_slow[WRITER_SLOW_OP_MAX];
static uint32_t         s_slow_count;   /* all slow ops this session */
static uint32_t         s_slowest_us;   /* longest append or flush this session */

static void note_op(int64_t start_us, bool is_flush)
{
    const uint32_t dur = (uint32_t)(esp_timer_get_time() - start_us);
    if (dur > s_slowest_us) s_slowest_us = dur;
    if (dur < WRITER_SLOW_OP_US) return;
    if (s_slow_count < WRITER_SLOW_OP_MAX) {
        s_slow[s_slow_count] = (writer_slow_op_t){
            .start_us = start_us, .dur_us = dur, .is_flush = is_flush,
            .stages = idl0_sd_last_op_timing(),
        };
    }
    s_slow_count++;
}

static void writer_task_fn(void *arg)
{
    (void)arg;
    int64_t last_flush_us = esp_timer_get_time();
    for (;;) {
        xSemaphoreTake(s_rb_lock, portMAX_DELAY);
        RingbufHandle_t rb = s_rb;
        if (rb == NULL) {
            /* Released for WiFi mode: idle until it comes back. */
            xSemaphoreGive(s_rb_lock);
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        size_t item_size = 0;
        void *item = xRingbufferReceive(rb, &item_size, pdMS_TO_TICKS(100));
        if (item != NULL) {
            const int64_t t_append = esp_timer_get_time();
            const bool appended = idl0_sd_append((const uint8_t *)item, item_size);
            note_op(t_append, false);
            if (appended) {
                s_append_fail_logged = false;
            } else {
                s_append_fail_count++;
                if (!s_append_fail_logged) {
                    /* One ESP_LOGW per transition into the failing state, not
                     * per failed append (T05) — the running total reaches the
                     * session-end diag summary via
                     * idl0_writer_diag_append_failures(). */
                    ESP_LOGW(TAG, "append failing (%u bytes) — further failures counted silently",
                             (unsigned)item_size);
                    s_append_fail_logged = true;
                }
                /* T04: an append failure while the card reads FULL or ERROR
                 * means the session can no longer log — latch the fault so
                 * the status timer stops the session and reports it over BLE
                 * (§10.2 / A7). Any other append failure (e.g. a transient
                 * SPI error state hasn't caught up to yet) leaves the flag
                 * alone. */
                idl0_sd_state_t sd_state = idl0_sd_state();
                if (sd_state == IDL0_SD_FULL || sd_state == IDL0_SD_ERROR) {
                    s_sd_fault = true;
                }
            }
            vRingbufferReturnItem(rb, item);
        }
        xSemaphoreGive(s_rb_lock);
        if (s_rb_waiters != 0) {
            vTaskDelay(1);   /* let a lower-priority release/restore take it */
        }
        /* Periodic durability flush + fsync. idl0_sd_append fills a 16 KB
         * cluster buffer without flushing (so it doesn't hold the shared SPI
         * bus on every batch); idl0_sd_flush pushes that buffer through AND
         * fsyncs the directory entry, so a power loss costs at most ~1 s of
         * samples and the on-disk file SIZE never freezes mid-session — FATFS
         * otherwise commits the size only at close (§10.2 / §5.3). No-op when
         * no session file is open. */
        const int64_t now_us = esp_timer_get_time();
        if (now_us - last_flush_us >= WRITER_FLUSH_PERIOD_US) {
            if (idl0_sd_flush()) note_op(now_us, true);   /* false: no file open */
            last_flush_us = now_us;
        }
    }
}

bool idl0_writer_init(void)
{
    if (s_task != NULL) {
        return true;
    }
    s_rb_lock = xSemaphoreCreateMutex();
    if (s_rb_lock == NULL) {
        ESP_LOGE(TAG, "lock create failed");
        return false;
    }
    s_rb = xRingbufferCreate(IDL0_WRITER_BUFFER_BYTES, RINGBUF_TYPE_NOSPLIT);
    if (s_rb == NULL) {
        ESP_LOGE(TAG, "ring buffer alloc failed");
        return false;
    }
    BaseType_t ok = xTaskCreate(writer_task_fn, "writer", 4096, NULL, 5, &s_task);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "xTaskCreate failed");
        return false;
    }
    ESP_LOGI(TAG, "writer task up (%u-byte buffer)", IDL0_WRITER_BUFFER_BYTES);
    return true;
}

void idl0_writer_release(void)
{
    if (s_rb_lock == NULL) {
        return;
    }
    rb_lock_take_waiting();
    if (s_rb != NULL) {
        RingbufHandle_t rb = s_rb;
        s_rb = NULL;
        vRingbufferDelete(rb);
        ESP_LOGI(TAG, "ring buffer released (WiFi mode)");
    }
    xSemaphoreGive(s_rb_lock);
}

bool idl0_writer_restore(void)
{
    if (s_rb_lock == NULL) {
        return false;
    }
    rb_lock_take_waiting();
    if (s_rb == NULL) {
        s_rb = xRingbufferCreate(IDL0_WRITER_BUFFER_BYTES, RINGBUF_TYPE_NOSPLIT);
        if (s_rb == NULL) {
            ESP_LOGE(TAG, "ring buffer re-create failed");
        } else {
            ESP_LOGI(TAG, "ring buffer restored");
        }
    }
    bool ok = s_rb != NULL;
    xSemaphoreGive(s_rb_lock);
    return ok;
}

bool idl0_writer_submit(const uint8_t *buf, size_t len)
{
    if (s_rb == NULL) {
        return false;
    }
    /* Drop on full — never block the producer. SESSION_END uses a longer
     * timeout via _drain (caller's responsibility). No log here: the IMU task
     * accounts for the drop and reports a count in its 5 s diag line — a
     * per-drop ESP_LOGW floods the console and feeds back into more drops. */
    BaseType_t sent = xRingbufferSend(s_rb, buf, len, 0);
    if (sent != pdTRUE) {
        return false;
    }
    return true;
}

bool idl0_writer_drain(uint32_t timeout_ms)
{
    if (s_rb == NULL) {
        return true;
    }
    uint32_t elapsed = 0;
    while (elapsed < timeout_ms) {
        UBaseType_t items = 0;
        vRingbufferGetInfo(s_rb, NULL, NULL, NULL, NULL, &items);
        if (items == 0) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
        elapsed += 10;
    }
    ESP_LOGW(TAG, "drain timeout (%u ms) — items still queued", (unsigned)timeout_ms);
    return false;
}

uint32_t idl0_writer_diag_append_failures(void)
{
    return s_append_fail_count;
}

void idl0_writer_diag_reset(void)
{
    s_append_fail_count  = 0;
    s_append_fail_logged = false;
    memset(s_slow, 0, sizeof(s_slow));
    s_slow_count = 0;
    s_slowest_us = 0;
}

void idl0_writer_diag_flush(void)
{
    const uint32_t kept = s_slow_count < WRITER_SLOW_OP_MAX ? s_slow_count : WRITER_SLOW_OP_MAX;
    for (uint32_t k = 0; k < kept; k++) {
        const writer_slow_op_t *o = &s_slow[k];
        idl0_diag_log_event(
            "SD slow %s at_ms=%lld %lu ms: lock %lu write %lu sync %lu free %lu ms",
            o->is_flush ? "flush" : "append", (long long)(o->start_us / 1000),
            (unsigned long)(o->dur_us / 1000),
            (unsigned long)(o->stages.lock_us / 1000), (unsigned long)(o->stages.write_us / 1000),
            (unsigned long)(o->stages.sync_us / 1000), (unsigned long)(o->stages.free_us / 1000));
    }
    idl0_diag_log_event("SD slow ops=%lu over %d ms (%lu listed), slowest %lu ms",
                        (unsigned long)s_slow_count, WRITER_SLOW_OP_US / 1000,
                        (unsigned long)kept, (unsigned long)(s_slowest_us / 1000));
}

bool idl0_writer_sd_fault(void)
{
    return s_sd_fault;
}

void idl0_writer_clear_sd_fault(void)
{
    s_sd_fault = false;
}
