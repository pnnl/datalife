// The PORTUS telemeter's client library inside the monitor: see Telemeter.h.
// This file is compiled only with the CMake option PORTUS_TELEMETER.

#include "Telemeter.h"

#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <cstdlib>
#include <cstring>
#include <time.h>
#include <unistd.h>

#include "MonitorPathPolicy.h"
#include "portus_telemeter_client.h"

namespace {

// Written by telemeterStart() alone, in the monitor's constructor, and only
// read afterwards. Plain values with no constructor of their own, so a hook
// that runs before or after the monitor's other statics reads them safely.
bool on = false;                   // DATALIFE_TELEMETER chose the client library
bool started = false;              // and the library took the start
char notStarted[96] = "";          // else why it did not
char declined[33] = "";            // a value that is neither 0 nor 1, as far as it is printed

// The lock of a close's report, and what the process's end reads. Atomics
// with no constructor of their own, for the same reason; a forked child
// sets them back in telemeterForkChild().
std::atomic<bool> reporting(false);        // the lock among closes, from telemeterReportBegin() to telemeterReportEnd()
std::atomic<bool> ended(false);            // the process's end has begun: no close is let in
std::atomic<int64_t> pending(0);           // closes that are registered: between their begin and their end
std::atomic<uint64_t> notReported(0);      // closes that had something to report and were not let in
uint64_t owedAtEnd = 0;                    // notReported as the process's end read it: what withheld the tally

const int64_t LOCK_WAIT_NS = 100 * 1000 * 1000;

int64_t monotonicNs() {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

void shortPause() {
    const struct timespec pause = {0, 50 * 1000};
    nanosleep(&pause, nullptr);
}

// The lock among closes, or false after LOCK_WAIT_NS. No thread is woken by
// another: a holder has it briefly, so a waiter looks again after a short
// sleep, and a holder that never gives it back costs the waiter the limit.
bool lockReport() {
    const int64_t deadline = monotonicNs() + LOCK_WAIT_NS;
    for (;;) {
        bool expected = false;
        if (reporting.compare_exchange_strong(expected, true)) {
            return true;
        }
        if (monotonicNs() >= deadline) {
            return false;
        }
        shortPause();
    }
}

// Whether no close is registered, waited for until LOCK_WAIT_NS have gone.
bool noClosePending() {
    const int64_t deadline = monotonicNs() + LOCK_WAIT_NS;
    while (pending.load() != 0) {
        if (monotonicNs() >= deadline) {
            return false;
        }
        shortPause();
    }
    return true;
}

// Seconds as whole nanoseconds, never out of the field's range: a
// conversion of a number that does not fit would be undefined.
uint64_t nanoseconds(double seconds) {
    const double ns = seconds * 1e9;
    if (!(ns > 0)) {
        return 0; // negative, zero, or no number
    }
    if (ns >= 18446744073709551616.0) {
        return UINT64_MAX; // 2^64 and more
    }
    return (uint64_t)(ns + 0.5); // the largest number under 2^64 that a double holds stays itself
}

const char *transportName(int transport) {
    switch (transport) {
    case PORTUS_TELEMETER_TRANSPORT_SOCKET:
        return "socket";
    case PORTUS_TELEMETER_TRANSPORT_UDP:
        return "udp";
    default:
        return "none";
    }
}

} // namespace

void telemeterStart() {
    const char *value = getenv("DATALIFE_TELEMETER");
    if (value == nullptr || value[0] == '\0' || strcmp(value, "0") == 0) {
        return; // through the monitor's files: the library is not started
    }
    on = true;
    if (strcmp(value, "1") != 0) {
        size_t length = 0;
        for (; value[length] != '\0' && length < sizeof declined - 1; ++length) {
            const unsigned char c = (unsigned char)value[length];
            declined[length] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
        }
        declined[length] = '\0';
    }

    // The library closes a descriptor of its own while it starts, and that
    // close() is the monitor's hook, which touches the monitor's tables
    // before it asks whether the monitor is ready.
    ScopedMonitorInternalIO internal_io;

    const int version = portus_telemeter_interface_version();
    if (version != PORTUS_TELEMETER_INTERFACE_VERSION) {
        snprintf(notStarted, sizeof notStarted, "the linked library's interface version is %d and the header's %d",
                 version, PORTUS_TELEMETER_INTERFACE_VERSION);
        return;
    }
    struct portus_telemeter_identity identity;
    char storage[PORTUS_TELEMETER_IDENTITY_STORAGE];
    if (portus_telemeter_identity_from_environment(&identity, storage, sizeof storage) != PORTUS_TELEMETER_OK) {
        // The library gives one status for both causes.
        snprintf(notStarted, sizeof notStarted, "no usable identity in the environment (a name over %d bytes, or no host name)",
                 PORTUS_TELEMETER_MAX_ID_BYTES);
        return;
    }
    const int status = portus_telemeter_init(&identity, PORTUS_TELEMETER_DATALIFE_LIBRARY);
    if (status != PORTUS_TELEMETER_OK) {
        snprintf(notStarted, sizeof notStarted, "the library declined the start, status %d", status);
        return;
    }
    started = true;
    // No event is sent here. A process is first heard from at its first
    // closed file or at its end, which carries the time of its start: a
    // program that only passes control on by exec, as env, nice and a
    // shell's exec do, then leaves no stream that never ends.
}

int telemeterReportBegin() {
    if (!started) {
        return TELEMETER_SKIP; // a library that declined its start is sent nothing
    }
    // Registered first, and only then the look at whether the end has begun:
    // the end says so first and only then reads the registrations. So the
    // end waits for every close it does not turn away here.
    pending.fetch_add(1);
    if (ended.load()) {
        return TELEMETER_MISSED;
    }
    return lockReport() ? TELEMETER_REPORT : TELEMETER_MISSED;
}

void telemeterReportEnd(int admitted, bool owed) {
    if (admitted == TELEMETER_SKIP) {
        return;
    }
    if (admitted == TELEMETER_REPORT) {
        reporting.store(false);
    } else if (owed) {
        notReported.fetch_add(1); // before the registration is given back: the end reads it after the registrations
    }
    pending.fetch_sub(1);
}

void telemeterFileFacts(int fd, const std::string &counted, std::string &file_id,
                        int64_t &size_bytes, int64_t &allocated_bytes, const char *&source) {
    struct portus_telemeter_counted how;
    memset(&how, 0, sizeof how);
    unsigned major = 0, minor = 0, nanoseconds = 0;
    unsigned long long inode = 0;
    long long seconds = 0;
    int read = 0;
    if (!counted.empty() && counted[0] == '\0') {
        // A key, as fileKey() below writes it, after its zero byte.
        read = sscanf(counted.c_str() + 1, "%u:%u:%llu:%lld.%u", &major, &minor, &inode, &seconds, &nanoseconds);
    }
    if (read == 3 || read == 5) {
        how.by = PORTUS_TELEMETER_COUNTED_BY_FILE;
        how.device_major = major;
        how.device_minor = minor;
        how.inode = inode;
        how.has_birth = read == 5;
        how.birth_seconds = seconds;
        how.birth_nanoseconds = nanoseconds;
    } else {
        how.by = PORTUS_TELEMETER_COUNTED_BY_NAME;
        how.name = counted.data();
        how.name_length = counted.size() < PORTUS_TELEMETER_MAX_PATH_BYTES ? counted.size() : PORTUS_TELEMETER_MAX_PATH_BYTES;
    }
    struct portus_telemeter_file_facts facts;
    if (portus_telemeter_file_facts(fd, &how, &facts) != PORTUS_TELEMETER_OK) {
        file_id.clear();
        return;
    }
    file_id = facts.file_id;
    if (facts.has_size) {
        size_bytes = (int64_t)facts.size_bytes;
        allocated_bytes = (int64_t)facts.allocated_bytes;
        source = facts.size_source == PORTUS_TELEMETER_SIZE_STATX ? "statx_at_close" : "posix_fstat_at_close";
    }
}

void telemeterFileAccess(const std::string &name, const std::string &file_id, bool is_read, uint64_t access_count,
                         uint64_t transferred_bytes, int64_t file_size_bytes, uint64_t closed_ns) {
    struct portus_telemeter_access access;
    memset(&access, 0, sizeof access);
    access.path = name.data();
    access.path_length = name.size();
    access.file_id = file_id.c_str(); // "" is no id: the server knows the file by its path
    access.direction = is_read ? PORTUS_TELEMETER_READ : PORTUS_TELEMETER_WRITE;
    access.access_count = access_count;
    access.transferred_bytes = transferred_bytes;
    access.first_access_ns = 0; // the monitor keeps the time of the open, which is not it
    access.last_access_ns = closed_ns;
    access.file_size_bytes = file_size_bytes > 0 ? (uint64_t)file_size_bytes : 0; // 0 also where it could not be taken
    portus_telemeter_file_access(&access);
}

void telemeterForkChild() {
    reporting.store(false);
    pending.store(0);
    notReported.store(0);
}

void telemeterTaskEnd(uint64_t started_ns, double io_time_s, uint64_t io_busy_time_ns,
                      double compute_time_s, uint64_t io_calls) {
    if (!started) {
        return; // a library that declined its start is sent nothing
    }
    // No close is let in from here on, and the closes that are registered
    // end first: the library's finish is for a moment when no event call is
    // under way.
    ended.store(true);
    const bool quiet = noClosePending();
    // The library calls nothing the monitor hooks here; marked all the same,
    // as its start is.
    ScopedMonitorInternalIO internal_io;
    struct portus_telemeter_task_end end;
    memset(&end, 0, sizeof end);
    end.exit_code = 0; // the monitor does not know it, and writes none into its task record either
    end.started_ns = started_ns;
    end.io_time_ns = nanoseconds(io_time_s);
    end.io_busy_time_ns = io_busy_time_ns;
    end.compute_time_ns = nanoseconds(compute_time_s);
    end.io_calls = io_calls;
    portus_telemeter_task_finished(&end);
    // No tally where a close's report may still be under way, or where a
    // close was not reported: the tally would call the stream whole.
    owedAtEnd = notReported.load();
    if (quiet && owedAtEnd == 0) {
        portus_telemeter_finish();
    }
}

bool telemeterOn() {
    return on;
}

bool telemeterTerminalUnderTty(int fd, const char *path) {
    if (strstr(path, "tty") == nullptr) {
        return false;
    }
    const int saved = errno; // the program's errno is the program's
    const bool terminal = isatty(fd) == 1;
    errno = saved;
    return terminal;
}

// The key of what statx(dirfd, path, flags) names: telemeterFileKey() and
// telemeterPathKey() in Telemeter.h.
static bool fileKey(int dirfd, const char *path, int flags, std::string &key, bool &regular) {
#ifdef STATX_BTIME
    const int saved = errno; // the program's errno is the program's
    struct statx answer;
    const int status = statx(dirfd, path, flags, STATX_TYPE | STATX_INO | STATX_BTIME, &answer);
    errno = saved;
    if (status != 0 || (answer.stx_mask & (STATX_TYPE | STATX_INO)) != (STATX_TYPE | STATX_INO)) {
        return false;
    }
    char text[96];
    int length = snprintf(text, sizeof text, "%" PRIu32 ":%" PRIu32 ":%" PRIu64, answer.stx_dev_major,
                          answer.stx_dev_minor, (uint64_t)answer.stx_ino);
    if (length > 0 && (answer.stx_mask & STATX_BTIME) && (size_t)length < sizeof text) {
        length += snprintf(text + length, sizeof text - (size_t)length, ":%" PRId64 ".%09" PRIu32,
                           (int64_t)answer.stx_btime.tv_sec, answer.stx_btime.tv_nsec);
    }
    if (length <= 0 || (size_t)length >= sizeof text) {
        return false;
    }
    key.assign(1, '\0');
    key.append(text, (size_t)length);
    regular = S_ISREG(answer.stx_mode);
    return true;
#else
    (void)dirfd, (void)path, (void)flags, (void)key, (void)regular;
    return false; // a C library without statx: counted under the spelled name
#endif
}

bool telemeterFileKey(int fd, std::string &key, bool &regular) {
    return fileKey(fd, "", AT_EMPTY_PATH, key, regular);
}

bool telemeterPathKey(int dirfd, const char *path, std::string &key) {
    bool regular = false;
    return path && *path && fileKey(dirfd, path, AT_SYMLINK_NOFOLLOW, key, regular);
}

bool telemeterHolds(int fd) {
    return portus_telemeter_owns_descriptor(fd) != 0;
}

void telemeterClosingLine() {
    if (!on) {
        return;
    }
    // Made in a buffer of its own and written in one call: nothing is
    // allocated at the process's end, the program's std::cerr and its state
    // are not used, and a parent's and a forked child's lines do not mix.
    char line[512];
    int length = 0;
    const long pid = (long)getpid();
    if (declined[0] != '\0') {
        length += snprintf(line + length, sizeof line - length,
                           "[MONITOR] telemeter: pid %ld DATALIFE_TELEMETER=\"%s\" is neither 0 nor 1 and was taken as 1\n",
                           pid, declined);
    }
    if (!started) {
        length += snprintf(line + length, sizeof line - length, "[MONITOR] telemeter: pid %ld not started: %s\n", pid, notStarted);
    } else {
        const unsigned long long missed = (unsigned long long)owedAtEnd; // what the end knew of
        if (missed != 0 && length < (int)sizeof line) {
            length += snprintf(line + length, sizeof line - length, "[MONITOR] telemeter: pid %ld not reported: %llu closes\n", pid, missed);
        }
        struct portus_telemeter_counters counters;
        memset(&counters, 0, sizeof counters);
        portus_telemeter_counters(&counters);
        // What became of the file of trusted mounts, which the closes'
        // file ids depend on: never needed, not given, not readable, empty,
        // or read, with its lines and the lines it skipped.
        int lines = 0, bad = 0;
        char mounts[48];
        switch (portus_telemeter_mounts_state(&lines, &bad)) {
        case PORTUS_TELEMETER_MOUNTS_UNSET: snprintf(mounts, sizeof mounts, "unset"); break;
        case PORTUS_TELEMETER_MOUNTS_UNREADABLE: snprintf(mounts, sizeof mounts, "unreadable"); break;
        case PORTUS_TELEMETER_MOUNTS_EMPTY: snprintf(mounts, sizeof mounts, "empty"); break;
        case PORTUS_TELEMETER_MOUNTS_READ: snprintf(mounts, sizeof mounts, "read:%d", lines); break;
        default: snprintf(mounts, sizeof mounts, "not-read"); break;
        }
        if (bad != 0) {
            const size_t used = strlen(mounts);
            snprintf(mounts + used, sizeof mounts - used, ",bad:%d", bad);
        }
        length += snprintf(line + length, sizeof line - length,
                           "[MONITOR] telemeter: pid %ld started transport %s sent %llu dropped %llu refused %llu outside %llu tally %s mounts %s\n",
                           pid, transportName(counters.transport),
                           (unsigned long long)counters.events_sent, (unsigned long long)counters.events_dropped,
                           (unsigned long long)counters.events_refused, (unsigned long long)counters.calls_outside,
                           counters.tally_sent ? "sent" : "not sent", mounts);
    }
    if (length > (int)sizeof line - 1) {
        length = (int)sizeof line - 1; // snprintf says what it would have written
    }
    // The monitor's own I/O: its write() hook passes it on. Whether it arrived is not looked at.
    ScopedMonitorInternalIO internal_io;
    ssize_t written = write(STDERR_FILENO, line, (size_t)length);
    (void)written;
}
