// The PORTUS telemeter's client library inside the monitor.
//
// Compiled only in a build with the CMake option PORTUS_TELEMETER, which
// links the client library's static archives into libmonitor.so and defines
// the macro of the same name. Everything the monitor does with that library
// goes through the functions declared here, so that the rest of the monitor
// holds single calls between #ifdef PORTUS_TELEMETER and #endif.
//
// The functions are hidden: libmonitor.so shows the names it shows without
// the option and no more.

#ifndef TELEMETER_H
#define TELEMETER_H

#ifdef PORTUS_TELEMETER

#define TELEMETER_HIDDEN __attribute__((visibility("hidden")))

// The version of the client library's interface that was linked in.
TELEMETER_HIDDEN int telemeterInterfaceVersion();

#endif // PORTUS_TELEMETER

#endif // TELEMETER_H
