# -*-Mode: cmake;-*-

#*BeginPNNLCopyright*********************************************************
#
# $HeadURL$
# $Id$
#
#***********************************************************EndPNNLCopyright*

#****************************************************************************
# 
#****************************************************************************

SET(MONITOR_INC_DIR ${MONITOR_INC_DIR})
set(MONITOR_HEADERS
    ${MONITOR_INC_DIR}/MonitorPathPolicy.h
    ${MONITOR_INC_DIR}/HeldLocks.h
    ${MONITOR_INC_DIR}/TrackFile.h
    ${MONITOR_INC_DIR}/AtomicHelper.h
    ${MONITOR_INC_DIR}/FcntlReaderWriterLock.h
    ${MONITOR_INC_DIR}/ThreadPool.h
    ${MONITOR_INC_DIR}/BoundedCache.h
    ${MONITOR_INC_DIR}/FileCache.h
    ${MONITOR_INC_DIR}/Timer.h
    ${MONITOR_INC_DIR}/Histogram.h
    ${MONITOR_INC_DIR}/ScalableCache.h
    ${MONITOR_INC_DIR}/ScalableMetaData.h
    ${MONITOR_INC_DIR}/ScalableAllocator.h
    ${MONITOR_INC_DIR}/FileCacheRegister.h
    ${MONITOR_INC_DIR}/PerfectPrefetcher.h
    ${MONITOR_INC_DIR}/Trackable.h
    ${MONITOR_INC_DIR}/Cache.h
    ${MONITOR_INC_DIR}/Prefetcher.h
    ${MONITOR_INC_DIR}/UnboundedCache.h
    ${MONITOR_INC_DIR}/CacheStats.h
    ${MONITOR_INC_DIR}/FilelockCache.h
    ${MONITOR_INC_DIR}/UnixIO.h
    ${MONITOR_INC_DIR}/CacheTypes.h
    ${MONITOR_INC_DIR}/Config.h
    ${MONITOR_INC_DIR}/Loggable.h
    ${MONITOR_INC_DIR}/PriorityThreadPool.h
    ${MONITOR_INC_DIR}/Connection.h
    #${MONITOR_INC_DIR}/MemoryCache.h
    ${MONITOR_INC_DIR}/RSocketAdapter.h
    ${MONITOR_INC_DIR}/ConnectionPool.h
    ${MONITOR_INC_DIR}/Message.h
    ${MONITOR_INC_DIR}/ReaderWriterLock.h
    ${MONITOR_INC_DIR}/SpinLock.h
    ${MONITOR_INC_DIR}/DeltaPrefetcher.h
    ${MONITOR_INC_DIR}/NetworkCache.h
    ${MONITOR_INC_DIR}/lz4.h
    ${MONITOR_INC_DIR}/ReaderWriterLock.h
    ${MONITOR_INC_DIR}/lz4hc.h
    ${MONITOR_INC_DIR}/FcntlCache.h
    #${MONITOR_INC_DIR}/SharedMemoryCache.h
    ${MONITOR_INC_DIR}/xxhash.h
)

set(MONITOR_FILES
    #InputFile.cpp
    #OutputFileInner.cpp
    #OutputFile.cpp
    #LocalFile.cpp
    TrackFile.cpp
    MonitorPathPolicy.cpp
    HeldLocks.cpp
    MonitorFileStream.cpp
    CacheStats.cpp
    Lib.cpp
    PriorityThreadPool.cpp
    RSocketAdapter.cpp
    ThreadPool.cpp
    ReaderWriterLock.cpp
    Timer.cpp
    Connection.cpp
    Loggable.cpp
    Request.cpp
    ConnectionPool.cpp
    Message.cpp
    MonitorFile.cpp
    FileCacheRegister.cpp
    #MemoryCache.cpp
    #BoundedFilelockCache.cpp
    Cache.cpp
    Prefetcher.cpp
    MonitorFileDescriptor.cpp
)

add_library(monitor SHARED ${MONITOR_HEADERS} ${MONITOR_FILES})
#target_link_libraries(monitor ${RDMACM_LIB} ${RT_LIB} ${CURL_LIB} ${SSL_LIB} stdc++fs) 
target_link_libraries(monitor stdc++fs) 
# A symbol nothing defines fails the link here instead of every program that
# preloads the library with LD_BIND_NOW=1. dlsym() is in libdl before glibc 2.34.
target_link_libraries(monitor ${CMAKE_DL_LIBS} -Wl,--no-undefined)
target_include_directories(monitor PUBLIC ${MONITOR_INC_DIR})
# The PORTUS telemeter's client library (the option is in ../CMakeLists.txt).
# Its archives are named by their full paths, so that a shared library of the
# same name is never taken for one, and their names stay inside libmonitor.so:
# a preloaded library's names win over a program's, and a program that carries
# the client library itself must keep its own copy.
if(PORTUS_TELEMETER)
    target_sources(monitor PRIVATE Telemeter.cpp ${MONITOR_INC_DIR}/Telemeter.h)
    target_compile_definitions(monitor PRIVATE PORTUS_TELEMETER)
    target_include_directories(monitor PRIVATE ${PORTUS_TELEMETER_INCLUDE_DIR})
    target_link_libraries(monitor ${PORTUS_TELEMETER_ARCHIVES}
        -Wl,--exclude-libs,${PORTUS_TELEMETER_ARCHIVES_KEPT_IN})
    # Of the monitor's own names, only its hooks are shown.
    set(MONITOR_HOOKS ${CMAKE_CURRENT_SOURCE_DIR}/hooks.map)
    target_link_libraries(monitor "-Xlinker --version-script=\"${MONITOR_HOOKS}\"")
    set_target_properties(monitor PROPERTIES LINK_DEPENDS ${MONITOR_HOOKS})
    # The C++ runtime inside the library, where the compiler has it as an
    # archive that a shared library can take: a program that needs none then
    # does not load one for the monitor's sake. The program's own, where it
    # has one, is not touched, since the names of this one are not shown.
    include(CheckCXXSourceCompiles)
    unset(MONITOR_HAS_STATIC_CXX_RUNTIME CACHE) # looked for at each configuring: it may have been installed since
    set(CMAKE_REQUIRED_FLAGS "-shared -fPIC -static-libstdc++")
    check_cxx_source_compiles("#include <iostream>\nint main() { std::cerr << 1; return 0; }" MONITOR_HAS_STATIC_CXX_RUNTIME)
    unset(CMAKE_REQUIRED_FLAGS)
    if(MONITOR_HAS_STATIC_CXX_RUNTIME)
        target_link_libraries(monitor -static-libstdc++)
    else()
        message(WARNING "The compiler has no static C++ runtime for a shared library. The monitor is built all the same, and each program that loads it also loads libstdc++.so, which makes its start longer. On Red Hat and its relatives the package is libstdc++-static.")
    endif()
endif()
install(TARGETS monitor LIBRARY DESTINATION lib)
 
install(FILES ../datalife-run 
	PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE
	DESTINATION bin)