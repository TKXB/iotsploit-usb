#ifndef USBSCPI_EXAMPLES_FILE_XFER_H
#define USBSCPI_EXAMPLES_FILE_XFER_H

#include <stddef.h>
#include <stdint.h>

#include "usbscpi/usbscpi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Maximum single DATA:WRITE block size accepted by the server (64 KiB).
 * Larger files are uploaded by sending multiple DATA:WRITE blocks while the
 * file is open in WRITE or APPEND mode. */
#define FILE_XFER_MAX_BLOCK_LEN 65536u

/* Cap FILE:READ? payload so `#44000<payload>\n` fits inside the 4096-byte TCP MTU. */
#define FILE_XFER_READ_CAP 4000u

typedef enum {
    FILE_XFER_IDLE = 0,
    FILE_XFER_READ,
    FILE_XFER_WRITE,
    FILE_XFER_APPEND,
} file_xfer_mode_t;

/* Open `path` in READ, WRITE (create/truncate), or APPEND (create/append) mode.
 * Closes any previously open file first. Returns 0 on success, -1 on error. */
int file_xfer_open(const char *path, file_xfer_mode_t mode);

/* Close the currently open file (if any). Returns 0 on success, -1 on close error. */
int file_xfer_close(void);

/* Close any open file on server shutdown. */
void file_xfer_cleanup(void);

/* Current file transfer mode (IDLE, READ, WRITE, APPEND). */
file_xfer_mode_t file_xfer_mode(void);

/* File size in bytes. If `opt_path` is non-NULL and non-empty, stats that path;
 * otherwise stats the currently open file. Returns 0 on success, -1 on error. */
int file_xfer_size(const char *opt_path, uint64_t *out_size);

/* Seek to byte `offset` in the currently open file. Returns 0 on success. */
int file_xfer_seek(uint64_t offset);

/* Remove a file. Returns 0 on success, -1 on error. */
int file_xfer_delete(const char *path);

/* Compute standard IEEE 802.3 CRC-32 of `path` without external libraries.
 * Returns 0 on success, -1 if the file could not be read. */
int file_xfer_crc32(const char *path, uint32_t *out_crc);

/* usbscpi_config_t block / data callbacks for DATA:WRITE, DATA:READ?,
 * DATA:COUNt?, DATA:FREE?, and FILE:READ?. */
int    file_xfer_on_block_begin(void *user, size_t total_len);
int    file_xfer_on_block_data(void *user, const uint8_t *data, size_t len);
int    file_xfer_on_block_end(void *user, size_t total_len);
size_t file_xfer_data_avail(void *user);
size_t file_xfer_data_read(void *user, uint8_t *buf, size_t len);
size_t file_xfer_data_free(void *user);

/* ---------- SCPI command handlers & descriptor macro ---------- */

scpi_result_t file_xfer_cmd_open(scpi_t *scpi);
scpi_result_t file_xfer_cmd_close(scpi_t *scpi);
scpi_result_t file_xfer_cmd_state(scpi_t *scpi);
scpi_result_t file_xfer_cmd_size(scpi_t *scpi);
scpi_result_t file_xfer_cmd_seek(scpi_t *scpi);
scpi_result_t file_xfer_cmd_read(scpi_t *scpi);
scpi_result_t file_xfer_cmd_delete(scpi_t *scpi);
scpi_result_t file_xfer_cmd_crc32(scpi_t *scpi);

extern const usbscpi_param_desc_t file_xfer_open_params[2];
extern const usbscpi_param_desc_t file_xfer_path_params[1];
extern const usbscpi_param_desc_t file_xfer_opt_path_params[1];
extern const usbscpi_param_desc_t file_xfer_seek_params[1];
extern const usbscpi_param_desc_t file_xfer_read_params[1];

#define FILE_XFER_COMMANDS(CMD, ALIAS)                                                       \
    CMD("FILE:OPEN",   file_xfer_cmd_open,   "command", "Open file for READ, WRITE or APPEND", \
        USBSCPI_PARAMS(file_xfer_open_params), "none")                                       \
    CMD("FILE:CLOSe",  file_xfer_cmd_close,  "command", "Close currently open file",         \
        USBSCPI_NO_PARAMS, "none")                                                           \
    CMD("FILE:STATe?", file_xfer_cmd_state,  "query",   "IDLE, READ, WRITE or APPEND",       \
        USBSCPI_NO_PARAMS, "string")                                                         \
    CMD("FILE:SIZE?",  file_xfer_cmd_size,   "query",   "File size in bytes",                \
        USBSCPI_PARAMS(file_xfer_opt_path_params), "u64")                                    \
    CMD("FILE:SEEK",   file_xfer_cmd_seek,   "command", "Seek to byte offset in open file",  \
        USBSCPI_PARAMS(file_xfer_seek_params), "none")                                       \
    CMD("FILE:READ?",  file_xfer_cmd_read,   "block",   "Read up to N bytes from open file as binary block", \
        USBSCPI_PARAMS(file_xfer_read_params), "block")                                      \
    CMD("FILE:DELete", file_xfer_cmd_delete, "command", "Delete a file on the target",       \
        USBSCPI_PARAMS(file_xfer_path_params), "none")                                       \
    CMD("FILE:CRC32?", file_xfer_cmd_crc32,  "query",   "CRC-32 checksum of a file",         \
        USBSCPI_PARAMS(file_xfer_path_params), "u32")

#ifdef __cplusplus
}
#endif

#endif /* USBSCPI_EXAMPLES_FILE_XFER_H */
