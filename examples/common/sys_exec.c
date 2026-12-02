/*
 * Cross-platform shell command execution helper shared by examples/daemon and
 * examples/linux-pi5.
 *
 * POSIX (Linux, macOS): fork() + pipe() + poll() + process-group kill (-pid).
 * Windows (MinGW, MSVC): CreateProcessA("cmd.exe /C ...") + anonymous pipe +
 * PeekNamedPipe() + Job Object termination.
 *
 * Uses static buffers only (no heap allocation). Supports both synchronous
 * bounded-timeout execution (SYSTem:EXEC?) and asynchronous job polling
 * (SYSTem:EXEC:STARt).
 */

#if defined(_WIN32)
#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0600
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
/* COM's legacy `#define interface struct` breaks libscpi's `interface` fields. */
#undef interface
#include <stdio.h>
#else
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#endif

#include "sys_exec.h"

#include <string.h>

static sys_exec_state_t s_state = SYS_EXEC_IDLE;
static int32_t          s_exit_code;
static int              s_err_latched;
static uint8_t          s_out_buf[SYS_EXEC_BUF_CAP];
static size_t           s_out_len;

#if defined(_WIN32)

static HANDLE s_proc = NULL;
static HANDLE s_job  = NULL;
static HANDLE s_pipe = NULL;

static uint64_t now_ms(void) {
    return (uint64_t)GetTickCount64();
}

static void drain_pipe(void) {
    if (!s_pipe) {
        return;
    }
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(s_pipe, NULL, 0, NULL, &avail, NULL)) {
            CloseHandle(s_pipe);
            s_pipe = NULL;
            break;
        }
        if (avail == 0) {
            break;
        }

        uint8_t discard[256];
        uint8_t *dst;
        DWORD    cap;

        if (s_out_len < sizeof(s_out_buf)) {
            dst = s_out_buf + s_out_len;
            cap = (DWORD)(sizeof(s_out_buf) - s_out_len);
        } else {
            /* Buffer full: keep draining the pipe so the child never blocks. */
            dst = discard;
            cap = (DWORD)sizeof(discard);
        }
        if (avail < cap) {
            cap = avail;
        }

        DWORD got = 0;
        if (!ReadFile(s_pipe, dst, cap, &got, NULL) || got == 0) {
            CloseHandle(s_pipe);
            s_pipe = NULL;
            break;
        }
        if (dst != discard) {
            s_out_len += (size_t)got;
        }
    }
}

static void close_pipe_if_open(void) {
    if (s_pipe) {
        drain_pipe();
        if (s_pipe) {
            CloseHandle(s_pipe);
            s_pipe = NULL;
        }
    }
}

static void kill_child_tree(UINT exit_code) {
    if (s_job) {
        (void)TerminateJobObject(s_job, exit_code);
    } else if (s_proc) {
        (void)TerminateProcess(s_proc, exit_code);
    }
    if (s_proc) {
        (void)WaitForSingleObject(s_proc, 1000);
        CloseHandle(s_proc);
        s_proc = NULL;
    }
    if (s_job) {
        CloseHandle(s_job);
        s_job = NULL;
    }
}

sys_exec_state_t sys_exec_poll(void) {
    drain_pipe();

    if (s_proc) {
        DWORD wr = WaitForSingleObject(s_proc, 0);
        if (wr == WAIT_OBJECT_0) {
            DWORD code = 0;
            (void)GetExitCodeProcess(s_proc, &code);
            close_pipe_if_open();
            CloseHandle(s_proc);
            s_proc = NULL;
            if (s_job) {
                CloseHandle(s_job);
                s_job = NULL;
            }
            s_exit_code = (int32_t)code;
            if (s_exit_code == 0) {
                s_state = SYS_EXEC_DONE;
            } else {
                s_state       = SYS_EXEC_FAILED;
                s_err_latched = 1;
            }
        }
    }
    return s_state;
}

void sys_exec_stop(void) {
    kill_child_tree(15u);
    close_pipe_if_open();
    if (s_state == SYS_EXEC_RUNNING) {
        s_exit_code = -15;
        s_state     = SYS_EXEC_DONE;
    }
}

int sys_exec_start(const char *cmd) {
    if (!cmd || cmd[0] == '\0') {
        return -1;
    }

    sys_exec_clear();

    char cmdline[512];
    int n = snprintf(cmdline, sizeof(cmdline), "cmd.exe /C %s", cmd);
    if (n <= 0 || (size_t)n >= sizeof(cmdline)) {
        return -1;
    }

    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength        = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE h_read  = NULL;
    HANDLE h_write = NULL;
    if (!CreatePipe(&h_read, &h_write, &sa, 0)) {
        return -1;
    }
    if (!SetHandleInformation(h_read, HANDLE_FLAG_INHERIT, 0)) {
        CloseHandle(h_read);
        CloseHandle(h_write);
        return -1;
    }

    HANDLE h_nul = CreateFileA("NUL", GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE,
                               &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);

    STARTUPINFOA si;
    memset(&si, 0, sizeof(si));
    si.cb         = sizeof(si);
    si.dwFlags    = STARTF_USESTDHANDLES;
    si.hStdInput  = (h_nul != INVALID_HANDLE_VALUE) ? h_nul : NULL;
    si.hStdOutput = h_write;
    si.hStdError  = h_write;

    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));

    BOOL ok = CreateProcessA(NULL, cmdline, NULL, NULL, TRUE,
                             CREATE_NO_WINDOW | CREATE_SUSPENDED,
                             NULL, NULL, &si, &pi);

    CloseHandle(h_write);
    if (h_nul != INVALID_HANDLE_VALUE) {
        CloseHandle(h_nul);
    }

    if (!ok) {
        CloseHandle(h_read);
        return -1;
    }

    /* Best-effort job object so stop/timeout kills cmd.exe's child tree too. */
    HANDLE h_job = CreateJobObjectA(NULL, NULL);
    if (h_job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli;
        memset(&jeli, 0, sizeof(jeli));
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        (void)SetInformationJobObject(h_job, JobObjectExtendedLimitInformation,
                                      &jeli, sizeof(jeli));
        if (!AssignProcessToJobObject(h_job, pi.hProcess)) {
            CloseHandle(h_job);
            h_job = NULL;
        }
    }

    (void)ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    s_proc        = pi.hProcess;
    s_job         = h_job;
    s_pipe        = h_read;
    s_state       = SYS_EXEC_RUNNING;
    s_exit_code   = 0;
    s_out_len     = 0;
    s_err_latched = 0;
    return 0;
}

int sys_exec_run_sync(const char *cmd, uint32_t timeout_ms) {
    if (sys_exec_start(cmd) != 0) {
        return -1;
    }
    if (timeout_ms == 0) {
        timeout_ms = SYS_EXEC_DEFAULT_TIMEOUT_MS;
    }

    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    while (sys_exec_poll() == SYS_EXEC_RUNNING) {
        uint64_t now = now_ms();
        if (now >= deadline) {
            kill_child_tree(124u);
            close_pipe_if_open();
            s_exit_code = -124;
            s_state     = SYS_EXEC_FAILED;
            break;
        }

        uint64_t rem = deadline - now;
        DWORD wait_ms = (rem > 15ULL) ? 15u : (DWORD)rem;
        if (s_proc) {
            (void)WaitForSingleObject(s_proc, wait_ms);
        } else {
            Sleep(wait_ms);
        }
    }

    /* Synchronous query returns output directly; clear the async error latch. */
    s_err_latched = 0;
    return 0;
}

#else /* POSIX (Linux, macOS) */

static pid_t s_pid     = -1;
static int   s_pipe_fd = -1;

static uint64_t now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void sleep_ms(uint32_t ms) {
    struct timespec ts;
    ts.tv_sec  = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000UL);
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
    }
}

static void drain_pipe(void) {
    if (s_pipe_fd < 0) {
        return;
    }
    for (;;) {
        uint8_t discard[256];
        uint8_t *dst;
        size_t   cap;

        if (s_out_len < sizeof(s_out_buf)) {
            dst = s_out_buf + s_out_len;
            cap = sizeof(s_out_buf) - s_out_len;
        } else {
            /* Buffer full: keep draining the pipe so the child never blocks. */
            dst = discard;
            cap = sizeof(discard);
        }

        ssize_t n = read(s_pipe_fd, dst, cap);
        if (n > 0) {
            if (dst != discard) {
                s_out_len += (size_t)n;
            }
            continue;
        }
        if (n == 0) {
            close(s_pipe_fd);
            s_pipe_fd = -1;
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        /* EAGAIN / EWOULDBLOCK or error */
        break;
    }
}

static void close_pipe_if_open(void) {
    if (s_pipe_fd >= 0) {
        drain_pipe();
        if (s_pipe_fd >= 0) {
            close(s_pipe_fd);
            s_pipe_fd = -1;
        }
    }
}

sys_exec_state_t sys_exec_poll(void) {
    drain_pipe();

    if (s_pid > 0) {
        int status = 0;
        pid_t rc = waitpid(s_pid, &status, WNOHANG);
        if (rc == s_pid) {
            close_pipe_if_open();
            s_pid = -1;
            if (WIFEXITED(status)) {
                s_exit_code = (int32_t)WEXITSTATUS(status);
                if (s_exit_code == 0) {
                    s_state = SYS_EXEC_DONE;
                } else {
                    s_state       = SYS_EXEC_FAILED;
                    s_err_latched = 1;
                }
            } else if (WIFSIGNALED(status)) {
                s_exit_code   = -(int32_t)WTERMSIG(status);
                s_state       = SYS_EXEC_FAILED;
                s_err_latched = 1;
            } else {
                s_exit_code   = -1;
                s_state       = SYS_EXEC_FAILED;
                s_err_latched = 1;
            }
        } else if (rc < 0 && errno == ECHILD) {
            close_pipe_if_open();
            s_pid   = -1;
            s_state = SYS_EXEC_DONE;
        }
    }
    return s_state;
}

void sys_exec_stop(void) {
    if (s_pid > 0) {
        (void)kill(-s_pid, SIGTERM);
        for (int i = 0; i < 10; i++) {
            int status = 0;
            pid_t rc = waitpid(s_pid, &status, WNOHANG);
            if (rc == s_pid || (rc < 0 && errno == ECHILD)) {
                s_pid = -1;
                break;
            }
            sleep_ms(10);
        }
        if (s_pid > 0) {
            (void)kill(-s_pid, SIGKILL);
            int status = 0;
            (void)waitpid(s_pid, &status, 0);
            s_pid = -1;
        }
    }
    close_pipe_if_open();
    if (s_state == SYS_EXEC_RUNNING) {
        s_exit_code = -(int32_t)SIGTERM;
        s_state     = SYS_EXEC_DONE;
    }
}

int sys_exec_start(const char *cmd) {
    if (!cmd || cmd[0] == '\0') {
        return -1;
    }

    sys_exec_clear();

    int pipefd[2];
    if (pipe(pipefd) != 0) {
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }

    if (pid == 0) {
        /* Child: own process group so timeout/stop kills the whole subshell tree. */
        (void)setpgid(0, 0);
        close(pipefd[0]);

        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }
        (void)dup2(pipefd[1], STDOUT_FILENO);
        (void)dup2(pipefd[1], STDERR_FILENO);
        if (pipefd[1] > STDERR_FILENO) {
            close(pipefd[1]);
        }

#if defined(__ANDROID__)
        execl("/system/bin/sh", "sh", "-c", cmd, (char *)NULL);
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
#else
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        execl("/system/bin/sh", "sh", "-c", cmd, (char *)NULL);
#endif
        _exit(127);
    }

    /* Parent */
    (void)setpgid(pid, pid);
    close(pipefd[1]);

    int fl = fcntl(pipefd[0], F_GETFL, 0);
    if (fl >= 0) {
        (void)fcntl(pipefd[0], F_SETFL, fl | O_NONBLOCK);
    }
    int fdfl = fcntl(pipefd[0], F_GETFD, 0);
    if (fdfl >= 0) {
        (void)fcntl(pipefd[0], F_SETFD, fdfl | FD_CLOEXEC);
    }

    s_pid         = pid;
    s_pipe_fd     = pipefd[0];
    s_state       = SYS_EXEC_RUNNING;
    s_exit_code   = 0;
    s_out_len     = 0;
    s_err_latched = 0;
    return 0;
}

int sys_exec_run_sync(const char *cmd, uint32_t timeout_ms) {
    if (sys_exec_start(cmd) != 0) {
        return -1;
    }
    if (timeout_ms == 0) {
        timeout_ms = SYS_EXEC_DEFAULT_TIMEOUT_MS;
    }

    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    while (sys_exec_poll() == SYS_EXEC_RUNNING) {
        uint64_t now = now_ms();
        if (now >= deadline) {
            /* Timed out: kill process group and mark -124. */
            if (s_pid > 0) {
                (void)kill(-s_pid, SIGKILL);
                int status = 0;
                (void)waitpid(s_pid, &status, 0);
                s_pid = -1;
            }
            close_pipe_if_open();
            s_exit_code = -124;
            s_state     = SYS_EXEC_FAILED;
            break;
        }

        uint64_t rem = deadline - now;
        int wait_ms  = (rem > 25ULL) ? 25 : (int)rem;
        if (s_pipe_fd >= 0) {
            struct pollfd pfd;
            pfd.fd      = s_pipe_fd;
            pfd.events  = POLLIN | POLLHUP;
            pfd.revents = 0;
            (void)poll(&pfd, 1, wait_ms);
        } else {
            sleep_ms((uint32_t)wait_ms);
        }
    }

    /* Synchronous query returns output directly; clear the async error latch. */
    s_err_latched = 0;
    return 0;
}

#endif /* _WIN32 */

/* ---------- platform-independent state accessors & SCPI handlers ---------- */

void sys_exec_clear(void) {
    sys_exec_stop();
    s_out_len     = 0;
    s_exit_code   = 0;
    s_err_latched = 0;
    s_state       = SYS_EXEC_IDLE;
}

void sys_exec_cleanup(void) {
    sys_exec_clear();
}

int32_t sys_exec_exit_code(void) {
    (void)sys_exec_poll();
    return s_exit_code;
}

const uint8_t *sys_exec_output(size_t *out_len) {
    (void)sys_exec_poll();
    if (out_len) {
        *out_len = s_out_len;
    }
    return s_out_buf;
}

int sys_exec_take_error_latch(void) {
    int latched   = s_err_latched;
    s_err_latched = 0;
    return latched;
}

const usbscpi_param_desc_t sys_exec_params[1] = {
    USBSCPI_PARAM("command", "string", true),
};

static int extract_string_param(scpi_t *scpi, char *dst, size_t cap) {
    const char *raw = NULL;
    size_t rlen = 0;
    if (!SCPI_ParamCharacters(scpi, &raw, &rlen, TRUE)) {
        return -1;
    }
    if (rlen == 0 || rlen >= cap) {
        SCPI_ErrorPush(scpi, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
        return -1;
    }
    /* Copy and unescape doubled quotes ("" -> " or '' -> ') inside SCPI strings. */
    size_t out_i = 0;
    for (size_t i = 0; i < rlen && out_i + 1 < cap; i++) {
        dst[out_i++] = raw[i];
        if ((raw[i] == '"' || raw[i] == '\'') && i + 1 < rlen && raw[i + 1] == raw[i]) {
            i++;
        }
    }
    dst[out_i] = '\0';
    return (out_i > 0) ? 0 : -1;
}

scpi_result_t sys_exec_cmd_sync(scpi_t *scpi) {
    char cmd[224];
    if (extract_string_param(scpi, cmd, sizeof(cmd)) != 0) {
        return SCPI_RES_ERR;
    }
    if (sys_exec_run_sync(cmd, SYS_EXEC_DEFAULT_TIMEOUT_MS) != 0) {
        SCPI_ErrorPush(scpi, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    size_t out_len = 0;
    const uint8_t *out = sys_exec_output(&out_len);
    SCPI_ResultArbitraryBlock(scpi, out, out_len);
    return SCPI_RES_OK;
}

scpi_result_t sys_exec_cmd_start(scpi_t *scpi) {
    char cmd[224];
    if (extract_string_param(scpi, cmd, sizeof(cmd)) != 0) {
        return SCPI_RES_ERR;
    }
    if (sys_exec_start(cmd) != 0) {
        SCPI_ErrorPush(scpi, SCPI_ERROR_EXECUTION_ERROR);
        return SCPI_RES_ERR;
    }
    return SCPI_RES_OK;
}

scpi_result_t sys_exec_cmd_stop(scpi_t *scpi) {
    (void)scpi;
    sys_exec_stop();
    return SCPI_RES_OK;
}

scpi_result_t sys_exec_cmd_state(scpi_t *scpi) {
    sys_exec_state_t st = sys_exec_poll();
    if (st == SYS_EXEC_FAILED && sys_exec_take_error_latch()) {
        usbscpi_queue_error(scpi, SCPI_ERROR_EXECUTION_ERROR);
    }
    const char *word = "IDLE";
    switch (st) {
    case SYS_EXEC_RUNNING: word = "RUNNING"; break;
    case SYS_EXEC_DONE:    word = "DONE";    break;
    case SYS_EXEC_FAILED:  word = "FAILED";  break;
    case SYS_EXEC_IDLE:
    default:               word = "IDLE";    break;
    }
    SCPI_ResultMnemonic(scpi, word);
    return SCPI_RES_OK;
}

scpi_result_t sys_exec_cmd_code(scpi_t *scpi) {
    SCPI_ResultInt32(scpi, sys_exec_exit_code());
    return SCPI_RES_OK;
}

scpi_result_t sys_exec_cmd_output(scpi_t *scpi) {
    size_t out_len = 0;
    const uint8_t *out = sys_exec_output(&out_len);
    SCPI_ResultArbitraryBlock(scpi, out, out_len);
    return SCPI_RES_OK;
}

scpi_result_t sys_exec_cmd_clear(scpi_t *scpi) {
    (void)scpi;
    sys_exec_clear();
    return SCPI_RES_OK;
}
