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

test_root=$(mktemp -d "${TMPDIR:-/tmp}/datalife-fclose-error.XXXXXX")
trap 'rm -rf "$test_root"' EXIT

# fclose() writes what is still in the stream's buffer, and that is where a
# program learns that its last data did not reach the file (a full disk, a file
# size limit). The library writes the buffer itself before the close, to record
# the final size of the file. It used to drop the result: the C library discards
# a buffer it could not write, so the real fclose() found nothing left to write
# and the program was told that all was well.
# Three ways to make the write fail: /dev/full, a regular file under a file size
# limit of 0, and a wide character that cannot be converted to the encoding of
# its stream (that one fails without setting errno). What the program sees is
# written to a file and compared with a run without the library.
cat >"$test_root/fclose_error.c" <<'EOF'
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wchar.h>

static void report(FILE *results, const char *what, int ret, int error) {
    fprintf(results, "fclose() of %s: %d, errno %d (%s)\n", what, ret, ret ? error : 0, ret ? strerror(error) : "none");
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

    /* A device that takes no data. Only if it is one: where it is missing,
       fopen() would make a regular file of that name. */
    struct stat st;
    FILE *fp = stat("/dev/full", &st) == 0 && S_ISCHR(st.st_mode) ? fopen("/dev/full", "w") : NULL;
    if (!fp) {
        fprintf(results, "/dev/full cannot be opened\n");
    } else {
        fputs("data that cannot be written\n", fp);
        errno = 0;
        int ret = fclose(fp);
        report(results, "a stream on /dev/full with buffered data", ret, errno);
    }

    /* A regular file that may not grow. The limit holds for every file of the
       process, so it is taken away again right after the close. */
    struct rlimit limit, none;
    signal(SIGXFSZ, SIG_IGN);
    fp = fopen("data-limited", "w");
    if (!fp || getrlimit(RLIMIT_FSIZE, &limit) != 0) {
        perror("data-limited");
        return 1;
    }
    fputs("data that cannot be written\n", fp);
    none = limit;
    none.rlim_cur = 0;
    if (setrlimit(RLIMIT_FSIZE, &none) != 0) {
        perror("setrlimit");
        return 1;
    }
    errno = 0;
    int ret = fclose(fp);
    int error = errno;
    if (setrlimit(RLIMIT_FSIZE, &limit) != 0) {
        perror("setrlimit");
        return 1;
    }
    report(results, "a file that may not grow, with buffered data", ret, error);

    /* A wide character with no form in the stream's encoding. The C library
       says nothing in errno about this failure, so it is not compared. */
    fp = fopen("data-wide", "w,ccs=UTF-16LE");
    if (!fp) {
        fprintf(results, "a stream with an encoding cannot be opened\n");
    } else {
        wint_t put = fputwc((wchar_t)0xd800, fp);
        errno = 0; /* an older error must not stand in for this one */
        ret = fclose(fp);
        fprintf(results, "fclose() of a stream with a wide character that cannot be converted (fputwc %s): %d\n",
                put == WEOF ? "failed" : "succeeded", ret);
    }

    /* Nothing changes where the data can be written, or there is none. */
    fp = fopen("data-written", "w");
    if (!fp) {
        perror("data-written");
        return 1;
    }
    fputs("data that can be written\n", fp);
    errno = 0;
    ret = fclose(fp);
    report(results, "a file with buffered data", ret, errno);

    fp = fopen("data-written", "r");
    char line[64];
    if (!fp || !fgets(line, sizeof line, fp)) {
        perror("data-written");
        return 1;
    }
    errno = 0;
    ret = fclose(fp);
    report(results, "a file that was read", ret, errno);

    return fclose(results) != 0;
}
EOF

cc -Wall -Wextra -Werror "$test_root/fclose_error.c" -o "$test_root/fclose_error"

mkdir -p "$test_root/work-plain"
if ! timeout 20 env -u LD_PRELOAD "$test_root/fclose_error" "$test_root/work-plain" "$test_root/results-plain" \
    >"$test_root/output-plain" 2>&1; then
    echo "the test program failed without the library:" >&2
    tail -n 20 "$test_root/output-plain" >&2
    exit 1
fi
# The comparison below says nothing unless a close did fail.
if ! grep -q '^fclose() of a file that may not grow, with buffered data: -1,' "$test_root/results-plain"; then
    echo "a file size limit of 0 does not make fclose() fail here, without the library:" >&2
    cat "$test_root/results-plain" >&2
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
        DATALIFE_FILE_PATTERNS='data-*,full' \
        DATALIFE_JSON_OUTPUT="$mode" \
        "$test_root/fclose_error" "$work" "$test_root/results-$mode" \
        >"$test_root/output-$mode" 2>&1 || status=$?
    if [[ $status -ne 0 ]]; then
        echo "the test program failed with status $status with the library (DATALIFE_JSON_OUTPUT=$mode):" >&2
        grep -v '^\[MONITOR\]' "$test_root/output-$mode" | tail -n 20 >&2
        exit 1
    fi
    if ! cmp -s "$test_root/results-plain" "$test_root/results-$mode"; then
        echo "fclose() reports something else with the library (DATALIFE_JSON_OUTPUT=$mode); without (<) and with (>):" >&2
        diff "$test_root/results-plain" "$test_root/results-$mode" >&2 || true
        exit 1
    fi

    # The comparison above was made with the library at work: it traced the file
    # that took its data and, where there is one, /dev/full. With JSON output
    # the trace is there only if writes were recorded; the older output has a
    # header for every traced file. (Not looked at for data-limited, where the
    # limit also stops the library from writing the trace at the close, nor for
    # data-wide, where nothing reaches the file.)
    local names=(data-written) name trace
    if grep -q '^fclose() of a stream on /dev/full' "$test_root/results-plain"; then
        names+=(full)
    fi
    for name in "${names[@]}"; do
        if [[ $mode -eq 1 ]]; then
            trace=$(compgen -G "$traces/$name.*.w_blk_trace.json" | head -n 1 || true)
        else
            trace=$(compgen -G "$traces/${name}_*_w_stat" | head -n 1 || true)
        fi
        if [[ -z $trace || ! -s $trace ]]; then
            echo "no write trace of $name in $traces (DATALIFE_JSON_OUTPUT=$mode):" >&2
            ls -l "$traces" >&2
            exit 1
        fi
    done
}

run_case 0
run_case 1
echo "fclose() reports a buffer it could not write, with the library as without"
