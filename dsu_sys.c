#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

// Run shell command via popen, copy stdout+stderr (truncated) into out[0..cap].
// Returns number of bytes written to out, or 0 on error.
uint64_t blood_dsu_exec(const uint8_t *cmd, size_t cmd_len, uint8_t *out, size_t cap) {
    if (cmd == NULL || out == NULL || cap == 0) return 0;
    char *c = (char *)malloc(cmd_len + 1);
    if (c == NULL) return 0;
    memcpy(c, cmd, cmd_len);
    c[cmd_len] = '\0';

    FILE *fp = popen(c, "r");
    free(c);
    if (fp == NULL) return 0;

    size_t total = 0;
    while (total + 1 < cap) {
        size_t want = cap - 1 - total;
        size_t n = fread(out + total, 1, want, fp);
        if (n == 0) break;
        total += n;
    }
    out[total] = '\0';
    (void)pclose(fp);
    return (uint64_t)total;
}

// Fire-and-forget detached background shell command (double-fork + setsid).
// Returns 1 on successful fork, 0 on failure.
uint32_t blood_dsu_spawn_bg(const uint8_t *cmd, size_t cmd_len) {
    if (cmd == NULL || cmd_len == 0) return 0;
    char *c = (char *)malloc(cmd_len + 1);
    if (c == NULL) return 0;
    memcpy(c, cmd, cmd_len);
    c[cmd_len] = '\0';

    pid_t pid = fork();
    if (pid < 0) {
        free(c);
        return 0;
    }
    if (pid == 0) {
        pid_t p2 = fork();
        if (p2 < 0) _exit(127);
        if (p2 == 0) {
            (void)setsid();
            int devnull = open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                dup2(devnull, STDIN_FILENO);
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
                if (devnull > 2) close(devnull);
            }
            execl("/system/bin/sh", "sh", "-c", c, (char *)NULL);
            _exit(127);
        }
        _exit(0);
    }
    int status = 0;
    (void)waitpid(pid, &status, 0);
    free(c);
    return 1;
}

// Read free bytes on /data via statvfs without root.
uint64_t blood_dsu_data_free(void) {
    struct statvfs sv;
    if (statvfs("/data", &sv) != 0) return 0;
    return (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize;
}

// Read total bytes on /data via statvfs without root.
uint64_t blood_dsu_data_total(void) {
    struct statvfs sv;
    if (statvfs("/data", &sv) != 0) return 0;
    return (uint64_t)sv.f_blocks * (uint64_t)sv.f_frsize;
}

// Read a small file into out[0..cap]. Returns bytes read.
uint64_t blood_dsu_read_file(const uint8_t *path, size_t path_len, uint8_t *out, size_t cap) {
    if (path == NULL || out == NULL || cap == 0) return 0;
    char *p = (char *)malloc(path_len + 1);
    if (p == NULL) return 0;
    memcpy(p, path, path_len);
    p[path_len] = '\0';

    FILE *fp = fopen(p, "rb");
    free(p);
    if (fp == NULL) return 0;
    size_t n = fread(out, 1, cap - 1, fp);
    fclose(fp);
    out[n] = '\0';
    return (uint64_t)n;
}
