/* Bounded A51 boot & GPU diagnostics. Persistence uses the existing var_store
 * claim and archive; success is reported, never assumed. No direct reserved-RAM writes.
 */
#include "mini.h"

#define LOG_DIR        "/private/var/mobile/Library/Logs"
#define DIAG_LOG_PATH  "/private/var/mobile/Library/Logs/hakios-device-diagnostics.log"
#define DMESG_LOG_PATH "/private/var/mobile/Library/Logs/hakios-dmesg.log"
#define GLTEST_LOG_PATH "/private/var/mobile/Library/Logs/hakios-gl-test.log"
#define BB_LOG_PATH    "/private/var/mobile/Library/Logs/hakios-backboardd.log"
#define SB_LOG_PATH    "/private/var/mobile/Library/Logs/hakios-springboard.log"

static char dmesg_buf[131072];

static void
snapshot_str(int fd, const char *name)
{
    char buf[4608];
    size_t len = sizeof(buf);
    dprintf(fd, "%s\n", name);
    if (sysctlbyname(name, buf, &len, NULL, 0) == 0 && len <= sizeof(buf)) {
        if (len && buf[len - 1] == 0) len--;
        write(fd, buf, len);
        if (len == 0 || buf[len - 1] != '\n') write(fd, "\n", 1);
    } else {
        const char *failure = "diagnostic unavailable\n";
        write(fd, failure, strlen(failure));
    }
}

static void
snapshot_uint(int fd, const char *name)
{
    uint32_t val = 0;
    size_t len = sizeof(val);
    if (sysctlbyname(name, &val, &len, NULL, 0) == 0 && len == sizeof(val)) {
        dprintf(fd, "%s=%u (%#x)\n", name, val, val);
    } else {
        dprintf(fd, "%s=unavailable\n", name);
    }
}

static void
capture_dmesg(void)
{
    long got = mini_syscall(336, 4, 0, 0, 0, (long)dmesg_buf, (long)sizeof(dmesg_buf));
    int fd = open(DMESG_LOG_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    if (got > 0) {
        size_t len = (size_t)got;
        if (len > sizeof(dmesg_buf)) len = sizeof(dmesg_buf);
        const char *start = dmesg_buf;
        /* Bound saved dmesg to newest 64 KB so var_store archive stays fast and compact */
        if (len > 65536) {
            start += len - 65536;
            len = 65536;
        }
        write(fd, start, len);
    } else {
        dprintf(fd, "proc_kernmsgbuf failed ret=%ld errno=%d\n", got, errno);
    }
    fsync(fd);
    close(fd);
    chown(DMESG_LOG_PATH, 501, 501);
}

static void
run_gl_test_fill(char **envp)
{
    int out_fd = open(GLTEST_LOG_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out_fd < 0) return;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(out_fd, 1);
        dup2(out_fd, 2);
        close(out_fd);
        char *args[] = { "/redwood/bin/gl_test", "fill", NULL };
        execve(args[0], args, envp);
        _exit(127);
    }
    int status = -1;
    if (pid > 0 && wait4(pid, &status, 0, NULL) == pid) {
        dprintf(out_fd, "gl_test_fill_wait_status=%d\n", status);
    }
    fsync(out_fd);
    close(out_fd);
    chown(GLTEST_LOG_PATH, 501, 501);
}

static void
chown_user_logs(void)
{
    chown(DIAG_LOG_PATH, 501, 501);
    chown(DMESG_LOG_PATH, 501, 501);
    chown(GLTEST_LOG_PATH, 501, 501);
    chown(BB_LOG_PATH, 501, 501);
    chown(SB_LOG_PATH, 501, 501);
}

int
main(int argc, char **argv, char **envp)
{
    (void)argc; (void)argv;
    for (int attempt = 0; attempt < 3; attempt++) {
        usleep(20000000);
        mkdir(LOG_DIR, 0775);
        chown(LOG_DIR, 501, 501);

        capture_dmesg();

        int flags = O_WRONLY | O_CREAT | (attempt == 0 ? O_TRUNC : O_APPEND);
        int fd = open(DIAG_LOG_PATH, flags, 0644);
        if (fd < 0) continue;

        dprintf(fd, "=== A51 GPU Part 3 verification sample %d ===\n", attempt + 1);
        snapshot_str(fd, "kern.bootargs");
        snapshot_str(fd, "kern.hakios_a51gpu");
        snapshot_str(fd, "kern.hakios.fb_present");
        snapshot_uint(fd, "kern.hakios.fb_surface");
        snapshot_uint(fd, "kern.hakios.fb_brightness");
        snapshot_str(fd, "kern.hakios_a51audio");
        snapshot_str(fd, "kern.hakios_a51touch");

        struct stat st;
        const char *app = stat("/private/preboot/apps/Iris.app/Iris", &st) == 0 ?
            "Iris executable present\n" : "Iris executable absent\n";
        write(fd, app, strlen(app));
        fsync(fd);
        close(fd);

        chown_user_logs();
        pid_t pid = fork();
        if (pid == 0) {
            char *args[] = { "/redwood/bin/var_store", "save", NULL };
            execve(args[0], args, envp);
            _exit(127);
        }
        int status = -1;
        if (pid > 0 && wait4(pid, &status, 0, NULL) == pid) {
            printf("A51 diagnostic archive save status=%d (zero means helper success)\n", status);
        }
    }
    return 0;
}
