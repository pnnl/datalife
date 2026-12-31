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
`cmake -DPORTUS_TELEMETER=ON -DPORTUS_TELEMETER_ROOT=/path/to/prefix ..` links the PORTUS telemeter's client library into `libmonitor.so`. The prefix holds `include/portus_telemeter_client.h` and, in `lib/`, `libportus_telemeter_client.a`, `libtelemeter_schema.a` and `libtelemeter_nanopb.a`, as the telemeter's build installs them; a missing one stops the configuring. The option is off in a fresh build directory, and a build without it is the build described above; a build directory configured with it keeps it until `cmake -DPORTUS_TELEMETER=OFF ..` turns it off. With it, the library is inside `libmonitor.so` and its names are not shown outside. Of the monitor's own names only its hooks are shown, the functions that `src/hooks.map` lists (54, and four more where glibc is older than 2.33), so that at each program's start the loader has fewer of the monitor's own names to look up; a build without the option shows all of its names, as before. Such a build is compiled as C++17 instead of C++14: the settings of `inc/Config.h`, most of them read from the environment, are then worked out once when the library is loaded, and not once in each of its source files. With `MONITOR_THREAD_STATS` the monitor's own start is therefore counted for its thread too. And the C++ runtime is put into `libmonitor.so`, so that a program that needs none does not load one for the monitor's sake. That takes the compiler's static `libstdc++.a`; where it is not installed (on Red Hat and its relatives it is in the package `libstdc++-static`), the configuring warns, and the library needs `libstdc++.so` as before. One limit comes with it: where an error is thrown inside one of the monitor's hooks (memory runs out, or a file is closed with DataLife's files asked for and no thread can be started), and a C++ program catches it and goes on, the program's own `std::uncaught_exceptions()` is one too low from then on, and a `std::system_error` does not compare equal to the program's `std::errc`; a C program ends there, as before.

In such a build the variable `DATALIFE_TELEMETER` chooses, once per process, how the monitor reports:

- unset, empty or `0`: through the monitor's files, as described in this README. The client library is not started and opens no descriptor.
- `1`: through the client library, which is started when the monitor is loaded, with the identity the environment gives (`PORTUS_TELEMETER_LAUNCH_ID`, which a launcher that reports on the task hands down to it; else one composed from `DATALIFE_TASK_NAME`, the pid, the process's start time as the kernel keeps it, and the host; on Linux, where `/proc/self/stat` can be read, that name stays the same when the program calls `exec` with the same task name on the same host, and elsewhere the second of the call stands in for the start time and the name can change) and with the transport its own variables name (`PORTUS_TELEMETER_SOCKET`, `PORTUS_TELEMETER_SERVER`). The monitor then writes no trace file, none of the older statistics files and no task record, also where the library could not be started or found nothing to send to, and `DATALIFE_OUTPUT_PATH` need not be set. Any other value is taken as `1`.

With `1`, and the library started, a process reports its own end: when the monitor is unloaded, at a return from `main` or at `exit`, its end, with the time the monitor was loaded into the program, which stands for the program's start, the times and the number of I/O calls of the monitor's task record and the exit code 0, which the monitor does not know, and then the stream's tally, the library's count of what it sent. With or without `MONITOR_PRINT_STATS`, and in a build with or without `TIMER_JSON`. Nothing is sent when the monitor is loaded: a process is first heard from at its first close of a tracked file that it read or wrote, or at its end. So the telemeter's server knows a program's start only once the program has ended, and after an `exec` the start it is told is the later program's. A forked child that ends that way reports its end, whose start is the time of the fork, and its tally. A process that ends by `_exit`, by a signal or by `exec` reports no end and no tally. Where it had reported a file before, the telemeter's server says of its stream that its loss is unknown. Where it had not, it has sent nothing, and all there is of it is its connection to the collector: so a program that only passes control on by `exec`, as `env`, `nice` and a shell's `exec` do, leaves nothing behind, and neither does a program that is killed before its first close. The server must know this kind of sender, so it is brought up to date before the monitor reports to it this way.

With `1`, and the library started, a tracked file's accesses are reported at each of its closes, in the thread that closes, with no thread started and no file written: one event for each direction, read and write, in which the file was accessed since its last close. With `1` the monitor counts by the file and not by the name it was opened under: at each tracked open it asks the kernel which file the descriptor is, by its device, its inode number and, where the kernel gives one, its time of birth, and keeps one set of counts for each file. So one file opened under two names, `x` and `./x` or two links, has one set, and the first close reports what both descriptors did; two files opened under one name, from two directories or one put in the other's place, have two. A file whose inode number the kernel gave again after its first was gone has counts of its own where the kernel gives a time of birth, and adds to the first's where it does not. Where the kernel does not answer, the file is counted under the name it was opened under, as without `1`. An event holds the name the file was last opened under in the process or, after a rename while the file was open, the new name, given to the file the kernel finds under it after the rename; as the file's id, the one the telemeter's client library makes from the open descriptor (`portus_telemeter_file_facts`): the same on every node and under every name for a file on a shared file system that the file named by `PORTUS_TELEMETER_MOUNTS` trusts, the node's own for a file on a node's own disk of a trusted kind, and the process's own for any other file or for a file counted under the name it was opened under; the closing line says what became of that file of trusted mounts, after `mounts`; the two running totals a trace file holds (`access_frequency` and `data_volume`), the file's size at the close, and the time of the close. `DATALIFE_JSON_OUTPUT` makes no difference to what is sent. A file still open when the process ends is not reported, and a renamed file is followed in memory and not reported again. Two closes in two threads are reported one after the other, and a close waits for another's report for 100 ms at most. The process's end waits for the closes that are under way in other threads, for 100 ms at most too. Where a close is still under way then, or a close was not reported, no tally is sent; a line before the closing line says how many closes the end knew were not reported: `[MONITOR] telemeter: pid <pid> not reported: <n> closes`. A close that begins after the process's end has begun is not reported.

With the files chosen, as in a build without the option, the monitor tracks no file whose path, as the program gave it to the open, holds `tty`, to keep away from terminals. With the client library chosen, a file opened under such a path whose name matches a pattern is tracked like any other, as one in a directory `/tmp/pttyake3qp` is; left out is a terminal opened under such a path, which the open descriptor tells.

With the files chosen, the monitor looks into every regular file that matches no pattern, but for one under a path that holds `tty`, before the program's own open of it: it asks for its status, opens it, reads its first 23 bytes and closes it, in search of a file that describes another to the monitor, whose first line is `MONITOR0.1`. With the client library chosen it does not: a program's open of such a file is one open. A program that loads many small files from a shared file system, as Python does its libraries, asks that file system for about half as many opens. No file is found the less for it, since the 23 bytes end before the word that would make it one.

With `1` the monitor adds one line as the last of its closing lines on standard error, under `MONITOR_PRINT_STATS` as they are: `[MONITOR] telemeter: pid <pid> started transport <socket|udp|none> sent <n> dropped <n> refused <n> outside <n> tally <sent|not sent> mounts <state>`, or `[MONITOR] telemeter: pid <pid> not started: <why>`. `sent` counts the events, the file accesses and the end, and not the tally. `mounts` says what became of the file of trusted mounts that `PORTUS_TELEMETER_MOUNTS` names: `not-read` where no close needed it, `unset`, `unreadable`, `empty`, or `read:<lines>`, with `,bad:<n>` where lines could not be read. A value that is neither `0` nor `1` is said in a line before it; like the monitor's other closing lines, these are not printed with `MONITOR_PRINT_STATS=0` or by a process that ends by `_exit` or a signal. The library holds up to three descriptors until the process ends, its two sockets and the kernel's list of mounts; a program's `close()` of one of them returns -1 with `EBADF`, and the descriptor stays, unless the program has put a descriptor of its own onto that number, which it may close.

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