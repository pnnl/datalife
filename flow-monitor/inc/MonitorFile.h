#ifndef MonitorFile_H_
#define MonitorFile_H_

#include <atomic>
#include <condition_variable>
#include <fstream>
#include <list>
#include <math.h>
#include <mutex>
#include <queue>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "Connection.h"
#include "HeldLocks.h"
#include "Loggable.h"
#include "Trackable.h"

// The positions of a file's descriptors, one per MonitorFile::newFilePosIndex().
// Another thread can open the file, adding one, while I/O through the others
// updates theirs, so they live in chunks that never move: chunk k holds 64 << k.
class FilePositions {
  public:
    FilePositions();
    ~FilePositions();
    FilePositions(const FilePositions &) = delete;
    FilePositions &operator=(const FilePositions &) = delete;

    std::atomic<uint64_t> &operator[](uint32_t index);
    // Adds a position, starting at 0, and returns its index. Calls must not overlap.
    uint32_t add();

  private:
    static uint32_t chunkOf(uint32_t index);
    static uint64_t chunkStart(uint32_t chunk);
    static uint64_t chunkSize(uint32_t chunk);

    std::atomic<std::atomic<uint64_t> *> _chunks[32];
    uint32_t _size;
};

class MonitorFile : public Loggable, public Trackable<std::string, MonitorFile *> {
  public:
    enum Type { //Input = 0,
                //Output = 1,
                //Local = 2,
		TrackLocal = 3
    };

    MonitorFile(MonitorFile::Type type, std::string name, std::string metaName, int fd);
    virtual ~MonitorFile();

    virtual void open() = 0;
    // In close, read, write and seek, fd is the caller's descriptor. A file can be
    // open through several at once, each with its own offset and flags, and the
    // first may already be closed and its number reused for another file.
    virtual void close(int fd) = 0;
    virtual uint64_t fileSize() = 0;
  //  virtual uint64_t numBlks() = 0;
  
    // virtual ssize_t read(void *buf, size_t count, uint32_t filePosIndex = 0) = 0;
    // virtual ssize_t write(const void *buf, size_t count, uint32_t filePosIndex = 0) = 0;
    virtual ssize_t read(int fd, void *buf, size_t count, uint32_t filePosIndex = 0, off_t offset = -1) = 0;
    virtual ssize_t write(int fd, const void *buf, size_t count, uint32_t filePosIndex, off_t offset) = 0;
    virtual int vfprintf(unsigned int pos, int count) = 0;

    virtual uint32_t newFilePosIndex();
    virtual uint64_t filePos(uint32_t index);
    virtual void setFilePos(uint32_t index, uint64_t pos);
    // For a stream on this descriptor: -1 until a call that reads or writes is
    // seen on it, then how many of the bytes the program has taken from the
    // stream's buffer, or put in it, are recorded (see trackUnseenStreamIO() in
    // Lib.cpp).
    long streamRecorded(uint32_t index);
    void setStreamRecorded(uint32_t index, long bytes);
    virtual off_t seek(int fd, off_t offset, int whence, uint32_t index = 0) = 0;

    static MonitorFile *addNewMonitorFile(MonitorFile::Type type, std::string fileName, std::string metaName, int fd, bool open = true);
    static bool removeMonitorFile(std::string fileName);
    static bool removeMonitorFile(MonitorFile *file);
    static MonitorFile *lookUpMonitorFile(std::string fileName);
    // After a rename of `from` to `to`: a file open under `from` goes by `to` from
    // now on, unless one is open under `to` as well. Returns whether it does;
    // open says whether a file was open under `from`.
    static bool renameMonitorFile(const std::string &from, const std::string &to, bool &open);
    // Whether the base name of path matches one of DATALIFE_FILE_PATTERNS.
    static bool matchesPatterns(const std::string &path);
    // For the fork handlers in Lib.cpp, called with the file registry's writer
    // lock held: take, and release, the position lock of every file. No thread
    // is then adding a position at the moment of the fork, and the child's copy
    // of each lock is free.
    static void lockFilePositionsForFork();
    static void unlockFilePositionsForFork();

    MonitorFile::Type type();
    std::string name();
    std::string metaName();
    uint64_t blkSize();
    bool compress();
    bool prefetch();
    virtual bool active();
    bool eof(uint32_t index);
    // Whether the file was a regular file when it was first opened. I/O on other
    // kinds, such as FIFOs, can block until another thread acts.
    bool regularFile();
    // Whether close() reports this file: its name matches a pattern, or did
    // before the file was renamed.
    bool traced();
  protected:
    // Gives the file its new name, and what was recorded under the old one.
    // Called with the registry of files locked.
    virtual void renameTo(const std::string &name) = 0;

    // The names change when the file is renamed, with the registry of files
    // and trackFileStatLock() (TrackFile.h) both locked. Read them with either
    // locked, or through name() and metaName(), which lock the second.
    std::string findMetaParam(std::string param, std::string server, bool required);
    bool readMetaInfo();
    

    MonitorFile::Type _type;
    std::string _name;
    std::string _metaName;
    bool _traced; // matched a pattern under a name it no longer has

    // Guards adding a position. The fork prepare handler takes it for every
    // file, so a thread that adds a position has it only for an update in
    // memory: it takes no other DataLife lock meanwhile, and the program's
    // signal handlers, except those of the six fault signals (SIGSEGV and the
    // like), do not run on it (see newFilePosIndex()). Counted, like the other
    // locks the prepare handler takes.
    CountedMutex _fpMutex;
    FilePositions _filePos;
    FilePositions _streamRecorded; // for each position, streamRecorded() + 1
    std::vector<bool> _eof;

    //Properties from meta data file
    bool _compress;
    uint32_t _prefetch; //Adding the option to prefetch or not a particular file
    uint64_t _blkSize;

    uint64_t _initMetaTime;

    std::atomic_bool _active; //if the connections are up
    std::vector<Connection *> _connections;

  private:
    int _fd;
    bool _regularFile;
};

#endif /* MonitorFile_H_ */