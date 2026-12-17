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
//                       Where the library was started the process sends a
//                       file's accesses at each close of a tracked file,
//                       and its end and the stream's tally when the
//                       monitor is unloaded. It sends nothing when the
//                       monitor is loaded: the end carries the time of
//                       the start. So a program that only passes control
//                       on by exec, with no tracked file read or written
//                       and closed, sends nothing and leaves no stream
//                       without a tally.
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
#include <string>

#define TELEMETER_HIDDEN __attribute__((visibility("hidden")))

// Reads DATALIFE_TELEMETER and, where it chooses the client library, starts
// it for this process with the identity the environment gives and the
// observer kind of DataLife reporting through the library. No event is
// sent. For monitorInit(), once, after the real calls are looked up and
// before the hooks work.
TELEMETER_HIDDEN void telemeterStart();

// A close's report: the accesses of one tracked file, sent in the thread
// that closes. A close registers itself in telemeterReportBegin(), before
// anything else, and gives the registration back in telemeterReportEnd():
// the process's end waits for every close that registered before it began,
// and lets none in afterwards. Among the closes one lock of this file's own
// holds from telemeterReportBegin() to telemeterReportEnd(), around the
// reading of the file's numbers and the sends, so that two closes of one
// name in two threads are reported in the order their numbers were read.
// A wait for that lock ends after 100 ms. A send does not block, so the
// lock is held for as long as the monitor's own lock for its numbers takes
// and two sends; the limit is for a thread stopped while it holds it.
//
//   TELEMETER_REPORT  the lock is held: read the numbers, call
//                     telemeterFileAccess() for each direction.
//   TELEMETER_MISSED  nothing is to be sent: the lock was not had in time,
//                     or the process's end has begun.
//   TELEMETER_SKIP    nothing is to be sent and nothing is owed: the library
//                     was not started.
//
// telemeterReportEnd() takes what telemeterReportBegin() gave, and whether
// the close had something to report. A close that had and was not let in
// is counted, before its registration is given back: the process then
// sends no tally, and the telemeter's server says of its stream that its
// loss is unknown. Call it on every way out of the close; it is made for a
// destructor.
//
// Not covered: a close that registers after the process's end has read the
// registrations is not reported, and the tally does not know of it; and a
// close out of a signal's handler that interrupts a report in its own
// thread does not come here at all, since the monitor takes it for its own
// I/O.
enum { TELEMETER_REPORT = 0, TELEMETER_SKIP = 1, TELEMETER_MISSED = 2 };
TELEMETER_HIDDEN int telemeterReportBegin();
TELEMETER_HIDDEN void telemeterReportEnd(int admitted, bool owed);

// What a close asks of the kernel about the file open at fd, through the
// client library's portus_telemeter_file_facts, once: the file's id, its
// size and its allocated bytes, -1 where not had, and which question gave
// them, for the timer's record. counted is what the monitor counts the file
// under: its key from telemeterFileKey(), or the spelled name where the
// open had none; the library makes the id of that set of counts, and never
// one file's id for a set counted by its name. The id is "" where none
// could be made.
TELEMETER_HIDDEN void telemeterFileFacts(int fd, const std::string &counted, std::string &file_id,
                                         int64_t &size_bytes, int64_t &allocated_bytes, const char *&source);

// One direction of a close's report, the schema's FileAccess: the file's
// name as the monitor has it as the path; file_id, from
// telemeterFileFacts(), as the file's id, none where it is ""; the
// monitor's two running totals for the name and direction; the size at the
// close, 0 where it is not known; the time of the close as the last access.
TELEMETER_HIDDEN void telemeterFileAccess(const std::string &name, const std::string &file_id, bool is_read,
                                          uint64_t access_count, uint64_t transferred_bytes, int64_t file_size_bytes,
                                          uint64_t closed_ns);

// For the monitor's fork handler in the child: the lock is free, no close
// is registered and nothing is owed, whatever a thread of the parent was
// doing.
TELEMETER_HIDDEN void telemeterForkChild();

// The task's end, with the numbers of the monitor's task record, and then
// the stream's tally, its last word. For Timer::~Timer(), where the numbers
// are ready, once in a process. It says first that the end has begun, so
// that no close is let in afterwards, and waits for the closes that are
// registered, for 100 ms at most: so no event call is under way when the
// tally is made. Where a close is still registered then, or a close was not
// reported, it sends the end and no tally. Nothing where the library was
// not started. The two times in
// seconds are the timer's own sums; they are sent as whole nanoseconds, a
// time that is negative or no number as 0 and one too large for the field
// as its largest value, which the timer's sums can be after the clock was
// set back during a call. The end carries the timer's start, the moment
// the monitor was loaded into this program, which no event said before it:
// after an exec that is the later program's. A forked child that ends this
// way sends its own end and tally, in a stream of its own: its end carries
// the time of the fork, but for a fork out of a signal's handler that
// interrupted one of the monitor's locks, where the timer is not started
// anew and the end carries the parent's start. A process that ends by
// _exit, by a signal or by exec does not come here: where it had reported
// a file, its stream stays without a tally, and where it had not, it has
// sent nothing.
TELEMETER_HIDDEN void telemeterTaskEnd(uint64_t started_ns, double io_time_s, uint64_t io_busy_time_ns,
                                       double compute_time_s, uint64_t io_calls);

// Whether DATALIFE_TELEMETER chose the client library: the monitor then
// writes no report file. False until telemeterStart() has run.
TELEMETER_HIDDEN bool telemeterOn();

// With the files chosen the monitor tracks no path whose spelling holds
// "tty", to keep away from terminals. With the client library chosen a file
// opened under such a path is tracked where it matches a pattern
// (/tmp/pttyake3qp/a.vcf), and this says of the open descriptor whether it
// is one to leave out all the same: a terminal that was opened under a path
// with those letters.
TELEMETER_HIDDEN bool telemeterTerminalUnderTty(int fd, const char *path);

// The key a tracked file is counted under while the client library is
// chosen: the file's own, from the kernel's answer about the open
// descriptor, and not the name the program spelled. Its device, its inode
// number and, where the kernel gives one, its time of birth, after a zero
// byte, which no name given to open() can hold, so that no spelled name is
// ever such a key. One file under two spellings has one key; two files
// under one spelling have two; a file whose inode number the kernel gave
// again has a key of its own where there is a time of birth to tell the two
// apart. Returns false, and leaves key as it was, where the kernel does not
// answer: the file is then counted under its spelled name, as before.
// regular says whether the descriptor is a regular file.
TELEMETER_HIDDEN bool telemeterFileKey(int fd, std::string &key, bool &regular);

// The same key for what path names now, relative to dirfd as in openat(),
// the last component itself where it is a symbolic link. After a rename it
// says which file the rename moved.
TELEMETER_HIDDEN bool telemeterPathKey(int dirfd, const char *path, std::string &key);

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
