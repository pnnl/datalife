// The PORTUS telemeter's client library inside the monitor.
//
// Compiled only in a build with the CMake option PORTUS_TELEMETER, which
// links the client library's static archives into libmonitor.so and defines
// the macro of the same name. Everything the monitor does with that library
// goes through the functions declared here, so that the rest of the monitor
// holds single calls between #ifdef PORTUS_TELEMETER and #endif.
//
// At run time the variable DATALIFE_TELEMETER chooses how the monitor
// reports, once per process, when the monitor is loaded:
//
//   unset, empty or 0   through the monitor's files, as in a build without
//                       the option. The client library is not started and
//                       opens no descriptor.
//   1                   through the client library. The monitor writes no
//                       trace file, none of the older statistics files and
//                       no task record, whether the library could be started
//                       or not and whether it found anything to send to.
//                       Where the library was started the process sends its
//                       start when the monitor is loaded, and its end and
//                       the stream's tally when the monitor is unloaded.
//   anything else       as 1: a mistyped value never brings the files back.
//                       It is said in a line with the monitor's closing
//                       lines, so under MONITOR_PRINT_STATS and not by a
//                       process that ends without them.
//
// The functions are hidden: libmonitor.so shows the names it shows without
// the option and no more.

#ifndef TELEMETER_H
#define TELEMETER_H

#ifdef PORTUS_TELEMETER

#include <cstdint>

#define TELEMETER_HIDDEN __attribute__((visibility("hidden")))

// Reads DATALIFE_TELEMETER and, where it chooses the client library, starts
// it for this process with the identity the environment gives and the
// observer kind of DataLife reporting through the library, and sends the
// task's start. For monitorInit(), once, after the real calls are looked up
// and before the hooks work.
TELEMETER_HIDDEN void telemeterStart();

// The task's end, with the numbers of the monitor's task record, and then
// the stream's tally, its last word. For Timer::~Timer(), where the numbers
// are ready, once in a process: no other thread may be in an event call of
// the library then, and in this patch only the start and the end are event
// calls. Nothing where the library was not started. The two times in
// seconds are the timer's own sums; they are sent as whole nanoseconds, a
// time that is negative or no number as 0 and one too large for the field
// as its largest value, which the timer's sums can be after the clock was
// set back during a call. A forked child that ends this way sends its own
// end and tally, in a stream of its own, and no start: the end carries the
// time of the fork. A process that ends by _exit, by a signal or by exec
// does not come here, and its stream stays without a tally.
TELEMETER_HIDDEN void telemeterTaskEnd(uint64_t started_ns, double io_time_s, uint64_t io_busy_time_ns,
                                       double compute_time_s, uint64_t io_calls);

// Whether DATALIFE_TELEMETER chose the client library: the monitor then
// writes no report file. False until telemeterStart() has run.
TELEMETER_HIDDEN bool telemeterOn();

// Whether fd is a descriptor the client library holds. It holds them until
// the process ends, so the program's close() of one is answered as for a
// descriptor that is not open.
TELEMETER_HIDDEN bool telemeterHolds(int fd);

// With the client library chosen, one line on standard error for the
// process's end: whether the library was started, its transport, its counts
// and whether the tally was handed over. After telemeterTaskEnd(), so that
// the counts are the stream's last. Nothing where the files were chosen.
TELEMETER_HIDDEN void telemeterClosingLine();

#endif // PORTUS_TELEMETER

#endif // TELEMETER_H
