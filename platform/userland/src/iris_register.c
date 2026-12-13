/* Nondestructive boot registration for all *.app bundles in /private/preboot/apps. */
#include "mini.h"

#define APPS_DIR "/private/preboot/apps"
#define MAX_APPS 64

static const char *
find_uicache(void)
{
    struct stat st;
    if (stat("/var/jb/usr/bin/uicache", &st) == 0) {
        return "/var/jb/usr/bin/uicache";
    }
    if (stat("/redwood/bin/uicache", &st) == 0) {
        return "/redwood/bin/uicache";
    }
    return NULL;
}

static int
register_app(const char *app_path)
{
    for (int attempt = 1; attempt <= 20; attempt++) {
        usleep(3000000);
        const char *uicache = find_uicache();
        if (!uicache) {
            printf("uicache not ready (attempt %d)\n", attempt);
            continue;
        }
        int pfd[2];
        int has_pipe = pipe(pfd) == 0;
        char *args[] = { (char *)uicache, "-p", (char *)app_path, NULL };
        char *env[] = { "PATH=/var/jb/usr/bin:/var/jb/bin:/redwood/bin:/usr/bin:/bin", "HOME=/var/mobile", NULL };
        pid_t pid = fork();
        if (pid == 0) {
            if (has_pipe) {
                close(pfd[0]);
                dup2(pfd[1], 1);
                dup2(pfd[1], 2);
                close(pfd[1]);
            }
            execve(args[0], args, env);
            _exit(127);
        }
        char out[512];
        size_t out_len = 0;
        if (has_pipe) {
            close(pfd[1]);
            ssize_t r;
            while (out_len < sizeof(out) - 1 && (r = read(pfd[0], out + out_len, sizeof(out) - 1 - out_len)) > 0) {
                out_len += (size_t)r;
            }
            close(pfd[0]);
        }
        out[out_len] = '\0';
        int status = 0;
        int reaped = pid > 0 && wait4(pid, &status, 0, NULL) == pid;
        int ok = reaped && WIFEXITED(status) && WEXITSTATUS(status) == 0;
        if (ok && out_len > 0) {
            for (size_t i = 0; i + 5 <= out_len; i++) {
                if (memcmp(out + i, "Error", 5) == 0 || memcmp(out + i, "error", 5) == 0) {
                    ok = 0;
                    break;
                }
            }
            if (ok) {
                for (size_t i = 0; i + 6 <= out_len; i++) {
                    if (memcmp(out + i, "Unable", 6) == 0 || memcmp(out + i, "failed", 6) == 0) {
                        ok = 0;
                        break;
                    }
                }
            }
        }
        printf("uicache (%s) %s attempt %d: reaped=%d status=%d out=%s\n",
               uicache, app_path, attempt, reaped, status, out_len ? out : "(none)");
        if (ok) {
            printf("Registered %s\n", app_path);
            return 0;
        }
    }
    printf("Registration failed for %s after 20 attempts\n", app_path);
    return 1;
}

int main(int argc, char **argv, char **envp)
{
    (void)argc; (void)argv; (void)envp;
    struct stat st;
    const char *log = "/private/var/mobile/Library/Logs/hakios-iris-registration.log";
    static char apps[MAX_APPS][256];
    static char buf[4096];
    int count = 0, failures = 0;

    mkdir("/private/var/mobile/Library/Logs", 0755);
    chown("/private/var/mobile/Library/Logs", 501, 501);
    int logfd = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (logfd >= 0) { dup2(logfd, 1); dup2(logfd, 2); close(logfd); }
    printf("Apps boot registration: preserve existing data\n");

    int dfd = open(APPS_DIR, O_RDONLY | O_DIRECTORY, 0);
    if (dfd < 0) {
        printf("%s unavailable: %s\n", APPS_DIR, strerror(errno));
        return 1;
    }
    off_t pos = 0;
    ssize_t n;
    while (count < MAX_APPS && (n = getdirentries(dfd, buf, sizeof(buf), &pos)) > 0) {
        for (char *p = buf; p < buf + n;) {
            struct dirent *de = (struct dirent *)(void *)p;
            size_t len = de->d_namlen;
            if (de->d_reclen == 0) {
                break;
            }
            p += de->d_reclen;
            if (len < 5 || len >= 200 || memcmp(de->d_name + len - 4, ".app", 4) != 0) {
                continue;
            }
            memcpy(apps[count], APPS_DIR "/", sizeof(APPS_DIR "/") - 1);
            memcpy(apps[count] + sizeof(APPS_DIR "/") - 1, de->d_name, len);
            apps[count][sizeof(APPS_DIR "/") - 1 + len] = '\0';
            count++;
            if (count >= MAX_APPS) {
                break;
            }
        }
    }
    close(dfd);

    if (count == 0) {
        printf("No *.app bundles in %s\n", APPS_DIR);
        return 0;
    }
    for (int i = 0; i < count; i++) {
        if (stat(apps[i], &st) != 0 || register_app(apps[i]) != 0) {
            failures++;
        }
    }
    return failures ? 1 : 0;
}
