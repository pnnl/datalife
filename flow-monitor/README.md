# Dataflow Monitor (`flow-monitor`)

## Overview

The Dataflow Monitor is a dynamic library that can be preloaded into an application to trace its POSIX I/O calls (e.g., `open`, `read`, `write`). It generates detailed trace files in JSON format that capture file access patterns, I/O sizes, and performance metrics. This data is intended for post-mortem analysis by the `flow-analysis` toolkit to understand and optimize data workflows.

## Building

### Requirements
*   A C++14 compatible compiler (GCC is preferred).
*   CMake (version 2.8 or newer).

### Instructions
To build the `libmonitor.so` shared library, run the following commands from the `flow-monitor` directory:

```sh
mkdir build && cd build
cmake ..
make
```
This will create the shared library at `build/src/libmonitor.so`.

### Optional: the PORTUS telemeter's client library
`cmake -DPORTUS_TELEMETER=ON -DPORTUS_TELEMETER_ROOT=/path/to/prefix ..` links the PORTUS telemeter's client library into `libmonitor.so`. The prefix holds `include/portus_telemeter_client.h` and, in `lib/`, `libportus_telemeter_client.a`, `libtelemeter_schema.a` and `libtelemeter_nanopb.a`, as the telemeter's build installs them; a missing one stops the configuring. The option is off in a fresh build directory, and a build without it is the build described above; a build directory configured with it keeps it until `cmake -DPORTUS_TELEMETER=OFF ..` turns it off. With it, the library is inside `libmonitor.so` and its names are not shown outside.

In such a build the variable `DATALIFE_TELEMETER` chooses, once per process, how the monitor reports:

- unset, empty or `0`: through the monitor's files, as described in this README. The client library is not started and opens no descriptor.
- `1`: through the client library, which is started when the monitor is loaded, with the identity the environment gives (`PORTUS_TELEMETER_LAUNCH_ID`, else one composed from `DATALIFE_TASK_NAME`, the pid and the host) and with the transport its own variables name (`PORTUS_TELEMETER_SOCKET`, `PORTUS_TELEMETER_SERVER`). The monitor then writes no trace file, none of the older statistics files and no task record, also where the library could not be started or found nothing to send to, and `DATALIFE_OUTPUT_PATH` need not be set. Any other value is taken as `1`.

With `1`, and the library started, a process reports its own start and end: a start when the monitor is loaded; and when the monitor is unloaded, at a return from `main` or at `exit`, its end, with the times and the number of I/O calls of the monitor's task record and the exit code 0, which the monitor does not know, and then the stream's tally, the library's count of what it sent. With or without `MONITOR_PRINT_STATS`, and in a build with or without `TIMER_JSON`. A forked child that ends that way reports its end, whose start is the time of the fork, and its tally, and no start. A process that ends by `_exit`, by a signal or by `exec` reports no end and no tally; the telemeter's server then says of its stream that its loss is unknown, where it saw the stream at all: a forked child that calls `exec` at once has sent nothing. The server must know this kind of sender, so it is brought up to date before the monitor reports to it this way. No file access is reported yet.

With `1` the monitor adds one line as the last of its closing lines on standard error, under `MONITOR_PRINT_STATS` as they are: `[MONITOR] telemeter: pid <pid> started transport <socket|udp|none> sent <n> dropped <n> refused <n> outside <n> tally <sent|not sent>`, or `[MONITOR] telemeter: pid <pid> not started: <why>`. `sent` counts the events and not the tally. A value that is neither `0` nor `1` is said in a line before it; like the monitor's other closing lines, these are not printed with `MONITOR_PRINT_STATS=0` or by a process that ends by `_exit` or a signal. The library holds up to two descriptors until the process ends; a program's `close()` of one of them returns -1 with `EBADF`, and the descriptor stays, unless the program has put a descriptor of its own onto that number, which it may close.

## Usage

The monitor is enabled by preloading the `libmonitor.so` library when launching an application.

```sh
LD_PRELOAD=/path/to/libmonitor.so your_application [app-args]
```

### Environment Variables

The monitor's behavior can be configured through the following environment variables:

*   #### `DATALIFE_OUTPUT_PATH`
    *   **Purpose**: Specifies the directory where the output trace files (in `.json` format) will be saved.
    *   **Default**: If not set, it defaults to an empty string (`""`), which means trace files will be created in the **current working directory** of the application being executed.
    *   **IMPORTANT**: The specified directory **must already exist**. The monitor will not create the directory, and file generation will fail if the path is invalid.

*   #### `DATALIFE_FILE_PATTERNS`
    *   **Purpose**: A comma-separated list of glob patterns that determine which files to trace.
    *   **Default**: If not set, the default pattern is `*.datalifetest`.
    *   **Example**: To trace all `.dat` and `.log` files, you would set:
        ```sh
        export DATALIFE_FILE_PATTERNS="*.dat,*.log"
        ```
    *   **Matching**: A pattern is matched against the base name of a file (the part after the last `/`), not its path. A file that a tool writes under another name is traced only if a pattern matches that name too. `fasterq-dump`, for example, writes its output to temporary chunks named `<accession>.<host>.<pid>.<n>.<m>` before it assembles the FASTQ file, so `*.fastq` alone misses them and a pattern such as `SRR*` is needed as well.
    *   **Renamed files**: When the process that reads or writes a traced file renames it (`rename`, `renameat`, `renameat2`), what was recorded under the old name is reported under the new one, added to anything recorded there, and the trace files already written for the old name are replaced by ones for the new name. A temporary file that becomes the result is therefore reported as the result. Each such rename is listed under `renames` in the process's `monitor_timer.*.json` (or on a `[MONITOR] rename` line when the library is built without `TIMER_JSON`), with `"followed": true`. A rename the monitor cannot follow is listed with `"followed": false` when either name matches a pattern: a file written by one process and renamed by another (`mv`, for example), or a file renamed onto one that is still open. Names are compared as the program spells them, and a renamed directory is not followed.

*   #### `DATALIFE_JSON_OUTPUT`
    *   **Purpose**: Enables JSON-only output mode when set to `1`. When enabled, the monitor will generate trace data in JSON format without creating additional stat files.
    *   **Default**: If not set, defaults to `0` (disabled).
    *   **Example**: To enable JSON output mode:
        ```sh
        export DATALIFE_JSON_OUTPUT=1
        ```

## Minimal Example

After building the library, you can run the following commands to trace the I/O of the `dd` command on a test file.

```sh
# 1. Create an output directory and a test file.
mkdir -p /tmp/datalife_traces
dd if=/dev/zero of=my_test_file.datalifetest bs=1M count=10

# 2. Set environment variables and run a command with the monitor preloaded.
export DATALIFE_OUTPUT_PATH=/tmp/datalife_traces
export DATALIFE_FILE_PATTERNS="*.datalifetest"
LD_PRELOAD=./build/src/libmonitor.so dd if=my_test_file.datalifetest of=/dev/null bs=1M

# 3. Verify the output trace file.
ls -l /tmp/datalife_traces

# 4. Clean up the test file.
rm my_test_file.datalifetest
```
After running this, you should see a `.json` trace file in the `/tmp/datalife_traces` directory corresponding to the `dd` command's read operation.