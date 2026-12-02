/*
 * Cross-platform file upload and download backend shared by examples/daemon
 * and examples/linux-pi5.
 *
 * Plugs directly into usbscpi's built-in binary block streaming callbacks
 * (DATA:WRITE #<N><len><bytes> and DATA:READ? <len> / FILE:READ? <len>) so
 * arbitrary binary files (containing NUL, CR, LF, '#') transfer cleanly in
 * chunks without dynamic allocation.
 */

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <limits.h>
#include <sys/stat.h>
#else
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include "file_xfer.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static int              s_fd   = -1;
static file_xfer_mode_t s_mode = FILE_XFER_IDLE;
static uint8_t          s_read_buf[FILE_XFER_READ_CAP];

int file_xfer_close(void) {
    int rc = 0;
    if (s_fd >= 0) {
#if defined(_WIN32)
        if (_close(s_fd) != 0) {
            rc = -1;
        }
#else
        if (close(s_fd) != 0) {
            rc = -1;
        }
#endif
        s_fd = -1;
    }
    s_mode = FILE_XFER_IDLE;
    return rc;
}

void file_xfer_cleanup(void) {
    (void)file_xfer_close();
}

int file_xfer_open(const char *path, file_xfer_mode_t mode) {
    if (!path || path[0] == '\0' || mode == FILE_XFER_IDLE) {
        return -1;
    }
    (void)file_xfer_close();

#if defined(_WIN32)
    int flags = _O_BINARY | _O_NOINHERIT;
    switch (mode) {
    case FILE_XFER_READ:
        flags |= _O_RDONLY;
        break;
    case FILE_XFER_WRITE:
        flags |= _O_WRONLY | _O_CREAT | _O_TRUNC;
        break;
    case FILE_XFER_APPEND:
        flags |= _O_WRONLY | _O_CREAT | _O_APPEND;
        break;
    case FILE_XFER_IDLE:
    default:
        return -1;
    }

    int fd = _open(path, flags, _S_IREAD | _S_IWRITE);
#else
    int flags = 0;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    switch (mode) {
    case FILE_XFER_READ:
        flags |= O_RDONLY;
        break;
    case FILE_XFER_WRITE:
        flags |= O_WRONLY | O_CREAT | O_TRUNC;
        break;
    case FILE_XFER_APPEND:
        flags |= O_WRONLY | O_CREAT | O_APPEND;
        break;
    case FILE_XFER_IDLE:
    default:
        return -1;
    }

    int fd = open(path, flags, 0644);
#endif
    if (fd < 0) {
        return -1;
    }
    s_fd   = fd;
    s_mode = mode;
    return 0;
}

file_xfer_mode_t file_xfer_mode(void) {
    return s_mode;
}

int file_xfer_size(const char *opt_path, uint64_t *out_size) {
    if (!out_size) {
        return -1;
    }
#if defined(_WIN32)
    struct _stat64 st;
    if (opt_path && opt_path[0] != '\0') {
        if (_stat64(opt_path, &st) != 0) {
            return -1;
        }
    } else if (s_fd >= 0) {
        if (_fstat64(s_fd, &st) != 0) {
            return -1;
        }
    } else {
        return -1;
    }
#else
    struct stat st;
    if (opt_path && opt_path[0] != '\0') {
        if (stat(opt_path, &st) != 0) {
            return -1;
        }
    } else if (s_fd >= 0) {
        if (fstat(s_fd, &st) != 0) {
            return -1;
        }
    } else {
        return -1;
    }
#endif
    if (st.st_size < 0) {
        return -1;
    }
    *out_size = (uint64_t)st.st_size;
    return 0;
}

int file_xfer_seek(uint64_t offset) {
    if (s_fd < 0) {
        return -1;
    }
#if defined(_WIN32)
    __int64 pos = _lseeki64(s_fd, (__int64)offset, SEEK_SET);
    return (pos == -1LL) ? -1 : 0;
#else
    off_t pos = lseek(s_fd, (off_t)offset, SEEK_SET);
    return (pos == (off_t)-1) ? -1 : 0;
#endif
}

int file_xfer_delete(const char *path) {
    if (!path || path[0] == '\0') {
        return -1;
    }
#if defined(_WIN32)
    return (_unlink(path) == 0) ? 0 : -1;
#else
    return (unlink(path) == 0) ? 0 : -1;
#endif
}

int file_xfer_crc32(const char *path, uint32_t *out_crc) {
    if (!path || path[0] == '\0' || !out_crc) {
        return -1;
    }
#if defined(_WIN32)
    int fd = _open(path, _O_RDONLY | _O_BINARY | _O_NOINHERIT, 0);
#else
    int flags = O_RDONLY;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    int fd = open(path, flags);
#endif
    if (fd < 0) {
        return -1;
    }

    uint32_t crc = 0xFFFFFFFFu;
    uint8_t  buf[512];
    for (;;) {
#if defined(_WIN32)
        int n = _read(fd, buf, (unsigned int)sizeof(buf));
        if (n > 0) {
            for (int i = 0; i < n; i++) {
                crc ^= (uint32_t)buf[i];
                for (int b = 0; b < 8; b++) {
                    uint32_t mask = (crc & 1u) ? 0xFFFFFFFFu : 0u;
                    crc = (crc >> 1) ^ (0xEDB88320u & mask);
                }
            }
            continue;
        }
        if (n == 0) {
            break;
        }
        _close(fd);
        return -1;
#else
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) {
            for (ssize_t i = 0; i < n; i++) {
                crc ^= (uint32_t)buf[i];
                for (int b = 0; b < 8; b++) {
                    uint32_t mask = (crc & 1u) ? 0xFFFFFFFFu : 0u;
                    crc = (crc >> 1) ^ (0xEDB88320u & mask);
                }
            }
            continue;
        }
        if (n == 0) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        close(fd);
        return -1;
#endif
    }
#if defined(_WIN32)
    _close(fd);
#else
    close(fd);
#endif
    *out_crc = ~crc;
    return 0;
}

/* ---------- usbscpi block & data callbacks ---------- */

int file_xfer_on_block_begin(void *user, size_t total_len) {
    (void)user;
    (void)total_len;
    if (s_fd < 0 || (s_mode != FILE_XFER_WRITE && s_mode != FILE_XFER_APPEND)) {
        return -1;
    }
    return 0;
}

int file_xfer_on_block_data(void *user, const uint8_t *data, size_t len) {
    (void)user;
    if (s_fd < 0 || (s_mode != FILE_XFER_WRITE && s_mode != FILE_XFER_APPEND)) {
        return -1;
    }
    size_t off = 0;
    while (off < len) {
#if defined(_WIN32)
        size_t rem = len - off;
        unsigned int chunk = (rem > (size_t)INT_MAX) ? (unsigned int)INT_MAX : (unsigned int)rem;
        int w = _write(s_fd, data + off, chunk);
        if (w > 0) {
            off += (size_t)w;
            continue;
        }
        return -1;
#else
        ssize_t w = write(s_fd, data + off, len - off);
        if (w > 0) {
            off += (size_t)w;
            continue;
        }
        if (w < 0 && errno == EINTR) {
            continue;
        }
        return -1;
#endif
    }
    return 0;
}

int file_xfer_on_block_end(void *user, size_t total_len) {
    (void)user;
    (void)total_len;
    if (s_fd < 0 || (s_mode != FILE_XFER_WRITE && s_mode != FILE_XFER_APPEND)) {
        return -1;
    }
    return 0;
}

size_t file_xfer_data_avail(void *user) {
    (void)user;
    if (s_fd < 0 || s_mode != FILE_XFER_READ) {
        return 0;
    }
#if defined(_WIN32)
    struct _stat64 st;
    if (_fstat64(s_fd, &st) != 0 || st.st_size < 0) {
        return 0;
    }
    __int64 cur = _lseeki64(s_fd, 0, SEEK_CUR);
    if (cur < 0 || cur >= st.st_size) {
        return 0;
    }
#else
    struct stat st;
    if (fstat(s_fd, &st) != 0 || st.st_size < 0) {
        return 0;
    }
    off_t cur = lseek(s_fd, 0, SEEK_CUR);
    if (cur == (off_t)-1 || cur >= st.st_size) {
        return 0;
    }
#endif
    uint64_t rem = (uint64_t)(st.st_size - cur);
    if (rem > (uint64_t)SIZE_MAX) {
        return SIZE_MAX;
    }
    return (size_t)rem;
}

size_t file_xfer_data_read(void *user, uint8_t *buf, size_t len) {
    (void)user;
    if (s_fd < 0 || s_mode != FILE_XFER_READ || !buf || len == 0) {
        return 0;
    }
    size_t total = 0;
    while (total < len) {
#if defined(_WIN32)
        size_t rem = len - total;
        unsigned int chunk = (rem > (size_t)INT_MAX) ? (unsigned int)INT_MAX : (unsigned int)rem;
        int n = _read(s_fd, buf + total, chunk);
        if (n > 0) {
            total += (size_t)n;
            continue;
        }
        break;
#else
        ssize_t n = read(s_fd, buf + total, len - total);
        if (n > 0) {
            total += (size_t)n;
            continue;
        }
        if (n == 0) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        break;
#endif
    }
    return total;
}

size_t file_xfer_data_free(void *user) {
    (void)user;
    if (s_fd < 0 || (s_mode != FILE_XFER_WRITE && s_mode != FILE_XFER_APPEND)) {
        return 0;
    }
    return FILE_XFER_MAX_BLOCK_LEN;
}

/* ---------- SCPI command handlers & descriptors ---------- */

const usbscpi_param_desc_t file_xfer_open_params[2] = {
    USBSCPI_PARAM("path", "string", true),
    USBSCPI_PARAM("mode", "string", true),
};
const usbscpi_param_desc_t file_xfer_path_params[1] = {
    USBSCPI_PARAM("path", "string", true),
};
const usbscpi_param_desc_t file_xfer_opt_path_params[1] = {
    USBSCPI_PARAM("path", "string", false),
};
const usbscpi_param_desc_t file_xfer_seek_params[1] = {
    USBSCPI_PARAM("offset", "u64", true),
};
const usbscpi_param_desc_t file_xfer_read_params[1] = {
    USBSCPI_PARAM("length", "u32", true),
};

static int token_ieq(const char *s, size_t len, const char *lit) {
    size_t n = strlen(lit);
    if (len != n) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        if (toupper((unsigned char)s[i]) != toupper((unsigned char)lit[i])) {
            return 0;
        }
    }
    return 1;
}

static size_t unescape_scpi_string(const char *raw, size_t rlen, char *dst, size_t cap) {
    size_t out_i = 0;
    for (size_t i = 0; i < rlen && out_i + 1 < cap; i++) {
        dst[out_i++] = raw[i];
        if ((raw[i] == '"' || raw[i] == '\'') && i + 1 < rlen && raw[i + 1] == raw[i]) {
            i++;
        }
    }
    dst[out_i] = '\0';
    return out_i;
}

static int extract_path_param(scpi_t *scpi, char *dst, size_t cap) {
    const char *raw = NULL;
    size_t rlen = 0;
    if (!SCPI_ParamCharacters(scpi, &raw, &rlen, TRUE)) {
        return -1;
    }
    if (rlen == 0 || rlen >= cap) {
        SCPI_ErrorPush(scpi, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return -1;
    }
    return (unescape_scpi_string(raw, rlen, dst, cap) > 0) ? 0 : -1;
}

scpi_result_t file_xfer_cmd_open(scpi_t *scpi) {
    char path[224];
    if (extract_path_param(scpi, path, sizeof(path)) != 0) {
        return SCPI_RES_ERR;
    }
    const char *mword = NULL;
    size_t mlen = 0;
    if (!SCPI_ParamCharacters(scpi, &mword, &mlen, TRUE)) {
        return SCPI_RES_ERR;
    }
    file_xfer_mode_t mode;
    if (token_ieq(mword, mlen, "READ") || token_ieq(mword, mlen, "R")) {
        mode = FILE_XFER_READ;
    } else if (token_ieq(mword, mlen, "WRITE") || token_ieq(mword, mlen, "W")) {
        mode = FILE_XFER_WRITE;
    } else if (token_ieq(mword, mlen, "APPEND") || token_ieq(mword, mlen, "A")) {
        mode = FILE_XFER_APPEND;
    } else {
        SCPI_ErrorPush(scpi, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return SCPI_RES_ERR;
    }
    if (file_xfer_open(path, mode) != 0) {
        SCPI_ErrorPush(scpi, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

scpi_result_t file_xfer_cmd_close(scpi_t *scpi) {
    if (file_xfer_close() != 0) {
        SCPI_ErrorPush(scpi, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

scpi_result_t file_xfer_cmd_state(scpi_t *scpi) {
    const char *word = "IDLE";
    switch (file_xfer_mode()) {
    case FILE_XFER_READ:   word = "READ";   break;
    case FILE_XFER_WRITE:  word = "WRITE";  break;
    case FILE_XFER_APPEND: word = "APPEND"; break;
    case FILE_XFER_IDLE:
    default:               word = "IDLE";   break;
    }
    SCPI_ResultMnemonic(scpi, word);
    return SCPI_RES_OK;
}

scpi_result_t file_xfer_cmd_size(scpi_t *scpi) {
    const char *raw = NULL;
    size_t rlen = 0;
    char path[224];
    const char *opt_path = NULL;
    if (SCPI_ParamCharacters(scpi, &raw, &rlen, FALSE) && rlen > 0) {
        if (rlen >= sizeof(path)) {
            SCPI_ErrorPush(scpi, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
            return SCPI_RES_ERR;
        }
        if (unescape_scpi_string(raw, rlen, path, sizeof(path)) > 0) {
            opt_path = path;
        }
    }
    uint64_t sz = 0;
    if (file_xfer_size(opt_path, &sz) != 0) {
        SCPI_ErrorPush(scpi, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    SCPI_ResultUInt64(scpi, sz);
    return SCPI_RES_OK;
}

scpi_result_t file_xfer_cmd_seek(scpi_t *scpi) {
    uint64_t offset = 0;
    if (!SCPI_ParamUInt64(scpi, &offset, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (file_xfer_seek(offset) != 0) {
        SCPI_ErrorPush(scpi, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

scpi_result_t file_xfer_cmd_read(scpi_t *scpi) {
    uint32_t want = 0;
    if (!SCPI_ParamUInt32(scpi, &want, TRUE)) {
        return SCPI_RES_ERR;
    }
    if (file_xfer_mode() != FILE_XFER_READ) {
        SCPI_ErrorPush(scpi, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    size_t to_read = (want < sizeof(s_read_buf)) ? (size_t)want : sizeof(s_read_buf);
    size_t actual  = file_xfer_data_read(NULL, s_read_buf, to_read);
    SCPI_ResultArbitraryBlock(scpi, s_read_buf, actual);
    return SCPI_RES_OK;
}

scpi_result_t file_xfer_cmd_delete(scpi_t *scpi) {
    char path[224];
    if (extract_path_param(scpi, path, sizeof(path)) != 0) {
        return SCPI_RES_ERR;
    }
    if (file_xfer_delete(path) != 0) {
        SCPI_ErrorPush(scpi, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

scpi_result_t file_xfer_cmd_crc32(scpi_t *scpi) {
    char path[224];
    if (extract_path_param(scpi, path, sizeof(path)) != 0) {
        return SCPI_RES_ERR;
    }
    uint32_t crc = 0;
    if (file_xfer_crc32(path, &crc) != 0) {
        SCPI_ErrorPush(scpi, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    SCPI_ResultUInt32(scpi, crc);
    return SCPI_RES_OK;
}
