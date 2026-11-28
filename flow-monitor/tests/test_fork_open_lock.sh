#!/usr/bin/env bash
set -euo pipefail

# A child of fork() must be able to open a traced file that other threads of the
# parent were opening at the moment of the fork. The child used to inherit the
# file's position lock (MonitorFile::_fpMutex) held by a thread it does not
# have, and waited for it forever in its own open().
#
# The lock is held for a very short time, so one fork seldom meets it: with one
# opener, 1 child in 3000 hung. Four openers work on the same file here, and a
# descriptor stays open so that the file's record and its lock survive between
# their opens. With 5000 forks in each of the two output modes this test failed
# in 11 of 12 runs of a library without the fix (Linux arm64, 6 CPUs); it now
# makes up to 10000 in each, for as long as FORK_BUDGET_MS allows, so that a
# slow machine makes fewer forks and does not run into the outer timeout.

if [[ $# -ne 1 ]]; then
    echo "usage: $0 /absolute/path/to/libmonitor.so" >&2
    exit 2
fi

monitor_lib=$(realpath "$1")
if [[ ! -f "$monitor_lib" ]]; then
    echo "monitor library does not exist: $monitor_lib" >&2
    exit 2
fi

test_root=$(mktemp -d "${TMPDIR:-/tmp}/datalife-fork-open-lock.XXXXXX")
trap 'rm -rf "$test_root"' EXIT

cat >"$test_root/fork_open_lock.c" <<'EOF'
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define THREADS 4
#define FORKS 10000
#define FORK_BUDGET_MS 12000
#define MIN_FORKS 200
#define CHILD_TIMEOUT_MS 5000

static const char path[] = "data-shared";
static atomic_int workers_ready, forks_done;
static const struct timespec poll_delay = {0, 500000}; /* 0.5 ms */

static int open_close(void) {
    int fd = open(path, O_RDONLY);
    return fd < 0 ? -1 : close(fd);
}

static void *opener(void *arg) {
    int *completed = arg;
    int result = open_close();
    atomic_fetch_add(&workers_ready, 1);
    while (result == 0 && !atomic_load(&forks_done)) {
        result = open_close();
    }
    /* Start a fresh open after the final fork, even if the last loop iteration
       was already in progress when the main thread set forks_done. */
    if (result == 0 && open_close() == 0) {
        *completed = 1;
    } else {
        perror("parent worker open/close");
    }
    return NULL;
}

/* The program runs the same without the library, so make sure it is there. */
static int library_is_loaded(const char *library) {
    FILE *maps = fopen("/proc/self/maps", "r");
    if (!maps) {
        return 0;
    }
    char line[8192];
    int found = 0;
    while (fgets(line, sizeof line, maps)) {
        if (strstr(line, library)) {
            found = 1;
        }
    }
    fclose(maps);
    return found;
}

static int64_t monotonic_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int check_child(pid_t pid, int number) {
    int64_t deadline = monotonic_ms() + CHILD_TIMEOUT_MS;
    int status;
    for (;;) {
        pid_t ret = waitpid(pid, &status, WNOHANG);
        if (ret == pid) {
            if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
                return 0;
            }
            fprintf(stderr, "fork %d: child failed (wait status %#x)\n", number, status);
            return 1;
        }
        if (ret < 0 && errno != EINTR) {
            perror("waitpid");
            return 1;
        }
        if (monotonic_ms() >= deadline) {
            break;
        }
        nanosleep(&poll_delay, NULL);
    }

    fprintf(stderr, "fork %d: child hung for %d ms\n", number, CHILD_TIMEOUT_MS);
    if (kill(pid, SIGKILL) < 0) {
        perror("kill");
    }
    pid_t ret;
    do {
        ret = waitpid(pid, &status, 0);
    } while (ret < 0 && errno == EINTR);
    if (ret != pid) {
        perror("reaping hung child");
    }
    return 1;
}

int main(int argc, char **argv) {
    if (argc != 3 || chdir(argv[1]) != 0) {
        perror("work directory");
        return 1;
    }
    if (!library_is_loaded(argv[2])) {
        fprintf(stderr, "the library is not loaded: %s\n", argv[2]);
        return 1;
    }
    int keep = open(path, O_RDONLY | O_CREAT, 0600);
    if (keep < 0) {
        perror(path);
        return 1;
    }

    pthread_t threads[THREADS];
    int completed[THREADS] = {0};
    for (int t = 0; t < THREADS; t++) {
        if (pthread_create(&threads[t], NULL, opener, &completed[t]) != 0) {
            fprintf(stderr, "could not start worker %d\n", t);
            _exit(1);
        }
    }
    while (atomic_load(&workers_ready) != THREADS) {
        nanosleep(&poll_delay, NULL);
    }

    int failed = 0;
    int forks = 0;
    int64_t stop_at = monotonic_ms() + FORK_BUDGET_MS;
    for (int i = 1; i <= FORKS && monotonic_ms() < stop_at; i++) {
        /* Keep the fork number in the captured log even if fork() itself hangs. */
        fprintf(stderr, "starting fork %d\n", i);
        pid_t pid = fork();
        if (pid == 0) {
            _exit(open_close() == 0 ? 0 : 1);
        }
        if (pid < 0) {
            perror("fork");
            failed = 1;
            break;
        }
        if (check_child(pid, i) != 0) {
            failed = 1;
            break;
        }
        forks = i;
    }
    /* Too few forks would say nothing about the lock. */
    if (!failed && forks < MIN_FORKS) {
        fprintf(stderr, "only %d forks in %d ms, at least %d are needed\n", forks, FORK_BUDGET_MS, MIN_FORKS);
        failed = 1;
    }

    fprintf(stderr, "checking parent workers after forks\n");
    atomic_store(&forks_done, 1);
    for (int t = 0; t < THREADS; t++) {
        if (pthread_join(threads[t], NULL) != 0 || !completed[t]) {
            fprintf(stderr, "worker %d did not complete its opens\n", t);
            failed = 1;
        }
    }
    if (close(keep) != 0) {
        perror("close shared descriptor");
        failed = 1;
    }
    return failed;
}
EOF

cc -Wall -Wextra -Werror -pthread "$test_root/fork_open_lock.c" -o "$test_root/fork_open_lock"

run_case() {
    local mode=$1
    mkdir -p "$test_root/traces-$mode" "$test_root/work-$mode"
    local status=0
    timeout -k 1 60 env \
        LD_PRELOAD="$monitor_lib" \
        DATALIFE_OUTPUT_PATH="$test_root/traces-$mode" \
        DATALIFE_FILE_PATTERNS='data-*' \
        DATALIFE_JSON_OUTPUT="$mode" \
        "$test_root/fork_open_lock" "$test_root/work-$mode" "$monitor_lib" \
        >"$test_root/output-$mode" 2>&1 || status=$?
    if [[ $status -ne 0 ]]; then
        echo "fork with concurrent opens failed with status $status (DATALIFE_JSON_OUTPUT=$mode):" >&2
        grep -v '^\[MONITOR\]' "$test_root/output-$mode" | tail -n 20 >&2
        exit 1
    fi
}

run_case 0
run_case 1
echo "children and parent workers can open the same traced file across forks"
