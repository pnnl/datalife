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

#define TELEMETER_HIDDEN __attribute__((visibility("hidden")))

// Reads DATALIFE_TELEMETER and, where it chooses the client library, starts
// it for this process with the identity the environment gives and the
// observer kind DataLife. For monitorInit(), once, after the real calls are
// looked up and before the hooks work.
TELEMETER_HIDDEN void telemeterStart();

// Whether DATALIFE_TELEMETER chose the client library: the monitor then
// writes no report file. False until telemeterStart() has run.
TELEMETER_HIDDEN bool telemeterOn();

// Whether fd is a descriptor the client library holds. It holds them until
// the process ends, so the program's close() of one is answered as for a
// descriptor that is not open.
TELEMETER_HIDDEN bool telemeterHolds(int fd);

// With the client library chosen, one line on standard error for the
// process's end: whether the library was started, its transport and its
// counts. Nothing where the files were chosen.
TELEMETER_HIDDEN void telemeterClosingLine();

#endif // PORTUS_TELEMETER

#endif // TELEMETER_H
