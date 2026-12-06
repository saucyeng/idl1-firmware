/* Single-consumer SD writer.
 *
 * Sensor tasks (gps_task, imu_task, …) submit records into the ring
 * buffer; one writer_task drains it and calls idl0_sd_append. Only one
 * task ever touches the open SD file — no per-record SD mutex needed
 * outside sd_logger itself.
 *
 * Buffer absorbs SD-write latency transients without dropping records. 64 KB
 * is ~3 s of one IMU at 833 Hz (~20 KB/s) or ~1 s of three — enough to ride out
 * the fresh-file FAT-allocation slowness at session start that was overflowing
 * the old 16 KB ring in the first few seconds.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define IDL0_WRITER_BUFFER_BYTES (64 * 1024)

/* Create the ring buffer and start the writer task. Idempotent. */
bool idl0_writer_init(void);

/* Submit a fully-framed record. Drops on backpressure (returns false) —
 * sensor producers are expected to count+continue on drop (no per-drop log
 * on the logging path; see each producer's own diag-drop accessor). */
bool idl0_writer_submit(const uint8_t *buf, size_t len);

/* Block up to `timeout_ms` for the buffer to drain. Returns true if
 * empty, false on timeout. */
bool idl0_writer_drain(uint32_t timeout_ms);

/* Hands the ring buffer's 64 KB back to the heap while WiFi mode is up
 * (2026-10-16: with WiFi + BLE + the HTTP server the logger ran out of
 * memory and SD reads for /download failed). Sessions cannot run in WiFi
 * mode (SPEC §7.2 mutex), so nothing submits meanwhile. Blocks until the
 * writer task has let go of the buffer (<= ~100 ms). Idempotent. */
void idl0_writer_release(void);

/* Re-creates the ring buffer after idl0_writer_release(). Called when WiFi
 * mode ends, and again by idl0_session_start() if that failed. Returns
 * true when the buffer exists. */
bool idl0_writer_restore(void);

/* Diagnostic accessor (T05): count of idl0_sd_append failures since the last
 * idl0_writer_diag_reset() call. Units: count (failed appends). */
uint32_t idl0_writer_diag_append_failures(void);

/* Zero the append-failure counter. Called by the session layer at
 * idl0_session_start() so each session's summary starts from zero. */
void idl0_writer_diag_reset(void);

/* Write this session's slow SD operations (append or flush over 50 ms, with
 * stage times) to idl0_debug.log. Called by the session layer at stop, after
 * the session file closes, so it never contends with session SD writes. */
void idl0_writer_diag_flush(void);

/* T04: true once an idl0_sd_append failure has been observed while
 * idl0_sd_state() reads IDL0_SD_FULL or IDL0_SD_ERROR. Polled by the 1 Hz
 * status timer (status.c) to trigger stop-and-report (§10.2 / A7). */
bool idl0_writer_sd_fault(void);

/* Clear the SD-fault flag. Called by idl0_session_start() alongside the
 * other diag resets so each session starts fault-free. */
void idl0_writer_clear_sd_fault(void);
