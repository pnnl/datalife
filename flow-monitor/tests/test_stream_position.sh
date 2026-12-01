#!/usr/bin/env bash
set -euo pipefail

if [[ $# -ne 1 ]]; then
    echo "usage: $0 /absolute/path/to/libmonitor.so" >&2
    exit 2
fi

monitor_lib=$(realpath "$1")
if [[ ! -f "$monitor_lib" ]]; then
    echo "monitor library does not exist: $monitor_lib" >&2
    exit 2
fi

test_root=$(mktemp -d "${TMPDIR:-/tmp}/datalife-stream-position.XXXXXX")
trap 'rm -rf "$test_root"' EXIT

# The offset of a traced file's descriptor is the program's, and the library
# must leave it where the C library put it:
#  - after fopen(..., "a") it is at the end of the file, and ftell() says so.
#    The library used to put it back to 0 when it looked for a meta header;
#  - a stream made with fdopen() starts where its descriptor is;
#  - fclose() of a stream that was only read does not move it. The library used
#    to call fflush() first, which moves the offset back to where the program
#    has read to: a parent that shares the offset with a child that closes the
#    stream then read again what it already had in its buffer.
# What the program sees is written to a file and compared with a run without
# the library, so the test does not depend on what a C library does by itself.
cat >"$test_root/stream_position.c" <<'EOF'
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define LINES 2000

static void make_file(const char *name, const char *content) {
    int fd = open(name, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    size_t length = strlen(content);
    if (fd < 0 || write(fd, content, length) != (ssize_t)length || close(fd) != 0) {
        perror(name);
        exit(1);
    }
}

int main(int argc, char **argv) {
    if (argc != 3 || chdir(argv[1]) != 0) {
        perror("work directory");
        return 1;
    }
    FILE *results = fopen(argv[2], "w");
    if (!results) {
        perror(argv[2]);
        return 1;
    }

    /* Opened for appending: the position is the end of the file. */
    make_file("data-append", "0123456789");
    FILE *fp = fopen("data-append", "a");
    if (!fp) {
        perror("data-append");
        return 1;
    }
    fprintf(results, "position after fopen(\"a\") of a 10-byte file: %ld\n", ftell(fp));
    fputs("X", fp);
    fprintf(results, "position after appending one byte: %ld\n", ftell(fp));
    fclose(fp);
    struct stat st;
    stat("data-append", &st);
    fprintf(results, "size after appending one byte: %ld\n", (long)st.st_size);

    /* A stream on a descriptor that is not at the start of its file. */
    int fd = open("data-append", O_RDONLY);
    lseek(fd, 4, SEEK_SET);
    fp = fdopen(fd, "r");
    if (!fp) {
        perror("fdopen");
        return 1;
    }
    long start = ftell(fp);
    fprintf(results, "position of a stream from fdopen() at offset 4: %ld, first byte '%c'\n", start, fgetc(fp));
    fclose(fp);

    /* A child closes a stream the parent goes on reading. */
    fp = fopen("data-lines", "w");
    for (int i = 0; i < LINES; i++) {
        fprintf(fp, "%07d\n", i);
    }
    fclose(fp);
    fp = fopen("data-lines", "r");
    char line[64];
    if (!fp || !fgets(line, sizeof line, fp)) {
        perror("data-lines");
        return 1;
    }
    fflush(results); /* or the child would write the results so far again */
    pid_t child = fork();
    if (child == 0) {
        fclose(fp);
        _exit(0);
    }
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child || status != 0) {
        fprintf(stderr, "the child that closes the stream failed (status %#x)\n", status);
        return 1;
    }
    int lines = 1, expected = 1, out_of_order = 0;
    while (fgets(line, sizeof line, fp)) {
        if (atoi(line) != expected) {
            out_of_order++;
        }
        expected = atoi(line) + 1;
        lines++;
    }
    fclose(fp);
    fprintf(results, "lines read by the parent after the child closed the stream: %d, out of order: %d\n", lines, out_of_order);

    /* The flush before a close is still made where it is needed: the size
       recorded at fclose() includes what was in the stream's buffer. */
    fp = fopen("data-written", "w");
    char block[100];
    memset(block, 'w', sizeof block);
    for (int i = 0; fp && i < 50; i++) { /* 5000 bytes; the last 904 are still in the buffer at fclose() */
        if (fwrite(block, 1, sizeof block, fp) != sizeof block) {
            fp = NULL;
        }
    }
    if (!fp || fclose(fp) != 0) {
        perror("data-written");
        return 1;
    }

    return fclose(results) != 0;
}
EOF

cc -Wall -Wextra -Werror "$test_root/stream_position.c" -o "$test_root/stream_position"

mkdir -p "$test_root/work-plain"
if ! timeout 20 env -u LD_PRELOAD "$test_root/stream_position" "$test_root/work-plain" "$test_root/results-plain" \
    >"$test_root/output-plain" 2>&1; then
    echo "the test program failed without the library:" >&2
    tail -n 20 "$test_root/output-plain" >&2
    exit 1
fi

run_case() {
    local mode=$1
    local traces="$test_root/traces-$mode"
    local work="$test_root/work-$mode"
    mkdir -p "$traces" "$work"
    local status=0
    timeout 20 env \
        LD_PRELOAD="$monitor_lib" \
        DATALIFE_OUTPUT_PATH="$traces" \
        DATALIFE_FILE_PATTERNS='data-*' \
        DATALIFE_JSON_OUTPUT="$mode" \
        "$test_root/stream_position" "$work" "$test_root/results-$mode" \
        >"$test_root/output-$mode" 2>&1 || status=$?
    if [[ $status -ne 0 ]]; then
        echo "the test program failed with status $status with the library (DATALIFE_JSON_OUTPUT=$mode):" >&2
        grep -v '^\[MONITOR\]' "$test_root/output-$mode" | tail -n 20 >&2
        exit 1
    fi
    if ! cmp -s "$test_root/results-plain" "$test_root/results-$mode"; then
        echo "the program sees other file positions with the library (DATALIFE_JSON_OUTPUT=$mode); without (<) and with (>):" >&2
        diff "$test_root/results-plain" "$test_root/results-$mode" >&2 || true
        exit 1
    fi

    if [[ $mode -eq 1 ]]; then
        local trace
        trace=$(compgen -G "$traces/data-written.*.w_blk_trace.json" | head -n 1 || true)
        if [[ -z $trace ]] || ! grep -q '"file_size_bytes": 5000,' "$trace"; then
            echo "trace of data-written does not record its size (5000 bytes) at fclose():" >&2
            cat "${trace:-/dev/null}" >&2
            exit 1
        fi
    fi
}

run_case 0
run_case 1
echo "the library leaves the file positions of streams as the program has them"
