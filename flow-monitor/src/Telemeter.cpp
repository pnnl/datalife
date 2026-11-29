// The PORTUS telemeter's client library inside the monitor: see Telemeter.h.
// This file is compiled only with the CMake option PORTUS_TELEMETER.

#include "Telemeter.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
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
    // The task's start. The sender is the task itself, so no host is named
    // beside the one every event carries.
    portus_telemeter_task_started(nullptr);
}

void telemeterTaskEnd(uint64_t started_ns, double io_time_s, uint64_t io_busy_time_ns,
                      double compute_time_s, uint64_t io_calls) {
    if (!started) {
        return; // a library that declined its start is sent nothing
    }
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
    portus_telemeter_finish();
}

bool telemeterOn() {
    return on;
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
        struct portus_telemeter_counters counters;
        memset(&counters, 0, sizeof counters);
        portus_telemeter_counters(&counters);
        length += snprintf(line + length, sizeof line - length,
                           "[MONITOR] telemeter: pid %ld started transport %s sent %llu dropped %llu refused %llu outside %llu tally %s\n",
                           pid, transportName(counters.transport),
                           (unsigned long long)counters.events_sent, (unsigned long long)counters.events_dropped,
                           (unsigned long long)counters.events_refused, (unsigned long long)counters.calls_outside,
                           counters.tally_sent ? "sent" : "not sent");
    }
    if (length > (int)sizeof line - 1) {
        length = (int)sizeof line - 1; // snprintf says what it would have written
    }
    // The monitor's own I/O: its write() hook passes it on. Whether it arrived is not looked at.
    ScopedMonitorInternalIO internal_io;
    ssize_t written = write(STDERR_FILENO, line, (size_t)length);
    (void)written;
}
