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

cmake_minimum_required(VERSION 2.8...3.27)
project(DataLife-FlowMonitor)

#****************************************************************************
# Options
#****************************************************************************

# Compiler
message(STATUS "CMAKE_CXX_COMPILER: ${CMAKE_CXX_COMPILER}")
set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall -pedantic -pthread -g -Wl,--no-as-needed -ldl -fPIC")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -ftls-model=global-dynamic -fPIC ")

# Input dir
option(INPUT_DIR "Default input directory" ON)
if(INPUT_DIR)
    set(INPUT_DIR_PATH "${CMAKE_BINARY_DIR}/inputs")
    add_definitions(-DINPUTS_DIR="${CMAKE_BINARY_DIR}/inputs")
else()
    set(INPUT_DIR_PATH ".")
endif()

# Compiling Mode
# Set a default build type if none was specified
set(default_build_type "Release")
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    message("IN DEBUG MODE")
    add_compile_options(-g -O0)
    add_compile_definitions(LIBDEBUG)
else()
    message("IN RELEASE MODE")
    add_compile_options(-g -O3)
endif()

# Datalife Options
option(GATHERSTAT "Gather statistics" OFF)
if(GATHERSTAT)
    add_compile_definitions(GATHERSTAT)
endif()
option(BLK_IDX "Block Index" OFF)
if(BLK_IDX)
    add_compile_definitions(BLK_IDX)
endif()
option(INT_DOT "Intercept .dot files" OFF)
if(INT_DOT)
    add_compile_definitions(INT_DOT)
endif()

option(TIMER_JSON "Log timer data in JSON format (default to stdout)" OFF)
if(TIMER_JSON)
    add_compile_definitions(TIMER_JSON)
endif()

# The PORTUS telemeter's client library, linked into the monitor (src/). Off
# by default, and then nothing of it is looked for, compiled or linked.
# PORTUS_TELEMETER_ROOT is a folder with the library's header in include/ and
# its three static archives in lib/, as the telemeter's build installs them.
option(PORTUS_TELEMETER "Link the PORTUS telemeter's client library into the monitor" OFF)
if(PORTUS_TELEMETER)
    set(PORTUS_TELEMETER_ROOT "" CACHE PATH "Folder with the PORTUS telemeter's client library: include/ and lib/")
    if(NOT PORTUS_TELEMETER_ROOT)
        message(FATAL_ERROR "PORTUS_TELEMETER is on and PORTUS_TELEMETER_ROOT is not given: name the folder that holds the client library's include/ and lib/.")
    endif()
    get_filename_component(PORTUS_TELEMETER_ROOT_FULL "${PORTUS_TELEMETER_ROOT}" ABSOLUTE)
    set(PORTUS_TELEMETER_INCLUDE_DIR "${PORTUS_TELEMETER_ROOT_FULL}/include")
    # In the order a static link needs: who uses comes before who is used.
    set(PORTUS_TELEMETER_ARCHIVE_NAMES libportus_telemeter_client.a libtelemeter_schema.a libtelemeter_nanopb.a)
    if(NOT EXISTS "${PORTUS_TELEMETER_INCLUDE_DIR}/portus_telemeter_client.h" OR IS_DIRECTORY "${PORTUS_TELEMETER_INCLUDE_DIR}/portus_telemeter_client.h")
        message(FATAL_ERROR "PORTUS_TELEMETER is on and ${PORTUS_TELEMETER_INCLUDE_DIR}/portus_telemeter_client.h is not there.")
    endif()
    set(PORTUS_TELEMETER_ARCHIVES "")
    foreach(archive ${PORTUS_TELEMETER_ARCHIVE_NAMES})
        if(NOT EXISTS "${PORTUS_TELEMETER_ROOT_FULL}/lib/${archive}" OR IS_DIRECTORY "${PORTUS_TELEMETER_ROOT_FULL}/lib/${archive}")
            message(FATAL_ERROR "PORTUS_TELEMETER is on and ${PORTUS_TELEMETER_ROOT_FULL}/lib/${archive} is not there.")
        endif()
        list(APPEND PORTUS_TELEMETER_ARCHIVES "${PORTUS_TELEMETER_ROOT_FULL}/lib/${archive}")
    endforeach()
    # The same names, as the linker takes them to keep what the archives define inside the monitor.
    string(REPLACE ";" ":" PORTUS_TELEMETER_ARCHIVES_KEPT_IN "${PORTUS_TELEMETER_ARCHIVE_NAMES}")
    message(STATUS "PORTUS telemeter client library: ${PORTUS_TELEMETER_ROOT_FULL}")
    # For the settings that the whole library has one of (inc/Config.h).
    set(CMAKE_CXX_STANDARD 17)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
endif()

#****************************************************************************
# 
#****************************************************************************

set(LIB_PATH "${CMAKE_BINARY_DIR}/src/libmonitor.so")

# tallent:
#   CMAKE_SOURCE_DIR: source dir of any top level (outer) 'project' command
#   PROJECT_SOURCE_DIR: source dir of most recent 'project' command
SET(MONITOR_INC_DIR ${PROJECT_SOURCE_DIR}/inc)

add_subdirectory(src)
