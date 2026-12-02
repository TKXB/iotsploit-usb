#ifndef USBSCPI_EXAMPLES_SYS_EXEC_H
#define USBSCPI_EXAMPLES_SYS_EXEC_H

#include <stddef.h>
#include <stdint.h>

#include "usbscpi/usbscpi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Keep payload well inside the 4096-byte TCP SCPI MTU so the IEEE 488.2
 * definite-length block header ("#44000" + payload + "\n") always fits. */
#define SYS_EXEC_BUF_CAP 4000u

/* Default synchronous timeout for SYSTem:EXEC? "<cmd>" (milliseconds). */
#define SYS_EXEC_DEFAULT_TIMEOUT_MS 5000u

typedef enum {
    SYS_EXEC_IDLE = 0,
    SYS_EXEC_RUNNING,
    SYS_EXEC_DONE,
    SYS_EXEC_FAILED,
} sys_exec_state_t;

/* Spawn a shell command asynchronously (POSIX: `/bin/sh -c <cmd>` in its own
 * process group; Windows: `cmd.exe /C <cmd>` in a job object when available).
 * Stops any previously running command and clears the output buffer.
 * Returns 0 on success, -1 on spawn/pipe error. */
int sys_exec_start(const char *cmd);

/* Run a shell command synchronously up to `timeout_ms` milliseconds.
 * Captures stdout+stderr into the internal buffer and records exit code.
 * If the command times out, kills the child tree and sets exit code -124.
 * Returns 0 if the command ran (regardless of its exit status), -1 on spawn error. */
int sys_exec_run_sync(const char *cmd, uint32_t timeout_ms);

/* Non-blocking poll: drains pipe and reaps child if exited. */
sys_exec_state_t sys_exec_poll(void);

/* Stop any running command and reap it. */
void sys_exec_stop(void);

/* Stop any running command, clear output buffer, reset state to IDLE. */
void sys_exec_clear(void);

/* Clean up on server exit. */
void sys_exec_cleanup(void);

/* Last exit code: 0 on success, non-zero on failure, -124 on timeout,
 * or -signum if terminated by signal. */
int32_t sys_exec_exit_code(void);

/* Pointer and byte length of captured stdout+stderr buffer. */
const uint8_t *sys_exec_output(size_t *out_len);

/* Returns 1 once per FAILED job transition so STATe? can queue an SCPI error
 * without repeating it on subsequent polls. */
int sys_exec_take_error_latch(void);

/* ---------- SCPI command handlers & descriptor macro ---------- */

scpi_result_t sys_exec_cmd_sync(scpi_t *scpi);
scpi_result_t sys_exec_cmd_start(scpi_t *scpi);
scpi_result_t sys_exec_cmd_stop(scpi_t *scpi);
scpi_result_t sys_exec_cmd_state(scpi_t *scpi);
scpi_result_t sys_exec_cmd_code(scpi_t *scpi);
scpi_result_t sys_exec_cmd_output(scpi_t *scpi);
scpi_result_t sys_exec_cmd_clear(scpi_t *scpi);

extern const usbscpi_param_desc_t sys_exec_params[1];

#define SYS_EXEC_COMMANDS(CMD, ALIAS)                                                        \
    CMD("SYSTem:EXEC?",        sys_exec_cmd_sync,   "block",   "Execute a shell command and return output block", \
        USBSCPI_PARAMS(sys_exec_params), "block")                                            \
    CMD("SYSTem:EXEC:STARt",   sys_exec_cmd_start,  "command", "Start a shell command asynchronously", \
        USBSCPI_PARAMS(sys_exec_params), "none")                                             \
    CMD("SYSTem:EXEC:STOP",    sys_exec_cmd_stop,   "command", "Stop the running shell command", \
        USBSCPI_NO_PARAMS, "none")                                                           \
    CMD("SYSTem:EXEC:STATe?",  sys_exec_cmd_state,  "query",   "IDLE, RUNNING, DONE or FAILED", \
        USBSCPI_NO_PARAMS, "string")                                                         \
    CMD("SYSTem:EXEC:CODE?",   sys_exec_cmd_code,   "query",   "Exit code of the shell command", \
        USBSCPI_NO_PARAMS, "i32")                                                            \
    CMD("SYSTem:EXEC:OUTPut?", sys_exec_cmd_output, "block",   "Read captured stdout/stderr as a binary block", \
        USBSCPI_NO_PARAMS, "block")                                                          \
    CMD("SYSTem:EXEC:CLEar",   sys_exec_cmd_clear,  "command", "Clear command output and reset state", \
        USBSCPI_NO_PARAMS, "none")

#ifdef __cplusplus
}
#endif

#endif /* USBSCPI_EXAMPLES_SYS_EXEC_H */
