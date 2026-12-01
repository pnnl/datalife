#include "Config.h"
#include "ConnectionPool.h"
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <mutex>
#include <new>
#include <sstream>
#include <stdarg.h>
#include <stdint.h>
#include <stdio_ext.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/mman.h>
#include <unistd.h>
#include <fnmatch.h>
#include <pthread.h>
#include <limits.h>
#include <errno.h>
#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <tuple>
#include <string>
#include <fstream>
#include <iostream>
#include <string>
//#include "ErrorTester.h"
//#include "InputFile.h"
//#include "OutputFile.h"
//#include "LocalFile.h"
#include "RSocketAdapter.h"
#include "Request.h"
#include "ReaderWriterLock.h"
#include "MonitorFile.h"
#include "MonitorFileDescriptor.h"
#include "MonitorFileStream.h"
#include "MonitorPathPolicy.h"
#include "Timer.h"
#include "Trackable.h"
#include "UnixIO.h"
#include "ThreadPool.h"
#include "PriorityThreadPool.h"
#include "Lib.h"
#include "UrlDownload.h"
#include "TrackFile.h"
#ifdef PORTUS_TELEMETER
#include "Telemeter.h"
#endif
#include <cassert>
#include <errno.h>

// #define printf(...) fprintf(stderr, __VA_ARGS__)
#ifdef LIBDEBUG
#define printf(...) fprintf(stderr, __VA_ARGS__)
#else
#define printf(...)
#endif
#define MONITOR_ID "MONITOR"
#define MONITOR_ID_LEN 5 
#define MONITOR_VERSION "0.1"
#define MONITOR_VERSION_LEN 3 //5+3

#define TRACKFILECHANGES 1 // tmp-ly added

class CleanupTrackFile {
public:
  CleanupTrackFile(){}
  ~CleanupTrackFile() {
  auto next_iter = Trackable<int, MonitorFileDescriptor *>::begin();
  auto itered = Trackable<int, MonitorFileDescriptor *>::end();
  while (next_iter != itered) {
    next_iter = Trackable<int, MonitorFileDescriptor *>::next(next_iter);
    if (next_iter == Trackable<int, MonitorFileDescriptor *>::end()) {
      break;
    }
    auto fd_ = next_iter->first;
    auto file_desc = next_iter->second;
    auto file = file_desc->getFile();
    DPRINTF("Lib.cpp: Calling CleanupTrackFile() \n");
    file->close(fd_);
    MonitorFile::removeMonitorFile(file);
    MonitorFileDescriptor::removeMonitorFileDescriptor(fd_);
  }
  }
};

// pthread_atfork handlers. A forked child has only the forking thread, so a
// lock another thread held at fork() stays held in the child, and the child's
// next intercepted call that needs it hangs.
//
// Prepare takes the fd map, registry and trace-stat locks, outermost first as
// the I/O paths nest them (mmap takes a registry under the fd map lock, open
// takes the trace-stat lock under a registry lock). Each is held only for an
// in-memory update, so fork() waits briefly and the child gets them unlocked,
// with the maps they guard intact. vLock and the per-stream locks are held
// across the real I/O call, which can take long, so fork() does not wait for
// them; the child resets them instead.
//
// fork() called from a signal handler can interrupt this thread while it holds
// or is taking a DataLife lock, which only the interrupted code can release.
// Prepare then takes no locks and the child resets nothing, as if these
// handlers were not installed.
//
// Handlers registered before these run inside them: their prepare after ours,
// their parent and child handlers before ours. Their intercepted I/O counts as
// DataLife's own, so it bypasses monitoring and the locks held here.
//
// fork() calls in progress on this thread whose prepare took no locks (more
// than one if a signal handler forks during another fork).
static thread_local unsigned int skippedForks = 0;

static void monitorForkPrepare(void) {
    enterMonitorInternalIO();
    if (heldLocks() != 0) {
        ++skippedForks;
        return;
    }
    fdToFileMapMutex.lock();
    Trackable<FILE *, MonitorFileStream *>::registryLock().writerLock();
    Trackable<std::string, MonitorFile *>::registryLock().writerLock();
    Trackable<int, MonitorFileDescriptor *>::registryLock().writerLock();
    trackFileStatLock().lock();
}

static void monitorForkRelease(void) {
    trackFileStatLock().unlock();
    Trackable<int, MonitorFileDescriptor *>::registryLock().writerUnlock();
    Trackable<std::string, MonitorFile *>::registryLock().writerUnlock();
    Trackable<FILE *, MonitorFileStream *>::registryLock().writerUnlock();
    fdToFileMapMutex.unlock();
}

static void monitorForkParent(void) {
    if (skippedForks != 0) {
        --skippedForks;
    } else {
        monitorForkRelease();
    }
    leaveMonitorInternalIO();
}

// Allocates and frees nothing: a fork() from a signal handler can interrupt
// malloc, leaving this child's heap mid-update. Locks are reinitialized in place
// and the parent's data abandoned rather than freed.
static void monitorForkChild(void) {
    if (skippedForks != 0) {
        --skippedForks;
    } else {
        monitorForkRelease();
        vLock.resetAfterFork();
        for (auto it = Trackable<FILE *, MonitorFileStream *>::begin();
             it != Trackable<FILE *, MonitorFileStream *>::end(); ++it) {
            it->second->getLock()->resetAfterFork();
        }
        new (Loggable::mtx_cout) std::mutex(); // the old one may be held
        if (timer) {
            timer->resetAfterFork();
        }
        trackFileForkChildReset();
    }
#ifdef PORTUS_TELEMETER
    telemeterForkChild(); // also where the resets above were skipped: it takes no lock of the monitor's
#endif
    leaveMonitorInternalIO();
}

void __attribute__((constructor)) monitorInit(void) {
    // // std::cout << "Lip.cpp: " << "monitorInit(void)" << std::endl;
    DPRINTF("Lip.cpp: monitorInit(void)\n");
    // std::cout << "Lib.cpp: monitorInit(void) start" << std::endl;

    std::call_once(log_flag, []() {
        timer = new Timer();
        timer->start();
        Loggable::mtx_cout = new std::mutex();
        // Created before other threads exist, so no fork() can happen while another
        // thread is creating them.
        trackFileInit();
        //InputFile::_time_of_last_read = new std::chrono::time_point<std::chrono::high_resolution_clock>();
        //InputFile::_cache = new Cache(BASECACHENAME, CacheType::base);
        //InputFile::_transferPool = new PriorityThreadPool<std::packaged_task<std::shared_future<Request *>()>>(1,"infile tx pool") ;
        //InputFile::_decompressionPool = new PriorityThreadPool<std::packaged_task<Request*()>>(Config::numClientDecompThreads,"infile comp pool");
        //OutputFile::_transferPool = new PriorityThreadPool<std::function<void()>>(1,"outfile tx pool");
        //OutputFile::_decompressionPool = new ThreadPool<std::function<void()>>(Config::numClientDecompThreads,"outfile comp pool");

        //LocalFile::_cache = new Cache(BASECACHENAME, CacheType::base);
        ConnectionPool::useCnt = new std::unordered_map<std::string, uint64_t>();
        ConnectionPool::consecCnt = new std::unordered_map<std::string, uint64_t>();
        ConnectionPool::stats = new std::unordered_map<std::string, std::pair<double, double>>();

        track_files = new std::unordered_set<std::string>();
        char *temp = getenv("MONITOR_LOCAL_FILES");
        if (temp) {
            std::stringstream files(temp);
            while (!files.eof()) {
                std::string f;
                getline(files, f, ' ');
                DPRINTF("Lib.cpp: %s\n",f.c_str());
                track_files->insert(f);
            }
        }
        
        curlInit;

        unixopen = (unixopen_t)dlsym(RTLD_NEXT, "open");
        unixopen64 = (unixopen_t)dlsym(RTLD_NEXT, "open64");
        unixopenat = (unixopenat_t)dlsym(RTLD_NEXT, "openat");
        unixclose = (unixclose_t)dlsym(RTLD_NEXT, "close");
        unixread = (unixread_t)dlsym(RTLD_NEXT, "read");
        unixwrite = (unixwrite_t)dlsym(RTLD_NEXT, "write");
        unixlseek = (unixlseek_t)dlsym(RTLD_NEXT, "lseek");
        unixlseek64 = (unixlseek64_t)dlsym(RTLD_NEXT, "lseek64");
        // unixlstat = (unixlstat_t)dlsym(RTLD_NEXT, "lstat");
        unixxstat = (unixxstat_t)dlsym(RTLD_NEXT, "__xstat");
        unixxstat64 = (unixxstat64_t)dlsym(RTLD_NEXT, "__xstat64");
        unixlxstat = (unixxstat_t)dlsym(RTLD_NEXT, "__lxstat");
        unixlxstat64 = (unixxstat64_t)dlsym(RTLD_NEXT, "__lxstat64");
        unixfsync = (unixfsync_t)dlsym(RTLD_NEXT, "fsync");
        unixrename = (unixrename_t)dlsym(RTLD_NEXT, "rename");
        unixrenameat = (unixrenameat_t)dlsym(RTLD_NEXT, "renameat");
        unixrenameat2 = (unixrenameat2_t)dlsym(RTLD_NEXT, "renameat2");
        unixfopen = (unixfopen_t)dlsym(RTLD_NEXT, "fopen");
        unixfopen64 = (unixfopen_t)dlsym(RTLD_NEXT, "fopen64");
        unixfdopen = (unixfdopen_t)dlsym(RTLD_NEXT, "fdopen");
        unixfclose = (unixfclose_t)dlsym(RTLD_NEXT, "fclose");
        unixfread = (unixfread_t)dlsym(RTLD_NEXT, "fread");
        unixfwrite = (unixfwrite_t)dlsym(RTLD_NEXT, "fwrite");
        unixftell = (unixftell_t)dlsym(RTLD_NEXT, "ftell");
        // unixfstat = (unixfstat_t)dlsym(RTLD_NEXT, "fstat");
        unixfseek = (unixfseek_t)dlsym(RTLD_NEXT, "fseek");
        unixfseeko = (unixfseeko_t)dlsym(RTLD_NEXT, "fseeko");
        unixfseeko64 = (unixfseeko64_t)dlsym(RTLD_NEXT, "fseeko64");
        unixrewind = (unixrewind_t)dlsym(RTLD_NEXT, "rewind");
        unixfgetc = (unixfgetc_t)dlsym(RTLD_NEXT, "fgetc");
        unixfgets = (unixfgets_t)dlsym(RTLD_NEXT, "fgets");
        unixfread_unlocked = (unixfread_t)dlsym(RTLD_NEXT, "fread_unlocked");
        unixfgets_unlocked = (unixfgets_t)dlsym(RTLD_NEXT, "fgets_unlocked");
        unix__fgets_chk = (unixfgets_chk_t)dlsym(RTLD_NEXT, "__fgets_chk");
        unix__fgets_unlocked_chk = (unixfgets_chk_t)dlsym(RTLD_NEXT, "__fgets_unlocked_chk");
        unixfputc = (unixfputc_t)dlsym(RTLD_NEXT, "fputc");
        unixfputs = (unixfputs_t)dlsym(RTLD_NEXT, "fputs");
        unixflockfile = (unixflockfile_t)dlsym(RTLD_NEXT, "flockfile");
        unixftrylockfile = (unixftrylockfile_t)dlsym(RTLD_NEXT, "ftrylockfile");
        unixfunlockfile = (unixfunlockfile_t)dlsym(RTLD_NEXT, "funlockfile");
        unixfflush = (unixfflush_t)dlsym(RTLD_NEXT, "fflush");
        unixfeof = (unixfeof_t)dlsym(RTLD_NEXT, "feof");
        unix__uflow = (unixuflow_t)dlsym(RTLD_NEXT, "__uflow");
        unix__underflow = (unixuflow_t)dlsym(RTLD_NEXT, "__underflow");
        unix__overflow = (unixoverflow_t)dlsym(RTLD_NEXT, "__overflow");
        unixreadv = (unixreadv_t)dlsym(RTLD_NEXT, "readv");
        unixwritev = (unixwritev_t)dlsym(RTLD_NEXT, "writev");
        unixexit = (unixexit_t)dlsym(RTLD_NEXT, "exit");
        unix_exit = (unix_exit_t)dlsym(RTLD_NEXT, "_exit");
        unix_Exit = (unix_Exit_t)dlsym(RTLD_NEXT, "_Exit");
        unix_exit_group = (unix_exit_group_t)dlsym(RTLD_NEXT, "exit_group");
        unix_vfprintf = (unix_vfprintf_t)dlsym(RTLD_NEXT, "vfprintf");
        unixmmap = (mmap_t)dlsym(RTLD_NEXT, "mmap");
        // // Below added for HDF5 POSIX I/O
        unixpread = (pread_t)dlsym(RTLD_NEXT, "pread");
        unixpwrite = (pwrite_t)dlsym(RTLD_NEXT, "pwrite");
        unixpread64 = (pread64_t)dlsym(RTLD_NEXT, "pread64");
        unixpwrite64 = (pwrite64_t)dlsym(RTLD_NEXT, "pwrite64");

        // Keep a forked child from hanging on a lock another thread held at
        // fork(), and from reporting the parent's I/O as its own. Registered
        // after the pointers above: I/O from other fork handlers takes the
        // internal-I/O bypasses, and some of them call these pointers.
        pthread_atfork(monitorForkPrepare, monitorForkParent, monitorForkChild);

#ifdef PORTUS_TELEMETER
        // After the pointers and the fork handlers above, and before the hooks
        // work: the client library's own close() while it starts is the hook below.
        telemeterStart();
#endif

        //enable if running into issues with an application that launches child shells
        bool unsetLib = getenv("MONITOR_UNSET_LIB") ? atoi(getenv("MONITOR_UNSET_LIB")) : 0;
        if (unsetLib){
            unsetenv("LD_PRELOAD");
        }


        timer->end(Timer::MetricType::monitor, Timer::Metric::constructor);
        //*InputFile::_time_of_last_read = std::chrono::high_resolution_clock::now();
    });
    init = true;
}

void __attribute__((destructor)) monitorCleanup(void) {
    // Removed the manual destructor call.
    // static CleanupTrackFile cleanup;

    DPRINTF("Lib.cpp: monitorCleanup(void)\n");

    timer->start();
    init = false; //set to false because we can't ensure our static members have not already been deleted.

    curlEnd(Config::curlOnStartup);
    curlDestroy;

    if (Config::printStats) {
        std::cerr << "[MONITOR] " << "Exiting Client" << std::endl;
        if (ConnectionPool::useCnt->size() > 0) {
            for (auto conUse : *ConnectionPool::useCnt) {
                std::cerr << "[MONITOR] connection: " << conUse.first << " num_tx: " << conUse.second << " amount: " << (*ConnectionPool::stats)[conUse.first].first << " B time: " << (*ConnectionPool::stats)[conUse.first].second << " s avg BW: " << ((*ConnectionPool::stats)[conUse.first].first / (*ConnectionPool::stats)[conUse.first].second) / 1000000 << "MB/s" << std::endl;
            }
        }
        delete track_files;
        delete ConnectionPool::useCnt;
        delete ConnectionPool::consecCnt;
        delete ConnectionPool::stats;
    }

    timer->end(Timer::MetricType::monitor, Timer::Metric::destructor);

    timer->start();
    FileCacheRegister::closeFileCacheRegister();
    ConnectionPool::removeAllConnectionPools();
    Connection::closeAllConnections();
    timer->end(Timer::MetricType::monitor, Timer::Metric::destructor);

    delete timer;
#ifdef PORTUS_TELEMETER
    // Behind the task's end and the tally, which the timer's destructor sends.
    if (Config::printStats) {
        telemeterClosingLine();
    }
#endif
}

std::string getFileNameFromFd(int fd) {
    std::lock_guard<CountedMutex> lock(fdToFileMapMutex);
    auto it = fdToFileMap.find(fd);
    if (it != fdToFileMap.end()) {
        return it->second;
    }
    return "";
}



int trackFileOpen(std::string name, std::string metaName, MonitorFile::Type type, const char *pathname, int flags, int mode) {
    DPRINTF("Lib.cpp: trackfileOpen: %s %s %u\n", name.c_str(), metaName.c_str(), type);


  auto fd = (*unixopen64)(name.c_str(), flags, mode);
#ifdef PORTUS_TELEMETER
  // The descriptor 0 is a file's like any other: a program that closed its
  // standard input gets it from its next open. Tracked with the client
  // library chosen; the monitor's files keep their older rule.
  if (fd > 0 || (fd == 0 && telemeterOn())) {
#else
  if (fd > 0) {
#endif

    MonitorFile *file = MonitorFile::addNewMonitorFile(type, name, name, fd, true);
    if (file) {
        bool descriptorAdded = MonitorFileDescriptor::addMonitorFileDescriptor(fd, file, file->newFilePosIndex());
        if (descriptorAdded) {
            file->open();
            DPRINTF("Lib.cpp: trackFileOpen() add new file success: %s , fd = %d\n", pathname, fd);
        } else {
            DPRINTF("Lib.cpp: trackFileOpen() Failed to add monitor file descriptor for file: %s, fd = %d\n", pathname, fd);
            // // Optionally clean up the `MonitorFile` object if the descriptor addition fails
            // MonitorFile::removeMonitorFile(file);
            // close(fd);
            // fd = -1; // Indicate failure
        }
    } 

  } else {
    DPRINTF("Lib.cpp: fd value %d\n", fd);
    DPRINTF("Lib.cpp: Error opening file: %s flag: %d mode: %d \n", strerror(errno), flags, mode);
  }
  return fd;
}

/*Posix******************************************************************************************************/

int monitorOpen(std::string name, std::string metaName, MonitorFile::Type type, const char *pathname, int flags, int mode) {
  auto fd = (*unixopen64)(metaName.c_str(), O_RDONLY, 0);
  MonitorFile *file = MonitorFile::addNewMonitorFile(type, name, metaName, fd);
  if (file) {
    // MonitorFileDescriptor::addMonitorFileDescriptor(fd, file, file->newFilePosIndex());
    bool descriptorAdded = MonitorFileDescriptor::addMonitorFileDescriptor(fd, file, file->newFilePosIndex());
    if (descriptorAdded) {
        file->open();
        DPRINTF("Lib.cpp: monitorOpen add new file success: %s , fd = %d\n", pathname, fd);
    } else {
        DPRINTF("Lib.cpp: monitorOpen() Failed to add monitor file descriptor for file: %s, fd = %d\n", pathname, fd);
        // Optionally clean up the `MonitorFile` object if the descriptor addition fails
        MonitorFile::removeMonitorFile(file);
        close(fd);
        fd = -1; // Indicate failure
    }
  } else if(fd != -1) {
    DPRINTF("Lib.cpp: monitorOpen add new monitor file failed: %s %s %d\n", name.c_str(), metaName.c_str(), fd);
    (*unixclose)(fd);
    fd = -1;
  }
  return fd;
}

// Whether open() and its variants take a mode argument with these flags.
static inline bool openNeedsMode(int flags) {
    return (flags & O_CREAT)
#ifdef O_TMPFILE
        || ((flags & O_TMPFILE) == O_TMPFILE)
#endif
    ;
}

int open(const char *pathname, int flags, ...) {
    DPRINTF("Lib.cpp: Open %s: \n", pathname);

    int mode = 0;
    if (openNeedsMode(flags)) {
        va_list arg;
        va_start(arg, flags);
        mode = va_arg(arg, int);
        va_end(arg);
    }

    if (isMonitorInternalIO() || isMonitorOwnedPath(pathname, Config::dataLifeOutputPath)) {
        return (*unixopen)(pathname, flags, mode);
    }

    Timer::Metric metric = (flags & O_WRONLY || flags & O_RDWR) ? Timer::Metric::out_open : Timer::Metric::in_open;

    // Check if the file matches any pattern
    for (auto pattern : patterns) {
        if (fnmatch(pattern.c_str(), get_basename(pathname), 0) == 0) {
            DPRINTF("Lib.cpp: open() Firing off trackFileOpen for %s\n", pathname);
            int fd = outerWrapper("open", pathname, metric, trackFileOpen, unixopen, pathname, flags, mode);


            if (fd >= 0) {
                // Track the fd and pathname
                std::lock_guard<CountedMutex> lock(fdToFileMapMutex);
                fdToFileMap[fd] = std::string(pathname);
            } else {
                DPRINTF("Lib.cpp: trackFileOpen failed for %s\n", pathname);
            }
            return fd;
        }
    }

    // If no pattern matched, fallback to monitorOpen
    DPRINTF("Lib.cpp: open() Firing off monitorOpen for %s\n", pathname);
    int fd = outerWrapper("open", pathname, metric, monitorOpen, unixopen, pathname, flags, mode);

    if (fd >= 0) {
        // Track the fd and pathname
        std::lock_guard<CountedMutex> lock(fdToFileMapMutex);
        fdToFileMap[fd] = std::string(pathname);
    } else {
        DPRINTF("Lib.cpp: monitorOpen failed for %s\n", pathname);
    }

    return fd;
}

int open64(const char *pathname, int flags, ...) {
    DPRINTF("Lib.cpp: Open64 %s: \n", pathname);

    int mode = 0;
    if (openNeedsMode(flags)) {
        va_list arg;
        va_start(arg, flags);
        mode = va_arg(arg, int);
        va_end(arg);
    }

    if (isMonitorInternalIO() || isMonitorOwnedPath(pathname, Config::dataLifeOutputPath)) {
        return (*unixopen64)(pathname, flags, mode);
    }

    Timer::Metric metric = (flags & O_WRONLY || flags & O_RDWR) ? Timer::Metric::out_open : Timer::Metric::in_open;

    // Check if the file matches any pattern
    for (auto pattern : patterns) {
        if (fnmatch(pattern.c_str(), get_basename(pathname), 0) == 0) {
            int fd = outerWrapper("open64", pathname, metric, trackFileOpen, unixopen64, pathname, flags, mode);

            if (fd >= 0) {
                // Track the fd and pathname
                std::lock_guard<CountedMutex> lock(fdToFileMapMutex);
                fdToFileMap[fd] = std::string(pathname);
            } else {
                DPRINTF("Lib.cpp: trackFileOpen failed for %s\n", pathname);
            }
            return fd;
        }
    }

    // If no pattern matched, fallback to monitorOpen
    DPRINTF("Lib.cpp: open64() Firing off monitorOpen for %s\n", pathname);
    int fd = outerWrapper("open64", pathname, metric, monitorOpen, unixopen64, pathname, flags, mode);

    if (fd >= 0) {
        // Track the fd and pathname
        std::lock_guard<CountedMutex> lock(fdToFileMapMutex);
        fdToFileMap[fd] = std::string(pathname);
    } else {
        DPRINTF("Lib.cpp: monitorOpen failed for %s\n", pathname);
    }

    return fd;
}


int monitorOpenat(std::string name, std::string metaName, MonitorFile::Type type,
		int dirfd, const char *pathname, int flags, int mode) {
  return (*unixopenat)(dirfd, name.c_str(), flags, mode);
}

int trackFileOpenat(std::string name, std::string metaName, MonitorFile::Type type, 
		    int dirfd, const char *pathname, int flags, int mode) {
  DPRINTF("Lib.cpp: trackfileOpenat: %s %s %u\n", name.c_str(), metaName.c_str(), type);
  auto fd = (*unixopenat)(dirfd, name.c_str(), flags, mode);
#ifdef PORTUS_TELEMETER
  if (fd > 0 || (fd == 0 && telemeterOn())) { // as in trackFileOpen()
#else
  if (fd > 0) {  
#endif
    MonitorFile *file = MonitorFile::addNewMonitorFile(type, name, name, fd, true);
    if (file) {
      MonitorFileDescriptor::addMonitorFileDescriptor(fd, file, file->newFilePosIndex());
      DPRINTF("Lib.cpp: trackFileOpen add new  file success: %s , fd = %d\n", pathname, fd);
    } 
  } else {
    DPRINTF("Lib.cpp: fd value %d\n", fd);
  }
  return fd;
}

static int openatImpl(int dirfd, const char *pathname, int flags, int mode) {
  if (isMonitorInternalIO() || isMonitorOwnedPathAt(dirfd, pathname, Config::dataLifeOutputPath)) {
    return (*unixopenat)(dirfd, pathname, flags, mode);
  }
  
  Timer::Metric metric = (flags & O_WRONLY || flags & O_RDWR) ? 
    Timer::Metric::out_open : Timer::Metric::in_open;

  DPRINTF("Lib.cpp: Openat %s: \n", pathname);
  for (auto pattern: patterns) {
    auto ret_val = fnmatch(pattern.c_str(), get_basename(pathname), 0);
    if (ret_val == 0) {
      DPRINTF("Lib.cpp: Firing off trackfileopen for %s \n ", pathname);

      return outerWrapper("openat", pathname, metric, trackFileOpenat, unixopenat, 
			  dirfd, pathname, flags, mode);
    }
  }

  return outerWrapper("openat", pathname, metric, monitorOpenat, unixopenat, dirfd, 
		      pathname, flags, mode);
}

int openat(int dirfd, const char *pathname, int flags, ...) {
  int mode = 0;
  if (openNeedsMode(flags)) {
    va_list arg;
    va_start(arg, flags);
    mode = va_arg(arg, int);
    va_end(arg);
  }
  return openatImpl(dirfd, pathname, flags, mode);
}

// What programs built with _FILE_OFFSET_BITS=64 call for openat(). The real one
// is openat() with O_LARGEFILE, which is 0 or implied wherever off_t has 64 bits.
int openat64(int dirfd, const char *pathname, int flags, ...) {
  int mode = 0;
  if (openNeedsMode(flags)) {
    va_list arg;
    va_start(arg, flags);
    mode = va_arg(arg, int);
    va_end(arg);
  }
  return openatImpl(dirfd, pathname, flags | O_LARGEFILE, mode);
}

int monitorClose(MonitorFile *file, unsigned int fp, int fd) {
    DPRINTF("Lib.cpp: In monitor close for fd %d\n", fd);
#ifdef TRACKFILECHANGES
    if (file->traced()) {
        file->close(fd);
        DPRINTF("Lib.cpp: Successfully closed a file with fd %d\n", fd);
    }
#endif
    

    MonitorFile::removeMonitorFile(file);
    MonitorFileDescriptor::removeMonitorFileDescriptor(fd);
    return (*unixclose)(fd);
}

int close(int fd) {
    DPRINTF("Lib.cpp: Trying to close file with fd %d\n", fd);
#ifdef PORTUS_TELEMETER
    // The client library holds its descriptors until the process ends: to the
    // program they are not open. Before the monitor's tables are touched.
    if (telemeterHolds(fd)) {
        errno = EBADF;
        return -1;
    }
#endif
    // DataLife's own I/O can run inside the fork handlers, which hold the fd
    // map and registry locks; outerWrapper passes it straight to libc.
    if (isMonitorInternalIO()) {
        return outerWrapper("close", fd, Timer::Metric::close, monitorClose, unixclose, fd);
    }
    {
        std::lock_guard<CountedMutex> lock(fdToFileMapMutex);
        fdToFileMap.erase(fd);
    }

    MonitorFile *file = nullptr;
    unsigned int pos = 0;

    if (MonitorFileDescriptor::lookupMonitorFileDescriptor(fd, file, pos)) {
        DPRINTF("Lib.cpp: MonitorFile found for fd %d.\n", fd);
    } else {
        DPRINTF("Lib.cpp: No MonitorFile found for fd %d.\n", fd);
    }
    
    return outerWrapper("close", fd, Timer::Metric::close, monitorClose, unixclose, fd);

}


#ifdef TRACKRESOURCE
void exit(int status) {
  DPRINTF("Lib.cpp: Calling exit \n");
  auto iter = Trackable<int, MonitorFileDescriptor *>::begin();
  while (true) {
    auto next_iter = Trackable<int, MonitorFileDescriptor *>::next(iter);
    if (next_iter == Trackable<int, MonitorFileDescriptor *>::end()) {
      break;
    }
    auto fd_ = next_iter->first;
    auto file_desc = next_iter->second;
    auto file = file_desc->getFile();
    file->close(fd_);
    iter = next_iter;
  }
  (*unixexit)(status);
  // return outerWrapper("exit", fd, Timer::Metric::close, monitorClose, unixclose, fd);
}

void _exit(int status) {
  DPRINTF("Lib.cpp: Calling _exit \n");
  (*unix_exit)(status);
}

void _Exit(int status) {
  DPRINTF("Lib.cpp: Calling _Exit \n");
  (*unix_Exit)(status);
}

void exit_group(int status) {
  DPRINTF("Lib.cpp: Calling exit_group \n");
  (*unix_exit_group)(status);
}
#endif

/* Renames ***************************************************************************************************/

// After a rename succeeded. Names are compared as the program spells them, like
// everywhere else: a file opened as "tmp/x" is not found as "./tmp/x".
#ifdef PORTUS_TELEMETER
// With the option, the directories the names are relative to, as in renameat().
static void followRename(const char *oldpath, const char *newpath, bool exchange, int olddirfd = AT_FDCWD,
                         int newdirfd = AT_FDCWD) {
#else
static void followRename(const char *oldpath, const char *newpath, bool exchange) {
#endif
    if (!init || isMonitorInternalIO() || !oldpath || !newpath) {
        return;
    }
    int saved_errno = errno; // the rename succeeded: nothing here may change it
    const std::string from(oldpath);
    const std::string to(newpath);
    if (from == to) {
#ifdef PORTUS_TELEMETER
        if (olddirfd != newdirfd) {
            // One spelling in two directories: a file may have moved, and is
            // shown under that spelling.
            trackFileRenamedAt(olddirfd, from, newdirfd, to, exchange);
        }
#endif
        errno = saved_errno;
        return;
    }
    // Two files that swap names keep their records: the swap is only noted.
#ifdef PORTUS_TELEMETER
    bool followed = trackFileRenamedAt(olddirfd, from, newdirfd, to, exchange);
#else
    bool followed = !exchange && trackFileRenamed(from, to);
#endif
    if (followed) {
        // mmap() finds the file of a descriptor by its name.
        std::lock_guard<CountedMutex> lock(fdToFileMapMutex);
        for (auto &entry : fdToFileMap) {
            if (entry.second == from) {
                entry.second = to;
            }
        }
    }
    if (followed || MonitorFile::matchesPatterns(from) || MonitorFile::matchesPatterns(to)) {
        Timer::recordRename(from, to, followed);
    }
    errno = saved_errno;
}

extern "C" {

int rename(const char *oldpath, const char *newpath) ADD_THROW {
    unixrename_t real = unixrename ? unixrename : (unixrename_t)dlsym(RTLD_NEXT, "rename");
    int ret = (*real)(oldpath, newpath);
    if (ret == 0) {
        followRename(oldpath, newpath, false);
    }
    return ret;
}

int renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath) ADD_THROW {
    unixrenameat_t real = unixrenameat ? unixrenameat : (unixrenameat_t)dlsym(RTLD_NEXT, "renameat");
    int ret = (*real)(olddirfd, oldpath, newdirfd, newpath);
    if (ret == 0) {
#ifdef PORTUS_TELEMETER
        followRename(oldpath, newpath, false, olddirfd, newdirfd);
#else
        followRename(oldpath, newpath, false);
#endif
    }
    return ret;
}

// What mv calls. In glibc since 2.28: a program that calls it runs with a C
// library that has it.
int renameat2(int olddirfd, const char *oldpath, int newdirfd, const char *newpath, unsigned int flags) ADD_THROW {
    unixrenameat2_t real = unixrenameat2 ? unixrenameat2 : (unixrenameat2_t)dlsym(RTLD_NEXT, "renameat2");
    if (!real) {
        errno = ENOSYS;
        return -1;
    }
    int ret = (*real)(olddirfd, oldpath, newdirfd, newpath, flags);
    if (ret == 0) {
#ifdef RENAME_EXCHANGE
        const bool exchange = (flags & RENAME_EXCHANGE) != 0;
#else
        const bool exchange = (flags & 2) != 0;
#endif
#ifdef PORTUS_TELEMETER
        followRename(oldpath, newpath, exchange, olddirfd, newdirfd);
#else
        followRename(oldpath, newpath, exchange);
#endif
    }
    return ret;
}

} // extern "C"

// vLock around one call on a monitored file: shared for read and lseek, exclusive
// for write. Regular files only: a read on a FIFO can block until another thread
// writes to it.
class MonitoredIOLock {
  public:
    MonitoredIOLock(MonitorFile *file, bool exclusive) : _exclusive(exclusive), _locked(file->regularFile()) {
        if (!_locked) {
            return;
        }
        if (_exclusive) {
            vLock.writerLock();
        } else {
            vLock.readerLock();
        }
    }

    ~MonitoredIOLock() {
        if (!_locked) {
            return;
        }
        if (_exclusive) {
            vLock.writerUnlock();
        } else {
            vLock.readerUnlock();
        }
    }

    MonitoredIOLock(const MonitoredIOLock &) = delete;
    MonitoredIOLock &operator=(const MonitoredIOLock &) = delete;

  private:
    bool _exclusive;
    bool _locked;
};

ssize_t monitorRead(MonitorFile *file, unsigned int fp, int fd, void *buf, size_t count) {
  DPRINTF("Lib.cpp: In Monitor read\n");
  MonitoredIOLock lock(file, false);
  ssize_t ret = file->read(fd, buf, count, fp);
  timer->addAmt(Timer::MetricType::monitor, Timer::Metric::read, ret);
  return ret;
}

ssize_t read(int fd, void *buf, size_t count) {
    DPRINTF("Lib.cpp: Invoking read fd: %d count: %u\n", fd, count);
    return outerWrapper("read", fd, Timer::Metric::read, monitorRead, unixread, fd, buf, count);
}

ssize_t monitorWrite(MonitorFile *file, unsigned int fp, int fd, const void *buf, size_t count) {
    DPRINTF("Lib.cpp: In Monitor write\n");
    MonitoredIOLock lock(file, true);
    // auto ret = file->write(buf, count, fp);
    // Pass -1 for offset to indicate positional write
    auto ret = file->write(fd, buf, count, fp, -1);
    timer->addAmt(Timer::MetricType::monitor, Timer::Metric::write, ret);
    DPRINTF("Lib.cpp: Returning from Monitor write\n");
    return ret;
}

ssize_t write(int fd, const void *buf, size_t count) {
    DPRINTF("Lib.cpp: Invoking write fd: %d count: %u\n", fd, count);
    return outerWrapper("write", fd, Timer::Metric::write, monitorWrite, unixwrite, fd, buf, count);
}

template <typename T>
T monitorLseek(MonitorFile *file, unsigned int fp, int fd, T offset, int whence) {
    MonitoredIOLock lock(file, false);
    return (T)file->seek(fd, offset, whence, fp);
}

off_t lseek(int fd, off_t offset, int whence) ADD_THROW {
    return outerWrapper("lseek", fd, Timer::Metric::seek, monitorLseek<off_t>, unixlseek, fd, offset, whence);
}

off64_t lseek64(int fd, off64_t offset, int whence) ADD_THROW {
    return outerWrapper("lseek64", fd, Timer::Metric::seek, monitorLseek<off64_t>, unixlseek64, fd, offset, whence);
}

thread_local unixxstat_t whichStat = NULL;
int innerStat(int version, const char *filename, struct stat *buf) { return whichStat(version, filename, buf); }

thread_local unixxstat64_t whichStat64 = NULL;
int innerStat(int version, const char *filename, struct stat64 *buf) { return whichStat64(version, filename, buf); }

// thread_local unixlstat_t whichLstat = NULL;
// thread_local unixfstat_t whichFstat = NULL;

template <typename T>
int monitorStat(std::string name, std::string metaName, MonitorFile::Type type, int version, const char *filename, T *buf) {
//   auto ret = innerStat(_STAT_VER, metaName.c_str(), buf);
  #ifdef _STAT_VER
    auto ret = innerStat(_STAT_VER, metaName.c_str(), buf);
  #else
    auto ret = innerStat(version, metaName.c_str(), buf);
  #endif

  MonitorFile *file = MonitorFile::lookUpMonitorFile(filename);
  if (file)
    buf->st_size = (off_t)file->fileSize();
  else {
    if(type == MonitorFile::Type::TrackLocal) {
      return ret;
    }

    int fd = (*unixopen)(metaName.c_str(), O_RDONLY, 0);
    /*if(type == MonitorFile::Type::Input) {
      InputFile tempFile(name, metaName, fd, false);
      buf->st_size = tempFile.fileSize();
    }
    else if(type == MonitorFile::Type::Local) {
      int urlSize = supportedUrlType(name) ? sizeUrlPath(name) : -1;
      if(urlSize > -1) {
	if(Config::downloadForSize)
	  buf->st_size = urlSize;
	else if(urlSize == 0)
	  buf->st_size = 1;
      }
      else {
	LocalFile tempFile(name, metaName, fd, false);
	buf->st_size = tempFile.fileSize();
      }
    }*/

    (*unixclose)(fd);
  }
  return ret;
}

int __xstat(int version, const char *filename, struct stat *buf) ADD_THROW {
    whichStat = unixxstat;
    return outerWrapper("__xstat", filename, Timer::Metric::stat, monitorStat<struct stat>, unixxstat, version, filename, buf);
}

int __xstat64(int version, const char *filename, struct stat64 *buf) ADD_THROW {
    whichStat64 = unixxstat64;
    return outerWrapper("__xstat64", filename, Timer::Metric::stat, monitorStat<struct stat64>, unixxstat64, version, filename, buf);
}

int __lxstat(int version, const char *filename, struct stat *buf) ADD_THROW {
    whichStat = unixxstat;
    return outerWrapper("__lxstat", filename, Timer::Metric::stat, monitorStat<struct stat>, unixlxstat, version, filename, buf);
}

int __lxstat64(int version, const char *filename, struct stat64 *buf) ADD_THROW {
    whichStat64 = unixlxstat64;
    return outerWrapper("__lxstat64", filename, Timer::Metric::stat, monitorStat<struct stat64>, unixlxstat64, version, filename, buf);
}

int monitorFsync(MonitorFile *file, unsigned int fp, int fd) {
    // Monitored files are local files: the caller relies on its data being on disk.
    return (*unixfsync)(fd);
}

int fsync(int fd) {
    return outerWrapper("fsync", fd, Timer::Metric::stat, monitorFsync, unixfsync, fd);
}

// readv and writev on a monitored file make the real call, so the transfer stays
// one atomic call that can return short, then record its bytes as one read or
// write ending at the descriptor's new offset.
static void trackVector(MonitorFile *file, unsigned int fp, int fd, ssize_t bytes, bool isRead) {
    off_t pos = (*unixlseek)(fd, 0, SEEK_CUR);
    if (pos < 0) {
        pos = file->filePos(fp) + bytes; // not seekable (a FIFO): advance as read() does
    }
    file->setFilePos(fp, pos);
    if (auto *trackFile = dynamic_cast<TrackFile *>(file)) {
        if (isRead) {
            trackFile->trackRead(bytes, fp, pos);
        } else {
            trackFile->trackWrite(bytes, fp, pos);
        }
    }
}

ssize_t monitorReadv(MonitorFile *file, unsigned int fp, int fd, const struct iovec *iov, int iovcnt) {
    MonitoredIOLock lock(file, false);
    ssize_t ret = (*unixreadv)(fd, iov, iovcnt);
    if (ret > 0) {
        trackVector(file, fp, fd, ret, true);
        timer->addAmt(Timer::MetricType::monitor, Timer::Metric::readv, ret);
    }
    return ret;
}

ssize_t readv(int fd, const struct iovec *iov, int iovcnt) {
    return outerWrapper("readv", fd, Timer::Metric::readv, monitorReadv, unixreadv, fd, iov, iovcnt);
}

ssize_t monitorWritev(MonitorFile *file, unsigned int fp, int fd, const struct iovec *iov, int iovcnt) {
    MonitoredIOLock lock(file, true);
    ssize_t ret = (*unixwritev)(fd, iov, iovcnt);
    if (ret > 0) {
        trackVector(file, fp, fd, ret, false);
        timer->addAmt(Timer::MetricType::monitor, Timer::Metric::writev, ret);
    }
    return ret;
}

ssize_t writev(int fd, const struct iovec *iov, int iovcnt) {
    return outerWrapper("writev", fd, Timer::Metric::writev, monitorWritev, unixwritev, fd, iov, iovcnt);
}

/*Streaming**************************************************************************************************/

FILE *trackFileFopen(std::string name, std::string metaName, MonitorFile::Type type, const char *__restrict fileName, const char *__restrict modes) {
  // DPRINTF("Lib.cpp: trackFileFopen: %s %s %u\n", name.c_str(), metaName.c_str(), type);
  DPRINTF("Lib.cpp: in trackFileFopen\n");
  FILE *fp = (*unixfopen)(name.c_str(), modes);
  if (fp) {
    int fd = fileno(fp);
    MonitorFile *file = MonitorFile::addNewMonitorFile(type, name, metaName, fd);
    if (file) {
      MonitorFileDescriptor::addMonitorFileDescriptor(fd, file, file->newFilePosIndex());
      MonitorFileStream::addStream(fp, fd);
      DPRINTF("Lib.cpp: trackFileOpen add new  file success: %s , fd = %d\n", fileName, fd);
    }
  }
  return fp;
}

FILE *monitorFopen(std::string name, std::string metaName, MonitorFile::Type type, const char *__restrict fileName, const char *__restrict modes) {
  DPRINTF("Lib.cpp: monitorFOpen: %s %s %u\n", name.c_str(), metaName.c_str(), type);
    char m = 'r';
    FILE *fp = (*unixfopen)(fileName, &m);
    if (fp) {
        int fd = fileno(fp);
        MonitorFile *file = MonitorFile::addNewMonitorFile(type, name, metaName, fd);
        if (file) {
            MonitorFileDescriptor::addMonitorFileDescriptor(fd, file, file->newFilePosIndex());
            MonitorFileStream::addStream(fp, fd);
        }
    }
    return fp;
}

FILE *fopen(const char *__restrict fileName, const char *__restrict modes) {
  DPRINTF("Lib.cpp: Calling fopen on %s \n", fileName);  
  if (isMonitorInternalIO() || isMonitorOwnedPath(fileName, Config::dataLifeOutputPath)) {
    return (*unixfopen)(fileName, modes);
  }
  Timer::Metric metric = (modes[0] == 'r') ? Timer::Metric::in_fopen : Timer::Metric::out_fopen;

  for (auto pattern: patterns) {
    auto ret_val = fnmatch(pattern.c_str(), get_basename(fileName), 0);
    if (ret_val == 0) {

      return outerWrapper("fopen", fileName, metric, trackFileFopen, unixfopen, 
			  fileName, modes);
    }
  }
 
  return outerWrapper("fopen", fileName, metric, monitorFopen, unixfopen, fileName, modes);
}

FILE *fopen64(const char *__restrict fileName, const char *__restrict modes) {
  DPRINTF("Lib.cpp: Calling fopen64 on %s \n", fileName);  
  if (isMonitorInternalIO() || isMonitorOwnedPath(fileName, Config::dataLifeOutputPath)) {
    return (*unixfopen64)(fileName, modes);
  }
  Timer::Metric metric = (modes[0] == 'r') ? Timer::Metric::in_fopen : Timer::Metric::out_fopen;

  for (auto pattern: patterns) {
    auto ret_val = fnmatch(pattern.c_str(), get_basename(fileName), 0);
    if (ret_val == 0 
    // && (strstr(fileName, "_r_stat") || strstr(fileName, "_w_stat") || strstr(fileName, "_trace_stat"))
    ) {
      DPRINTF("Lib.cpp: fopen64() Found pattern [%s] \n", pattern.c_str());
      return outerWrapper("fopen64", fileName, metric, trackFileFopen, unixfopen64, 
			  fileName, modes);
    }
  }  

    return outerWrapper("fopen64", fileName, metric, monitorFopen, unixfopen64, fileName, modes);
}

// A stream on a descriptor the program opened itself, as bowtie2 does for its
// reads: open(), then fdopen(). On a monitored descriptor the stream is monitored
// like one from fopen(), and fclose() closes the file.
FILE *monitorFdopen(MonitorFile *file, unsigned int pos, int fd, const char *modes) {
    FILE *fp = (*unixfdopen)(fd, modes);
    if (fp) {
        MonitorFileStream::addStream(fp, fd);
        // An appending stream starts at the end of the file.
        int saved_errno = errno;
        long start = (*unixftell)(fp);
        errno = saved_errno;
        if (start >= 0) {
            file->setFilePos(pos, start);
        }
    }
    return fp;
}

FILE *fdopen(int fd, const char *modes) {
    Timer::Metric metric = (modes && modes[0] == 'r') ? Timer::Metric::in_fopen : Timer::Metric::out_fopen;
    return outerWrapper("fdopen", fd, metric, monitorFdopen, unixfdopen, fd, modes);
}

// What the program has done in a stream's buffer: the bytes it took since the
// buffer was last filled, or put since it was last flushed. glibc's
// getc_unlocked(), putc_unlocked() and the other unlocked character calls are
// macros that work in the buffer and call libc only to refill or flush it
// (__uflow(), __underflow() and __overflow() below), so no wrapper sees these
// bytes pass. The FILE members read here are the ones those macros use.
struct StreamBuffer {
    bool writing;
    long bytes;

    explicit StreamBuffer(FILE *fp) : writing(__fwriting(fp) != 0) {
        if (writing) {
            bytes = fp->_IO_write_ptr - fp->_IO_write_base;
        } else if (fp->_IO_read_base >= fp->_IO_buf_base && fp->_IO_read_base <= fp->_IO_buf_end) {
            bytes = fp->_IO_read_ptr - fp->_IO_buf_base;
        } else {
            // The stream reads from the area where ungetc() keeps what it could
            // not put back in the buffer. Its place in the buffer is saved, and
            // what is left in that area is still to be read again.
            bytes = (fp->_IO_save_base - fp->_IO_buf_base) - (fp->_IO_read_end - fp->_IO_read_ptr);
        }
    }
    // Bytes the stream has just written.
    explicit StreamBuffer(long written) : writing(true), bytes(written) {}
};

// Records the bytes a monitored stream moved without a wrapper seeing them.
// `buffer` is the stream's buffer and `now` its position at one moment; the
// bytes are those of the buffer that are not recorded yet (see
// streamRecorded()), and they end at `now`. Counting them in the buffer, not by
// how far the position moved, keeps a seek, or a file that another writer
// appends to, from being taken for I/O. This also covers what stdio calls
// without a wrapper (getline(), fprintf(), ...) left in the buffer, but not what
// they moved through earlier buffers. After a seek without a wrapper
// (fsetpos()), the part of the new buffer before the new position counts as
// read.
static void trackUnseenStreamIO(MonitorFile *file, unsigned int pos, const StreamBuffer &buffer, long now) {
    long unseen = buffer.bytes - std::max(file->streamRecorded(pos), 0L);
    if (unseen < 0) {
        // Fewer bytes than were recorded. The program went back in the buffer
        // (ungetc()) if the position went back as far: nothing new then.
        // Otherwise the buffer was filled or flushed since, and all are new.
        unseen = (now - (long)file->filePos(pos) == unseen) ? 0 : buffer.bytes;
    }
    unseen = std::min(unseen, now);
    if (unseen > 0) {
        timer->addAmt(Timer::MetricType::monitor, buffer.writing ? Timer::Metric::write : Timer::Metric::read, unseen);
        if (auto *trackFile = dynamic_cast<TrackFile *>(file)) {
            if (buffer.writing) {
                trackFile->trackWrite(unseen, pos, now);
            } else {
                trackFile->trackRead(unseen, pos, now);
            }
        }
    }
    file->setFilePos(pos, now);
}

// After a call on fp that read or wrote was recorded: so is all the program has
// done in the stream's buffer, but for the last `pending` bytes.
static void streamRecorded(MonitorFile *file, unsigned int pos, FILE *fp, long pending = 0) {
    file->setStreamRecorded(pos, std::max(StreamBuffer(fp).bytes - pending, 0L));
}

// The same before a call that empties the buffer or moves the position. Only on
// a stream already seen reading, writing or seeking: one used with nothing but
// calls that have no wrapper is left alone, as before, rather than reported with
// the last part of its I/O. Costs a system call (ftell() on a stream that was never
// positioned) only if the buffer holds bytes that are not recorded. A stream that
// cannot seek, such as one on a FIFO, has no position to record them at, so they
// are not.
static void trackUnseenStreamIO(MonitorFile *file, unsigned int pos, FILE *fp) {
    long recorded = file->streamRecorded(pos);
    if (recorded < 0) {
        return;
    }
    StreamBuffer buffer(fp);
    if (buffer.bytes <= 0 || buffer.bytes == recorded) {
        return;
    }
    int saved_errno = errno;
    long now = (*unixftell)(fp);
    errno = saved_errno;
    if (now >= 0) {
        trackUnseenStreamIO(file, pos, buffer, now);
        file->setStreamRecorded(pos, buffer.bytes);
    }
}

// The stream's own lock, the one flockfile() takes, held by a stream wrapper
// from before it looks at the stream's buffer until the call is recorded. The
// thread then has the stream to itself for the whole of it, as it has inside the
// real call, and as a thread using the unlocked macros under flockfile() has:
// neither sees the buffer while the other is at work in it.
class StreamLock {
  public:
    explicit StreamLock(FILE *fp) : _fp(fp) { (*unixflockfile)(_fp); }
    ~StreamLock() { (*unixfunlockfile)(_fp); }
    StreamLock(const StreamLock &) = delete;
    StreamLock &operator=(const StreamLock &) = delete;

  private:
    FILE *_fp;
};

// The monitored file behind a stream, for fflush() and the calls behind the
// unlocked macros (__uflow() and the others below), which do not take the lock
// the other stream wrappers take. A program calls those with the stream locked
// by flockfile(); another thread writing to the same stream through a wrapper
// holds the wrappers' lock while it waits for that one, so taking it here would
// block both for good.
static bool monitoredStream(FILE *fp, MonitorFile *&file, unsigned int &pos) {
    if (!init || isMonitorInternalIO()) {
        return false;
    }
    ReaderWriterLock *lock = NULL;
    int fd = MonitorFileStream::lookupStream(fp, lock);
    return fd != -1 && MonitorFileDescriptor::lookupMonitorFileDescriptor(fd, file, pos);
}

int monitorFclose(MonitorFile *file, unsigned int pos, int fd, FILE *fp) {
  DPRINTF("Lib.cpp: In monitor fclose \n");
  if (fp) {
    StreamLock lock(fp);
    trackUnseenStreamIO(file, pos, fp);
  }
  // Push buffered stdio data to the descriptor first, so the size captured in
  // TrackFile::close() (fstat while the fd is open) is the final one.
  if (fp && unixfflush) {
    (*unixfflush)(fp);
  }
#ifdef TRACKFILECHANGES
  // Once, however many patterns the name matches.
  if (file->traced()) {
    file->close(fd);
    DPRINTF("Lib.cpp: Successfully closed a file with fd %d\n", fd);
  }
#endif
    MonitorFile::removeMonitorFile(file);
    MonitorFileDescriptor::removeMonitorFileDescriptor(fd);
    
// #ifdef TRACKFILECHANGES
//     return 0;
// #else
    return (*unixfclose)(fp);
// #endif
}

int fclose(FILE *fp) {
    DPRINTF("Lib.cpp: Invoking fclose \n");
    if (init && !isMonitorInternalIO()) {
        // As close() does for the descriptor of a stream from fdopen().
        ReaderWriterLock *lock = NULL;
        int fd = MonitorFileStream::lookupStream(fp, lock);
        if (fd != -1) {
            std::lock_guard<CountedMutex> guard(fdToFileMapMutex);
            fdToFileMap.erase(fd);
        }
    }
    return outerWrapper("fclose", fp, Timer::Metric::close, monitorFclose, unixfclose, fp);
}

// fflush() of a monitored stream empties its buffer: record what the program put
// there unseen first. Under the stream's own lock, which the program may already
// hold, not the wrappers' (see monitoredStream()). fflush(NULL) is passed
// through, so bytes unseen in a monitored stream at that moment are not recorded.
int fflush(FILE *fp) {
    unixfflush_t realFflush = unixfflush ? unixfflush : (unixfflush_t)dlsym(RTLD_NEXT, "fflush");
    MonitorFile *file = NULL;
    unsigned int pos = 0;
    if (!fp || !monitoredStream(fp, file, pos)) {
        return (*realFflush)(fp);
    }
    StreamLock lock(fp);
    trackUnseenStreamIO(file, pos, fp);
    int ret = (*realFflush)(fp);
    if (file->streamRecorded(pos) >= 0) {
        streamRecorded(file, pos, fp);
    }
    return ret;
}

// After a real fread()-like call read items_read items of size bytes from fp,
// whose buffer was `before`.
static size_t trackFread(size_t items_read, size_t size, MonitorFile *file, unsigned int pos, FILE *fp, const StreamBuffer &before) {
    auto read_bytes = items_read * size;

    // Update the timer with the number of bytes read
    timer->addAmt(Timer::MetricType::monitor, Timer::Metric::read, read_bytes);

    // Track for JSON tracing (if file is TrackFile)
    if (read_bytes > 0) {
        long new_pos = (*unixftell)(fp);
        if (new_pos >= 0) {
            trackUnseenStreamIO(file, pos, before, new_pos - (long)read_bytes);
            streamRecorded(file, pos, fp);
            file->setFilePos(pos, new_pos);
            // Call tracking method for trace collection
            if (auto* trackFile = dynamic_cast<TrackFile*>(file)) {
                trackFile->trackRead(read_bytes, pos, new_pos);
            }
        }
    }

    return items_read;
}

size_t monitorFread(MonitorFile *file, unsigned int pos, int fd, void *__restrict ptr, size_t size, size_t n, FILE *__restrict fp) {
  DPRINTF("Lib.cpp: In monitor fread \n");
    StreamLock lock(fp);
    StreamBuffer before(fp);
    return trackFread((*unixfread)(ptr, size, n, fp), size, file, pos, fp, before);
}

size_t monitorFreadUnlocked(MonitorFile *file, unsigned int pos, int fd, void *__restrict ptr, size_t size, size_t n, FILE *__restrict fp) {
    StreamLock lock(fp);
    StreamBuffer before(fp);
    return trackFread((*unixfread_unlocked)(ptr, size, n, fp), size, file, pos, fp, before);
}

size_t fread(void *__restrict ptr, size_t size, size_t n, FILE *__restrict fp) {
  DPRINTF("Lib.cpp: Invoking fread \n");
  auto ret_val = outerWrapper("fread", fp, Timer::Metric::read, 
			      monitorFread, unixfread, ptr, size, n, fp);
  DPRINTF("Lib.cpp: fread return value %d\n", ret_val);
  return ret_val;
}

size_t fread_unlocked(void *__restrict ptr, size_t size, size_t n, FILE *__restrict fp) {
  return outerWrapper("fread_unlocked", fp, Timer::Metric::read, monitorFreadUnlocked, unixfread_unlocked, ptr, size, n, fp);
}

size_t monitorFwrite(MonitorFile *file, unsigned int pos, int fd, const void *__restrict ptr, size_t size, size_t n, FILE *__restrict fp) {
    DPRINTF("Lib.cpp: In monitor fwrite \n");
    // auto written_bytes = (size_t)file->write(ptr, size * n, pos);
    // auto written_bytes = file->write(ptr, size * n, pos, -1);
    StreamLock lock(fp);
    StreamBuffer before(fp);
    auto items_written = (*unixfwrite)(ptr, size, n, fp);
    auto written_bytes = items_written * size;

    // Update the timer with the number of bytes written
    timer->addAmt(Timer::MetricType::monitor, Timer::Metric::write, written_bytes);

    // Track for JSON tracing (if file is TrackFile)
    if (written_bytes > 0) {
        long new_pos = (*unixftell)(fp);
        if (new_pos >= 0) {
            trackUnseenStreamIO(file, pos, before, new_pos - (long)written_bytes);
            streamRecorded(file, pos, fp);
            file->setFilePos(pos, new_pos);
            // Call tracking method for trace collection
            if (auto* trackFile = dynamic_cast<TrackFile*>(file)) {
                trackFile->trackWrite(written_bytes, pos, new_pos);
            }
        }
    }

    return items_written;
}

size_t fwrite(const void *__restrict ptr, size_t size, size_t n, FILE *__restrict fp) {
    DPRINTF("Lib.cpp: Invoking fwrite \n");
    return outerWrapper("fwrite", fp, Timer::Metric::write, monitorFwrite, unixfwrite, ptr, size, n, fp);
}

int monitorVfprintf(MonitorFile *file, unsigned int pos, int fd, FILE * stream,
		     const char * format, va_list arg) {
  StreamLock lock(stream);
  StreamBuffer before(stream);
  auto count = unix_vfprintf(stream, format, arg);
  if (count > 0) {
    long new_pos = (*unixftell)(stream);
    if (new_pos >= 0) {
      trackUnseenStreamIO(file, pos, before, new_pos - count);
      streamRecorded(file, pos, stream);
    }
  }
  file->vfprintf(pos, count);
  return count;
}
int vfprintf(FILE * stream, const char * format, va_list arg ) {
  //DPRINTF("Lib.cpp: Invoking vfprintf\n");
  return outerWrapper("vfprintf", stream, Timer::Metric::write, monitorVfprintf, 
		      unix_vfprintf, stream, format, arg);
}

long int monitorFtell(MonitorFile *file, unsigned int pos, int fd, FILE *fp) {
    // return (long int)lseek(fd, 0, SEEK_CUR);
    return (*unixftell)(fp);
}

long int ftell(FILE *fp) {
    return outerWrapper("ftell", fp, Timer::Metric::ftell, monitorFtell, unixftell, fp);
}

// fseek(), fseeko() and fseeko64() on a monitored stream. bowtie2 positions its
// index files with fseeko64(): the position recorded for the stream must follow,
// or the bytes skipped would later pass for bytes read.
template <typename Seek, typename Offset>
static int seekStream(Seek realSeek, MonitorFile *file, unsigned int pos, FILE *fp, Offset off, int whence) {
    StreamLock lock(fp);
    trackUnseenStreamIO(file, pos, fp);
    int result = (*realSeek)(fp, off, whence);
    // The stream as the seek left it: what lies before the new position in the
    // buffer was not read, and what the program takes after it is. From here on
    // the stream counts as seen, though only its position was.
    streamRecorded(file, pos, fp);
    if (result == 0) {
        long new_pos = (*unixftell)(fp);
        if (new_pos >= 0) {
            file->setFilePos(pos, new_pos);
        }
    }
    return result;
}

int monitorFseek(MonitorFile *file, unsigned int pos, int fd, FILE *fp, long int off, int whence) {
    return seekStream(unixfseek, file, pos, fp, off, whence);
}

int fseek(FILE *fp, long int off, int whence) {
    return outerWrapper("fseek", fp, Timer::Metric::seek, monitorFseek, unixfseek, fp, off, whence);
}

int monitorFseeko(MonitorFile *file, unsigned int pos, int fd, FILE *fp, off_t off, int whence) {
    return seekStream(unixfseeko, file, pos, fp, off, whence);
}

int fseeko(FILE *fp, off_t off, int whence) {
    return outerWrapper("fseeko", fp, Timer::Metric::seek, monitorFseeko, unixfseeko, fp, off, whence);
}

int monitorFseeko64(MonitorFile *file, unsigned int pos, int fd, FILE *fp, off64_t off, int whence) {
    return seekStream(unixfseeko64, file, pos, fp, off, whence);
}

int fseeko64(FILE *fp, off64_t off, int whence) {
    return outerWrapper("fseeko64", fp, Timer::Metric::seek, monitorFseeko64, unixfseeko64, fp, off, whence);
}

int monitorFgetc(MonitorFile *file, unsigned int pos, int fd, FILE *fp) {
    // if (!file->eof(pos)) {
    //     unsigned char buffer;
    //     read(fd, &buffer, 1);
    //     return (int)buffer;
    // }
    // return EOF;

    StreamLock lock(fp);
    StreamBuffer before(fp);
    int result = (*unixfgetc)(fp);

    // Sync internal position tracking with actual FILE* position
    if (result != EOF) {
        long new_pos = (*unixftell)(fp);
        if (new_pos >= 0) {
            trackUnseenStreamIO(file, pos, before, new_pos - 1);
            streamRecorded(file, pos, fp);
            file->setFilePos(pos, new_pos);
            // Call tracking method for trace collection
            if (auto* trackFile = dynamic_cast<TrackFile*>(file)) {
                trackFile->trackRead(1, pos, new_pos);
            }
        }
    }

    return result;
}

int fgetc(FILE *fp) {
    return outerWrapper("fgetc", fp, Timer::Metric::fgetc, monitorFgetc, unixfgetc, fp);
}

// After a real fgets()-like call on fp returned result.
static char *trackFgets(char *result, MonitorFile *file, unsigned int pos, FILE *fp) {
    if (result != NULL) {
        long new_pos = (*unixftell)(fp);
        if (new_pos >= 0) {
            // The line, and anything the program took unseen before it, as one
            // read from the position last recorded: a line that holds a NUL is
            // longer than strlen(result), so the two cannot be told apart.
            long prev_pos = file->filePos(pos);
            file->setFilePos(pos, new_pos);
            streamRecorded(file, pos, fp);
            // Call tracking method for trace collection
            if (auto* trackFile = dynamic_cast<TrackFile*>(file)) {
                trackFile->trackRead(new_pos - prev_pos, pos, new_pos);
            }
        }
    }

    return result;
}

char *monitorFgets(MonitorFile *file, unsigned int pos, int fd, char *__restrict s, int n, FILE *__restrict fp) {
    StreamLock lock(fp);
    return trackFgets((*unixfgets)(s, n, fp), file, pos, fp);
}

char *monitorFgetsUnlocked(MonitorFile *file, unsigned int pos, int fd, char *__restrict s, int n, FILE *__restrict fp) {
    StreamLock lock(fp);
    return trackFgets((*unixfgets_unlocked)(s, n, fp), file, pos, fp);
}

char *monitorFgetsChk(MonitorFile *file, unsigned int pos, int fd, char *__restrict s, size_t size, int n, FILE *__restrict fp) {
    StreamLock lock(fp);
    return trackFgets((*unix__fgets_chk)(s, size, n, fp), file, pos, fp);
}

char *monitorFgetsUnlockedChk(MonitorFile *file, unsigned int pos, int fd, char *__restrict s, size_t size, int n, FILE *__restrict fp) {
    StreamLock lock(fp);
    return trackFgets((*unix__fgets_unlocked_chk)(s, size, n, fp), file, pos, fp);
}

char *fgets(char *__restrict s, int n, FILE *__restrict fp) {
    return outerWrapper("fgets", fp, Timer::Metric::fgets, monitorFgets, unixfgets, s, n, fp);
}

char *fgets_unlocked(char *__restrict s, int n, FILE *__restrict fp) {
    return outerWrapper("fgets_unlocked", fp, Timer::Metric::fgets, monitorFgetsUnlocked, unixfgets_unlocked, s, n, fp);
}

int monitorFputc(MonitorFile *file, unsigned int pos, int fd, int c, FILE *fp) {
    // write(fd, (void *)&c, 1);
    // return c;

    StreamLock lock(fp);
    StreamBuffer before(fp);
    int result = (*unixfputc)(c, fp);

    if (result != EOF) {
        long new_pos = (*unixftell)(fp);
        if (new_pos >= 0) {
            trackUnseenStreamIO(file, pos, before, new_pos - 1);
            streamRecorded(file, pos, fp);
            file->setFilePos(pos, new_pos);
            // Call tracking method for trace collection
            if (auto* trackFile = dynamic_cast<TrackFile*>(file)) {
                trackFile->trackWrite(1, pos, new_pos);
            }
        }
    }

    return result;
}

int fputc(int c, FILE *fp) {
    return outerWrapper("fputc", fp, Timer::Metric::fputc, monitorFputc, unixfputc, c, fp);
}

int monitorFputs(MonitorFile *file, unsigned int pos, int fd, const char *__restrict s, FILE *__restrict fp) {
    // unsigned int index = 0;
    // while (1) {
    //     if (s[index] == '\0')
    //         break;
    //     index++;
    // }

    // int res = -1;
    // if (index)
    //     res = write(fd, s, index);

    // if (res == -1)
    //     return EOF;
    // return res;

    StreamLock lock(fp);
    StreamBuffer before(fp);
    int result = (*unixfputs)(s, fp);

    if (result != EOF) {
        long new_pos = (*unixftell)(fp);
        if (new_pos >= 0) {
            trackUnseenStreamIO(file, pos, before, new_pos - (long)strlen(s));
            streamRecorded(file, pos, fp);
            long prev_pos = file->filePos(pos);
            file->setFilePos(pos, new_pos);
            // Call tracking method for trace collection
            if (auto* trackFile = dynamic_cast<TrackFile*>(file)) {
                trackFile->trackWrite(new_pos - prev_pos, pos, new_pos);
            }
        }
    }

    return result;
}

int fputs(const char *__restrict s, FILE *__restrict fp) {
    return outerWrapper("fputs", fp, Timer::Metric::fputs, monitorFputs, unixfputs, s, fp);
}

int monitorFeof(MonitorFile *file, unsigned int pos, int fd, FILE *fp) {
    // return file->eof(pos);

    return (*unixfeof)(fp);
}

int feof(FILE *fp) ADD_THROW {
    return outerWrapper("feof", fp, Timer::Metric::feof, monitorFeof, unixfeof, fp);
}

/* Inlined character I/O **********************************************************************************/

// glibc's getc_unlocked(), fgetc_unlocked(), getchar_unlocked(), putc_unlocked(),
// fputc_unlocked() and putchar_unlocked() are macros: they take or put the
// character in the stream's buffer and call __uflow() (or, to peek,
// __underflow()) only when it is empty and __overflow() only when it is full.
// These are therefore the only calls a program reading or writing a character at
// a time makes, as bowtie2 does for its FASTQ input. On a monitored stream each
// records what the program did in the buffer it replaces (see StreamBuffer), as
// one read or write; fclose() records the rest. libc's own calls to these three
// functions do not come here.
extern "C" int __underflow(FILE *fp);

// Other streams go straight to libc: these are called for every character of an
// unbuffered stream.
// taken: the call takes the character it returns, as __uflow() does.
static int refillStream(unixuflow_t real, FILE *fp, bool taken) {
    MonitorFile *file = NULL;
    unsigned int pos = 0;
    if (!monitoredStream(fp, file, pos)) {
        return (*real)(fp);
    }
    timer->start();
    if (file->streamRecorded(pos) < 0) {
        file->setStreamRecorded(pos, 0); // seen reading from here on
    }
    trackUnseenStreamIO(file, pos, fp);
    int result = (*real)(fp);
    // A character taken from the new buffer is recorded with the rest of it.
    streamRecorded(file, pos, fp, (taken && result != EOF) ? 1 : 0);
    timer->end(Timer::MetricType::monitor, Timer::Metric::read);
    return result;
}

int __uflow(FILE *fp) {
    return refillStream(unix__uflow ? unix__uflow : (unixuflow_t)dlsym(RTLD_NEXT, "__uflow"), fp, true);
}

int __underflow(FILE *fp) {
    return refillStream(unix__underflow ? unix__underflow : (unixuflow_t)dlsym(RTLD_NEXT, "__underflow"), fp, false);
}

int __overflow(FILE *fp, int ch) {
    unixoverflow_t real = unix__overflow ? unix__overflow : (unixoverflow_t)dlsym(RTLD_NEXT, "__overflow");
    MonitorFile *file = NULL;
    unsigned int pos = 0;
    if (!monitoredStream(fp, file, pos)) {
        return (*real)(fp, ch);
    }
    timer->start();
    if (file->streamRecorded(pos) < 0) {
        file->setStreamRecorded(pos, 0); // seen writing from here on
    }
    trackUnseenStreamIO(file, pos, fp);
    int result = (*real)(fp, ch);
    // The character now waits in the buffer, to be recorded with the rest of it,
    // unless the stream wrote it at once: an unbuffered stream does, and a
    // line-buffered one given a newline.
    const bool put = ch != EOF && result != EOF;
    const bool written = put && fp->_IO_write_ptr == fp->_IO_write_base;
    if (written) {
        int saved_errno = errno;
        long now = (*unixftell)(fp);
        errno = saved_errno;
        if (now > 0) {
            file->setStreamRecorded(pos, 0);
            trackUnseenStreamIO(file, pos, StreamBuffer(1), now);
        }
    }
    streamRecorded(file, pos, fp, (put && !written) ? 1 : 0);
    timer->end(Timer::MetricType::monitor, Timer::Metric::write);
    return result;
}

off_t monitorRewind(MonitorFile *file, unsigned int pos, int fd, int fd2, off_t offset, int whence) {
    auto ret = (off_t)file->seek(fd, offset, whence, pos);
    return ret;
}

void rewind(FILE *fp) {
    // ReaderWriterLock * lock = NULL;
    // int fd = MonitorFileStream::lookupStream(fp, lock);
    // outerWrapper(fp, Timer::Metric::rewind, monitorRewind, unixlseek, fd, 0L, SEEK_SET);
    fseek(fp, 0L, SEEK_SET);
}

ssize_t monitorMmapRead(MonitorFile *file, void *addr, size_t length, off_t offset) {
    DPRINTF("Lib.cpp: monitorMmapRead: addr=%p, length=%zu, offset=%lld\n",
            addr, length, (long long)offset);

    // Just record the number of bytes into the timer (simulate read)
    timer->addAmt(Timer::MetricType::monitor, Timer::Metric::read, length);

    return length;
}

ssize_t monitorMmapWrite(MonitorFile *file, void *addr, size_t length, off_t offset) {
    DPRINTF("Lib.cpp: monitorMmapWrite: addr=%p, length=%zu, offset=%lld\n",
            addr, length, (long long)offset);

    // Just record the number of bytes into the timer (simulate write)
    timer->addAmt(Timer::MetricType::monitor, Timer::Metric::write, length);

    return length;
}

void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset) {
    if (!unixmmap) unixmmap = (mmap_t)dlsym(RTLD_NEXT, "mmap");

    DPRINTF("Lib.cpp: Intercepting mmap: addr=%p, length=%zu, prot=%d, flags=%d, fd=%d, offset=%ld\n",
            addr, length, prot, flags, fd, offset);

    void *result = unixmmap(addr, length, prot, flags, fd, offset);
    if (isMonitorInternalIO()) {
        return result; // as in close()
    }

#ifdef PORTUS_TELEMETER
    if (telemeterOn()) {
        // The file is registered under its key, not under the name in
        // fdToFileMap: found by its descriptor.
        MonitorFile *file = NULL;
        unsigned int index = 0;
        if (result != MAP_FAILED && fd >= 0 && MonitorFileDescriptor::lookupMonitorFileDescriptor(fd, file, index) &&
            file) {
            if (prot & PROT_READ) {
                monitorMmapRead(file, result, length, offset);
            }
            if (prot & PROT_WRITE) {
                monitorMmapWrite(file, result, length, offset);
            }
        }
        return result;
    }
#endif
    // Look up file path from fd
    std::lock_guard<CountedMutex> lock(fdToFileMapMutex);
    auto it = fdToFileMap.find(fd);
    if (it != fdToFileMap.end()) {
        const std::string &filePath = it->second;
        MonitorFile *file = MonitorFile::lookUpMonitorFile(filePath);
        if (file) {
            if (prot & PROT_READ) {
                monitorMmapRead(file, result, length, offset);
            }
            if (prot & PROT_WRITE) {
                monitorMmapWrite(file, result, length, offset);
            }
        }
    }

    return result;
}

// void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset) {
//     if (!unixmmap) unixmmap = (mmap_t)dlsym(RTLD_NEXT, "mmap");
//     DPRINTF("Lib.cpp: Intercepting mmap: addr=%p, length=%zu, prot=%d, flags=%d, fd=%d, offset=%ld\n",
//            addr, length, prot, flags, fd, offset);

//     // Call the original `mmap`
//     return unixmmap(addr, length, prot, flags, fd, offset);
// }

/* POSIX I/O */
ssize_t monitorPread(MonitorFile *file, unsigned int pos, int fd, void *buf, size_t count, off_t offset) {
    DPRINTF("Lib.cpp: In monitor pread: fd=%d, count=%zu, offset=%lld\n", fd, count, (long long)offset);

    // Use the file object to perform the read operation
    auto read_bytes = (ssize_t)file->read(fd, buf, count, pos, offset);

    // Update the timer with the number of bytes read
    timer->addAmt(Timer::MetricType::monitor, Timer::Metric::read, read_bytes);

    return read_bytes;
}

ssize_t pread(int fd, void *buf, size_t count, off_t offset) {
    DPRINTF("Lib.cpp: Invoking pread: fd=%d, count=%zu, offset=%lld\n", fd, count, (long long)offset);

    auto ret = outerWrapper("pread", fd, Timer::Metric::read, monitorPread, unixpread, fd, buf, count, offset);
    return ret;
}

ssize_t monitorPwrite(MonitorFile *file, unsigned int pos, int fd, const void *buf, size_t count, off_t offset) {
    DPRINTF("Lib.cpp: In monitor pwrite: fd=%d, count=%zu, offset=%ld\n", fd, count, offset);

    // Pass `offset` to the TrackFile::write method
    auto bytes_written = (ssize_t)file->write(fd, buf, count, pos, offset);

    timer->addAmt(Timer::MetricType::monitor, Timer::Metric::write, bytes_written);
    return bytes_written;
}

ssize_t pwrite(int fd, const void *buf, size_t count, off_t offset) {
    DPRINTF("Lib.cpp: Invoking pwrite: fd=%d, count=%zu, offset=%ld\n", fd, count, offset);

    auto ret = outerWrapper("pwrite", fd, Timer::Metric::write,
                            monitorPwrite, unixpwrite, fd, buf, count, offset);
    return ret;
}

ssize_t monitorPread64(MonitorFile *file, unsigned int pos, int fd, void *buf, size_t count, off64_t offset) {
    DPRINTF("Lib.cpp: In monitor pread64: fd=%d, count=%zu, offset=%lld\n", fd, count, (long long)offset);

    // Use the file object to perform the read operation
    auto read_bytes = (ssize_t)file->read(fd, buf, count, pos, offset);

    // Update the timer with the number of bytes read
    timer->addAmt(Timer::MetricType::monitor, Timer::Metric::read, read_bytes);

    return read_bytes;
}

ssize_t pread64(int fd, void *buf, size_t count, off64_t offset) {
    DPRINTF("Lib.cpp: Invoking pread64: fd=%d, count=%zu, offset=%lld\n", fd, count, (long long)offset);
    auto ret = outerWrapper("pread64", fd, Timer::Metric::read, monitorPread64, unixpread64, fd, buf, count, offset);
    return ret;
}



ssize_t monitorPwrite64(MonitorFile *file, unsigned int pos, int fd, const void *buf, size_t count, off64_t offset) {
    DPRINTF("Lib.cpp: In monitor pwrite64: fd=%d, count=%zu, offset=%ld\n", fd, count, offset);
    // Pass the correct `pos` as the `index` to TrackFile::write
    // auto bytes_written = (ssize_t)file->write(buf, count, pos);
    auto bytes_written = (ssize_t)file->write(fd, buf, count, pos, offset);
    timer->addAmt(Timer::MetricType::monitor, Timer::Metric::write, bytes_written);
    return bytes_written;
}

ssize_t pwrite64(int fd, const void *buf, size_t count, off64_t offset) {
    DPRINTF("Lib.cpp: Invoking pwrite64: fd=%d, count=%zu, offset=%ld\n", 
        fd, count, offset);
    auto ret = outerWrapper("pwrite64", fd, Timer::Metric::write, 
                            monitorPwrite64, unixpwrite64, fd, buf, count, offset);
    return ret;
}

/* Fortified reads ***************************************************************************************/

// With _FORTIFY_SOURCE, the default when optimizing on most distributions, a
// program calls these instead of read(), pread(), fread(), fgets() and their
// unlocked variants whenever the compiler knows the buffer's size but not the
// request's. They check as glibc's do, then read through the wrappers above.
extern "C" {

void __chk_fail(void) __attribute__((noreturn));

ssize_t __read_chk(int fd, void *buf, size_t nbytes, size_t buflen) {
    if (nbytes > buflen) {
        __chk_fail();
    }
    return read(fd, buf, nbytes);
}

ssize_t __pread_chk(int fd, void *buf, size_t nbytes, off_t offset, size_t buflen) {
    if (nbytes > buflen) {
        __chk_fail();
    }
    return pread(fd, buf, nbytes, offset);
}

ssize_t __pread64_chk(int fd, void *buf, size_t nbytes, off64_t offset, size_t buflen) {
    if (nbytes > buflen) {
        __chk_fail();
    }
    return pread64(fd, buf, nbytes, offset);
}

static void checkFread(size_t ptrlen, size_t size, size_t n) {
    if ((size != 0 && n > SIZE_MAX / size) || size * n > ptrlen) {
        __chk_fail();
    }
}

size_t __fread_chk(void *__restrict ptr, size_t ptrlen, size_t size, size_t n, FILE *__restrict fp) {
    checkFread(ptrlen, size, n);
    return fread(ptr, size, n, fp);
}

size_t __fread_unlocked_chk(void *__restrict ptr, size_t ptrlen, size_t size, size_t n, FILE *__restrict fp) {
    checkFread(ptrlen, size, n);
    return fread_unlocked(ptr, size, n, fp);
}

// glibc's __fgets_chk reads at most size bytes and fails only if the line needs
// more, so the real call does the reading and the checking.
char *__fgets_chk(char *__restrict s, size_t size, int n, FILE *__restrict fp) {
    return outerWrapper("__fgets_chk", fp, Timer::Metric::fgets, monitorFgetsChk, unix__fgets_chk, s, size, n, fp);
}

char *__fgets_unlocked_chk(char *__restrict s, size_t size, int n, FILE *__restrict fp) {
    return outerWrapper("__fgets_unlocked_chk", fp, Timer::Metric::fgets, monitorFgetsUnlockedChk, unix__fgets_unlocked_chk, s, size, n, fp);
}

/* Fortified opens ***************************************************************************************/

// With _FORTIFY_SOURCE, an open() without a mode whose flags are not a
// compile-time constant becomes __open_2() (open64, openat and openat64
// likewise), which glibc aborts in if the flags need a mode. libncbi-vdb in
// distribution builds of the SRA toolkit opens fasterq-dump's output this way.
// The opens below pass a mode so that this file, itself fortified when
// optimized, does not compile them back into calls to these functions.
// Flags that need a mode go to the real function, which reports it and aborts.
typedef int (*unixopen_2_t)(const char *path, int flags);
typedef int (*unixopenat_2_t)(int dirfd, const char *path, int flags);

int __open_2(const char *path, int flags) {
    if (openNeedsMode(flags)) {
        return (*(unixopen_2_t)dlsym(RTLD_NEXT, "__open_2"))(path, flags);
    }
    return open(path, flags, 0);
}

int __open64_2(const char *path, int flags) {
    if (openNeedsMode(flags)) {
        return (*(unixopen_2_t)dlsym(RTLD_NEXT, "__open64_2"))(path, flags);
    }
    return open64(path, flags, 0);
}

int __openat_2(int dirfd, const char *path, int flags) {
    if (openNeedsMode(flags)) {
        return (*(unixopenat_2_t)dlsym(RTLD_NEXT, "__openat_2"))(dirfd, path, flags);
    }
    return openat(dirfd, path, flags, 0);
}

int __openat64_2(int dirfd, const char *path, int flags) {
    if (openNeedsMode(flags)) {
        return (*(unixopenat_2_t)dlsym(RTLD_NEXT, "__openat64_2"))(dirfd, path, flags);
    }
    return openat64(dirfd, path, flags, 0);
}

} // extern "C"