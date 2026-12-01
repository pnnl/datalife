#include <atomic>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <fstream>
#include <iostream>
#include <signal.h>
#include <sstream>
#include <string.h>
#include <string>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <fnmatch.h>

#include "Config.h"
#include "Connection.h"
#include "ConnectionPool.h"
//#include "InputFile.h"
#include "MonitorFile.h"
//#include "OutputFile.h"
//#include "LocalFile.h"
#include "TrackFile.h"
#include "Timer.h"
#include "UnixIO.h"
#include "MonitorPathPolicy.h"

//#define TIMEON(...) __VA_ARGS__
#define TIMEON(...)
// #define DPRINTF(...) fprintf(stderr, __VA_ARGS__)
#define DPRINTF(...)
// Marked as the library's own I/O, like DPRINTF in TrackFile.cpp.
#define MYDPRINTF(...) do { ScopedMonitorInternalIO dprintf_io; fprintf(stderr, __VA_ARGS__); } while (0)
#define TRACKFILECHANGES 1

// Helper function to extract basename from a pathname without modifying the input
inline const char* get_basename(const char* pathname) {
    if (!pathname) return pathname;
    const char* base = strrchr(pathname, '/');
    return base ? base + 1 : pathname;
}

FilePositions::FilePositions() : _size(0) {
    for (auto &chunk : _chunks) {
        chunk.store(nullptr, std::memory_order_relaxed);
    }
}

FilePositions::~FilePositions() {
    for (auto &chunk : _chunks) {
        delete[] chunk.load(std::memory_order_relaxed);
    }
}

// Chunk k starts at index 64 * (2^k - 1).
uint32_t FilePositions::chunkOf(uint32_t index) {
    return 31 - __builtin_clz(index / 64 + 1);
}

uint64_t FilePositions::chunkStart(uint32_t chunk) {
    return 64 * ((uint64_t(1) << chunk) - 1);
}

uint64_t FilePositions::chunkSize(uint32_t chunk) {
    return uint64_t(64) << chunk;
}

std::atomic<uint64_t> &FilePositions::operator[](uint32_t index) {
    uint32_t chunk = chunkOf(index);
    return _chunks[chunk].load(std::memory_order_acquire)[index - chunkStart(chunk)];
}

uint32_t FilePositions::add() {
    uint32_t index = _size;
    uint32_t chunk = chunkOf(index);
    if (!_chunks[chunk].load(std::memory_order_relaxed)) {
        // Value-initialized, so every position starts at 0; indexes are never reused.
        _chunks[chunk].store(new std::atomic<uint64_t>[chunkSize(chunk)](), std::memory_order_release);
    }
    _size = index + 1;
    return index;
}

static bool isRegularFile(int fd) {
    struct stat st;
    return fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
}

MonitorFile::MonitorFile(MonitorFile::Type type, std::string name, std::string metaName, int fd) : 
    Loggable(Config::MonitorFileLog, "MonitorFile"),
    _type(type),
    _name(name),
    _metaName(metaName),
    _traced(false),
    _eof(false),
    _compress(false),
    _prefetch(false),
    _blkSize(1),
    _initMetaTime(0),
    _active(false),
    _fd(fd),
    _regularFile(isRegularFile(fd))
     {

#ifdef TRACKFILECHANGES

    bool matched = matchesPatterns(name);


    if (matched) {
        DPRINTF("File %s matched pattern. Reading metadata...\n", name.c_str());
        readMetaInfo();
    } else {
        DPRINTF("File %s did not match any patterns.\n", name.c_str());
    }

#endif

    newFilePosIndex();
}

MonitorFile::~MonitorFile() {
}

//meta file format:
//MONITOR0.1
//type=         (type can be input, output, or local)
//[server]      (the info under [server] can be in any order, but the host, port, and file parts must be provided, multiple servers can be given by using multiple [server] tags)
//host=
//port=
//file=
bool MonitorFile::readMetaInfo() {
    MYDPRINTF("Trying to read meta info for file %s\n", _name.c_str());
    TIMEON(uint64_t t1 = Timer::getCurrentTime());
    auto start = Timer::getCurrentTime();
    pread_t unixPread = (pread_t)dlsym(RTLD_NEXT, "pread");

    if (_fd < 0) {
        log(this) << "ERROR: Failed to open local metafile " << _metaName.c_str() << " : " << strerror(errno) << std::endl;
        return 0;
    }

    // The descriptor's offset is the program's. It is not always 0 here: for
    // fopen(..., "a") the C library has put it at the end of the file, where
    // ftell() then reports it. So nothing below moves it: the size comes from
    // fstat() and the bytes are read at an offset of their own.
    struct stat st;
    // Not a regular file (pipe, socket, tty): never consume bytes from it.
    if (fstat(_fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        return 0;
    }
    int64_t fileSize = st.st_size;

    // A meta descriptor starts with the MONITOR0.1 magic line (see checkMeta()).
    // Peek at that header only; a tracked data file fails the test here, so it
    // is never slurped into memory, whatever its size.
    static const std::string monitorVersion("MONITOR0.1");
    // Too short to hold one: a new file, or a file of /proc, which has no size
    // and makes up its content when it is read. Not read at all.
    if (fileSize < (int64_t)monitorVersion.length()) {
        return 0;
    }
    char header[16] = {0};
    int headerBytes = (*unixPread)(_fd, (void *)header, monitorVersion.length(), 0);
    if (headerBytes != (int)monitorVersion.length() ||
        monitorVersion.compare(0, monitorVersion.length(), header, monitorVersion.length()) != 0) {
        return 0;
    }

    // Genuine descriptor: a few hundred bytes of key=value text. The size cap is
    // only a guard on the allocation below (MONITOR_MAX_META_SIZE, default 1 MiB).
    if (fileSize > Config::maxMetaFileSize) {
        log(this) << "ERROR: meta descriptor " << _metaName.c_str() << " exceeds MONITOR_MAX_META_SIZE, ignoring it" << std::endl;
        return 0;
    }
    char *meta = new char[fileSize + 1];
    int ret = (*unixPread)(_fd, (void *)meta, fileSize, 0);

    if (ret < 0) {
        // std::cout << "ERROR: Failed to read local metafile: " << strerror(errno) << std::endl;
        // raise(SIGSEGV);

        log(this) << "ERROR: Failed to read local metafile: " << strerror(errno) << std::endl;
        delete[] meta;

        return 0;
    }
    meta[fileSize] = '\0';

    typedef enum {
        DEFAULT,
        SERVER,
        //OPTIONS,
        DONE
    } State;

    uint32_t numServers = 0;
    std::string curLine;
    std::string hostAddr;
    std::string fileName;
    int port;
    std::stringstream ss(meta);

    State state = DEFAULT;
    std::getline(ss, curLine);
    while(state != DONE) {
        switch (state)
        {
        case SERVER:
            //found [server]
            hostAddr = "\0";
            port = 0;
            fileName = "\0";
	    
            while(std::getline(ss, curLine)) {
                if(curLine.compare(0, 5, "host=") == 0) {
                    hostAddr = curLine.substr(5, (curLine.length() - 5));
                    log(this) << "hostaddr: " << hostAddr << std::endl;
                }
                else if(curLine.compare(0, 5, "port=") == 0) {
                    port = atoi(curLine.substr(5, (curLine.length() - 5)).c_str());
                    log(this) << "port: " << port << std::endl;
                }
                else if(curLine.compare(0, 5, "file=") == 0) {
                    fileName = curLine.substr(5, (curLine.length() - 5));
                    _name = fileName;
                    log(this) << "fileName: " << fileName << std::endl;
                }
                else if(curLine.compare(0, 13, "compress=true") == 0) {
                    _compress = true;
                    log(this) << "compress: " << _compress << std::endl;
                }
                else if(curLine.compare(0, 14, "compress=false") == 0) {
                    _compress = false;
                    log(this) << "compress: " << _compress << std::endl;
                }
                else if(curLine.compare(0, 13, "prefetch=true") == 0) {
                    _prefetch = true;
                    log(this) << "prefetch: " << _prefetch << std::endl;
                }
                else if(curLine.compare(0, 14, "prefetch=false") == 0) {
                    _prefetch = false;
                    log(this) << "prefetch: " << _prefetch << std::endl;
                }
                else if(curLine.compare(0, 11, "block_size=") == 0) {
                    _blkSize = atoi(curLine.substr(11, (curLine.length() - 11)).c_str());
                    log(this) << "blkSize: " << _blkSize << std::endl;
                }
                else {
                    break;
                }
            }
            //make sure the host port and file name were given
            if(hostAddr == "\0" || port == 0 || fileName == "\0") {
                log(this) << "0:improperly formatted meta file" << std::endl;
		// std::cout << "0:improperly formatted meta file" << std::endl;
                delete[] meta;
                return 0;
            }
            //after collecting info for a server
            if (_type == MonitorFile::TrackLocal) {
                Connection *connection = Connection::addNewClientConnection(hostAddr, port);
                std::cout << hostAddr << " " << port << " " << connection << std::endl;
                if (connection) {
                    if (ConnectionPool::useCnt->count(connection->addrport()) == 0) {
                        ConnectionPool::useCnt->emplace(connection->addrport(), 0);
                        ConnectionPool::consecCnt->emplace(connection->addrport(), 0);
                    }
                    _connections.push_back(connection);
                    numServers++;
                }
            }
	    
            state = DEFAULT;
            break;
        default:
            if(curLine.compare(0, 8, "[server]") == 0) {
                state = SERVER;
            }
            else if(!std::getline(ss, curLine)) {
                state = DONE;
            }
            break;
        }
    }
    
    delete[] meta;
    TIMEON(fprintf(stderr, "Meta Time: %lu\n", Timer::getCurrentTime() - t1));
    _initMetaTime = Timer::getCurrentTime()-start;
    return (numServers > 0);
}


MonitorFile::Type MonitorFile::type() {
    return _type;
}

std::string MonitorFile::name() {
    std::lock_guard<SpinLock> name_guard(trackFileStatLock());
    return _name;
}

std::string MonitorFile::metaName() {
    std::lock_guard<SpinLock> name_guard(trackFileStatLock());
    return _metaName;
}

bool MonitorFile::matchesPatterns(const std::string &path) {
    for (const auto &pattern : patterns) {
        if (fnmatch(pattern.c_str(), get_basename(path.c_str()), 0) == 0) {
            return true;
        }
    }
    return false;
}

bool MonitorFile::traced() {
    std::string current;
    {
        std::lock_guard<SpinLock> name_guard(trackFileStatLock());
        if (_traced) {
            return true;
        }
        current = _name;
    }
    return matchesPatterns(current);
}

uint64_t MonitorFile::blkSize() {
    return _blkSize;
}

bool MonitorFile::compress() {
    return _compress;
}

bool MonitorFile::prefetch() {
    return _prefetch;
}

bool MonitorFile::active() {
    return _active.load();
}

bool MonitorFile::eof(uint32_t index) {
    return _eof[index];
}

bool MonitorFile::regularFile() {
    return _regularFile;
}

namespace {
// Keeps the program's signal handlers off this thread for as long as it exists.
// Not those of the six fault signals (SIGSEGV and the like), whether a fault
// raised one or it was sent: blocked, a fault in the thread's own code would
// end the program at once, past its handler.
class SignalsBlocked {
  public:
    SignalsBlocked() {
        sigset_t set;
        sigfillset(&set);
        for (int fault : {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGTRAP, SIGSYS}) {
            sigdelset(&set, fault);
        }
        _blocked = pthread_sigmask(SIG_BLOCK, &set, &_before) == 0;
    }
    ~SignalsBlocked() {
        if (_blocked) {
            pthread_sigmask(SIG_SETMASK, &_before, NULL);
        }
    }
    SignalsBlocked(const SignalsBlocked &) = delete;
    SignalsBlocked &operator=(const SignalsBlocked &) = delete;

  private:
    sigset_t _before;
    bool _blocked;
};
} // namespace

uint32_t MonitorFile::newFilePosIndex() {
    // The fork prepare handler waits for this lock with the registry and fd map
    // locks held, and has it for as long as the fork takes. So:
    //  - while a thread has the lock, the program's signal handlers do not run
    //    on it, except those of the six fault signals (see SignalsBlocked).
    //    One that blocked (on a full pipe, say) would keep fork() waiting, and
    //    with it every thread that needs a registry, among them the one the
    //    handler waits for;
    //  - a thread does not wait for the lock with its signals blocked. It
    //    tries, and lets signals in between two tries;
    //  - for the whole call, what the thread does counts as the library's own
    //    I/O and waits for no registry: an allocator's mmap() in the update,
    //    and the I/O of a signal handler between tries or when the mask is
    //    given back, which a fork may be waiting for.
    ScopedMonitorInternalIO own_io;
    for (unsigned int tries = 0;; tries++) {
        {
            SignalsBlocked no_handlers;
            std::unique_lock<CountedMutex> lock(_fpMutex, std::try_to_lock);
            if (lock.owns_lock()) {
                uint32_t ret = _filePos.add();
                _streamRecorded.add();
                _eof.push_back(false);
                return ret;
            }
        }
        // Taken: by another thread that opens the file, or by a fork(). Soon a
        // pause instead of a yield, which lets a thread of lower priority that
        // has the lock run. The pause is no cancellation point: the caller has
        // opened a descriptor or stream that cancellation here would leak. Nor
        // does it leave its errno to the caller.
        if (tries < 64) {
            std::this_thread::yield();
        } else {
            int cancel_state;
            int saved_errno = errno;
            pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel_state);
            struct timespec pause = {0, 100000};
            nanosleep(&pause, NULL);
            pthread_setcancelstate(cancel_state, NULL);
            errno = saved_errno;
        }
    }
}

void MonitorFile::lockFilePositionsForFork() {
    for (auto it = Trackable<std::string, MonitorFile *>::begin();
         it != Trackable<std::string, MonitorFile *>::end(); ++it) {
        it->second->_fpMutex.lock();
    }
}

void MonitorFile::unlockFilePositionsForFork() {
    for (auto it = Trackable<std::string, MonitorFile *>::begin();
         it != Trackable<std::string, MonitorFile *>::end(); ++it) {
        it->second->_fpMutex.unlock();
    }
}

uint64_t MonitorFile::filePos(uint32_t index) {
    //no lock here... we are assuming the fp index is inbounds...
    return _filePos[index];
}

void MonitorFile::setFilePos(uint32_t index, uint64_t pos) {
    //no lock here... we are assuming the fp index is inbounds...
    _filePos[index] = pos;
}

long MonitorFile::streamRecorded(uint32_t index) {
    return (long)_streamRecorded[index].load() - 1;
}

void MonitorFile::setStreamRecorded(uint32_t index, long bytes) {
    _streamRecorded[index] = (uint64_t)(bytes + 1);
}

//fileName is the metafile
MonitorFile *MonitorFile::addNewMonitorFile(MonitorFile::Type type, std::string fileName, std::string metaName, int fd, bool open) {
    // // Print debug information
    // DPRINTF("MonitorFile::addNewMonitorFile called with:\n");
    // DPRINTF("  Type: %d\n", type);
    // DPRINTF("  File Name: %s\n", fileName.c_str());
    // DPRINTF("  Meta Name: %s\n", metaName.c_str());
    // DPRINTF("  File Descriptor: %d\n", fd);
    // DPRINTF("  Open: %s\n", open ? "true" : "false");

    // Print debug information
    // std::cout << "MonitorFile::addNewMonitorFile called with:" << std::endl;
    // std::cout << "  Type: " << static_cast<int>(type) << std::endl;  // Convert enum to int for better readability
    // std::cout << "  File Name: " << fileName << std::endl;
    // std::cout << "  Meta Name: " << metaName << std::endl;
    // std::cout << "  File Descriptor: " << fd << std::endl;
    // std::cout << "  Open: " << (open ? "true" : "false") << std::endl;


   /* if (type == MonitorFile::Input) {
        return Trackable<std::string, MonitorFile *>::AddTrackable(
            metaName, [=]() -> MonitorFile * {
                // std::cout << "new input " <<fileName<<" "<<metaName<<" "<<std::endl;
                MonitorFile *temp = new InputFile(fileName, metaName, fd, open);
                if (open && temp && temp->active() == 0) {
                    delete temp;
                    return NULL;
                }
                return temp;
            });
    }
    else if (type == MonitorFile::Output) {
        bool dontcare;
        return Trackable<std::string, MonitorFile *>::AddTrackable(
            metaName, [=]() -> MonitorFile * {
                // std::cout << "new output " <<fileName<<" "<<metaName<<" "<<std::endl;
                // std::cout << "Create new" << std::endl;
                MonitorFile *temp = new OutputFile(fileName, metaName, fd);
                if (temp) {
                    OutputFile* out = dynamic_cast<OutputFile*>(temp);
                    out->setThreadFileDescriptor(fd);
                    if (temp->active() == 0) {
                    delete temp;
                    return NULL;
                    }
                }
                return temp;
            },
            [=](MonitorFile* monitorFile) -> void {
                OutputFile* out = dynamic_cast<OutputFile*>(monitorFile);
                out->setThreadFileDescriptor(fd);
                //// std::cout << "Reuse old" << std::endl;
                out->addFileDescriptor(fd);
            }, dontcare);
    }
    else if (type == MonitorFile::Local) {
        return Trackable<std::string, MonitorFile *>::AddTrackable(
            fileName, [=]() -> MonitorFile * {
                MonitorFile *temp = new LocalFile(fileName, metaName, fd, open);
                if (open && temp && temp->active() == 0) {
                    delete temp;
                    return NULL;
                }
                return temp;
            });
    } else */ 
     
    if (type == MonitorFile::TrackLocal) {
      DPRINTF("Trackfile going to be added to the Trackable \n");
        return Trackable<std::string, MonitorFile *>::AddTrackable(
            fileName, [=]() -> MonitorFile * {
	      DPRINTF("Filename in lambda %s\n", fileName.c_str());
                MonitorFile *temp = new TrackFile(fileName, fd, open);
                if (open && temp && temp->active() == 0) {
                    delete temp;
		    DPRINTF("Can't add a TrackFile with Filename %s fd %d", 
			    fileName.c_str(), fd);
		    return NULL;
                }
		DPRINTF("Adding (filename,Trackfile) to map\n");
                return temp;
            });
    }  
    return NULL;
}

// fileName is the name the file was added under. A name is never altered to find
// its entry: one that held ".tmp" used to be looked up without it, so closing
// "out.tmp" released the entry of "out", still open, or none at all.
bool MonitorFile::removeMonitorFile(std::string fileName) {
    DPRINTF("Removing Monitorfile %s\n", fileName.c_str());
    return Trackable<std::string, MonitorFile *>::RemoveTrackable(fileName);
}

bool MonitorFile::removeMonitorFile(MonitorFile *file) {
  DPRINTF("Removing Monitorfile %s\n", file->_metaName.c_str());
    // std::cout<<" remove: "<<file->_name<<" "<<file->_metaName<<std::endl;
    // The file's name now, read with the registry locked: a rename on another
    // thread changes it under that lock, and the old name may already be that
    // of another file.
    return Trackable<std::string, MonitorFile *>::RemoveTrackableBy([file]() { return file->_metaName; });
}

bool MonitorFile::renameMonitorFile(const std::string &from, const std::string &to, bool &open) {
    return Trackable<std::string, MonitorFile *>::RekeyTrackable(
        from, to, [&](MonitorFile *file) { file->renameTo(to); }, open);
}

MonitorFile *MonitorFile::lookUpMonitorFile(std::string fileName) {
    return Trackable<std::string, MonitorFile *>::LookupTrackable(fileName);
}