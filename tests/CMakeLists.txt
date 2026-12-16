cmake_minimum_required(VERSION 3.15)

project(mpi-stubs-tests LANGUAGES C)

# Two ways to build these tests:
#
# 1. From the top-level project with -DBUILD_TESTING=ON: the tests link the stub library built
#    in the same tree (MPI::MPI_C is an alias of the mpistub target).
#
# 2. Standalone, against any installed MPI (the stub, an MPI-5 ABI library, MPICH, Open MPI),
#    using FindMPI's MPI::MPI_C, in one of three ways:
#    a. Use the MPI compiler wrapper as the C compiler:
#         cmake -S tests -B build-tests -DCMAKE_C_COMPILER=<prefix>/bin/mpicc
#    b. Let FindMPI ask the wrapper for its flags (outside Windows, where CMake can run it):
#         cmake -S tests -B build-tests -DMPI_C_COMPILER=<prefix>/bin/mpicc
#    c. Point FindMPI at the header and library directly:
#         cmake -S tests -B build-tests -DMPI_C_HEADER_DIR=<prefix>/include \
#               -DMPI_C_LIB_NAMES=mpi_abi -DMPI_mpi_abi_LIBRARY=<library>
#       where <library> is <prefix>/lib/libmpi_abi.so on Linux, <prefix>/lib/libmpi_abi.dylib
#       on macOS, and the import library <prefix>/lib/libmpi_abi.dll.a on Windows (MinGW).
#    Tests labelled "stub" check behaviour specific to the stub (for example the granted thread
#    level); exclude them when testing another MPI with `ctest -LE stub`.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  include(CTest)
  find_package(MPI REQUIRED COMPONENTS C)
endif()

# mpi_stubs_add_test_executable(<name> <source>): a C test program linked against MPI.
function(mpi_stubs_add_test_executable name source)
  add_executable(${name} ${source})
  target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(${name} PRIVATE MPI::MPI_C)
  # Windows has no RPATH: a program finds a DLL only in its own directory or on PATH. When the
  # tests build with the stub, put each test program in the directory that holds the stub DLL.
  if(WIN32 AND TARGET mpistub)
    set_target_properties(${name} PROPERTIES RUNTIME_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:mpistub>)
  endif()
endfunction()

# Basic sanity checks across init, point-to-point, collectives, attributes, file I/O and finalize.
# Stub-specific: expects MPI_THREAD_SINGLE and uses an attribute key without creating it.
mpi_stubs_add_test_executable(test_mpi_stub test_mpi_stub.c)
add_test(NAME MPIStubSanityCheck COMMAND test_mpi_stub)
set_tests_properties(MPIStubSanityCheck PROPERTIES LABELS "stub")

# Thread support level: one process per initialization path (MPI can be initialized only once).
# Stub-specific: a thread-compliant MPI may grant more than MPI_THREAD_SINGLE.
mpi_stubs_add_test_executable(test_thread_level test_thread_level.c)
foreach(mode IN ITEMS init single funneled multiple invalid)
  add_test(NAME ThreadLevel.${mode} COMMAND test_thread_level ${mode})
  set_tests_properties(ThreadLevel.${mode} PROPERTIES LABELS "stub")
endforeach()

# Request cancellation, status fields, and dist-graph degrees and neighbourhood collectives.
# Stub-specific: one test builds a dist-graph whose in-degree exceeds its out-degree, which
# another MPI may reject or deadlock on, and one test sizes its loop to the stub's request queue.
# Others expect the stub's error codes, and one uses up all of the stub's communicator ids.
mpi_stubs_add_test_executable(test_neighbor_cancel test_neighbor_cancel.c)
add_test(NAME NeighborAndCancel COMMAND test_neighbor_cancel)
set_tests_properties(NeighborAndCancel PROPERTIES LABELS "stub")

# Rooted collectives: a root that is not a rank gives MPI_ERR_ROOT before any buffer is read.
# Portable: the test needs one process and sets MPI_ERRORS_RETURN.
mpi_stubs_add_test_executable(test_collective_root test_collective_root.c)
add_test(NAME CollectiveRoot COMMAND test_collective_root)

# Cartesian, graph and distributed-graph topologies: the queries, and the neighbourhood
# collectives on them. Portable: the test needs one process and sets MPI_ERRORS_RETURN.
mpi_stubs_add_test_executable(test_topology test_topology.c)
add_test(NAME Topology COMMAND test_topology)

# Info objects, object names, the *_get_info functions, MPI_Session_get_pset_info and the
# guided communicator splits. Portable: the test needs one process and sets MPI_ERRORS_RETURN.
mpi_stubs_add_test_executable(test_info_names test_info_names.c)
add_test(NAME InfoNames COMMAND test_info_names)

# Attribute caching on communicators, datatypes and windows: keyvals, the copy and delete
# callbacks, and the deletion of MPI_COMM_SELF attributes by MPI_Finalize. Portable: the
# test needs one process and sets MPI_ERRORS_RETURN.
mpi_stubs_add_test_executable(test_attributes test_attributes.c)
add_test(NAME Attributes COMMAND test_attributes)

# Point-to-point communication with itself: message order, probes and matched probes,
# truncation, MPI_PROC_NULL, synchronous sends, cancellation, persistent requests and the
# completion functions. Portable: the test needs one process and sets MPI_ERRORS_RETURN.
mpi_stubs_add_test_executable(test_p2p test_p2p.c)
add_test(NAME PointToPoint COMMAND test_p2p)

# A blocking call that could never complete fails with MPI_ERR_OTHER.
# Stub-specific: another MPI would block forever.
mpi_stubs_add_test_executable(test_p2p_deadlock test_p2p_deadlock.c)
add_test(NAME PointToPointDeadlock COMMAND test_p2p_deadlock)
set_tests_properties(PointToPointDeadlock PROPERTIES LABELS "stub")

# Datatypes: the sizes of the predefined datatypes, the type maps, envelopes and contents
# of the constructors, packing, "external32", and messages, collectives, persistent requests
# and file I/O with datatypes that have gaps. Portable: the test needs one process and sets
# MPI_ERRORS_RETURN. Datatype.stub also checks the stub's answers to erroneous calls and the
# alignment of the 16-byte Fortran types, which the standard leaves open.
mpi_stubs_add_test_executable(test_datatype test_datatype.c)
add_test(NAME Datatype COMMAND test_datatype)
add_test(NAME Datatype.stub COMMAND test_datatype stub)
set_tests_properties(Datatype.stub PROPERTIES LABELS "stub")

# Groups: size and rank, the set operations, inclusion and exclusion by ranks and ranges,
# the translation of ranks, and communicators made from an empty group. Portable: the test
# needs one process. Group.stub also checks the stub's answers to erroneous calls.
mpi_stubs_add_test_executable(test_group test_group.c)
add_test(NAME Group COMMAND test_group)
add_test(NAME Group.stub COMMAND test_group stub)
set_tests_properties(Group.stub PROPERTIES LABELS "stub")

# One-sided communication: window attributes of every flavor, put and get through datatypes
# with gaps, the accumulate operations, fetch-and-op, compare-and-swap, request-based
# operations, dynamic windows, and MPI_Reduce_local with predefined and user operations.
# Portable: the test needs one process. RMA.stub also checks the stub's answers to erroneous
# calls.
mpi_stubs_add_test_executable(test_rma test_rma.c)
add_test(NAME RMA COMMAND test_rma)
add_test(NAME RMA.stub COMMAND test_rma stub)
set_tests_properties(RMA.stub PROPERTIES LABELS "stub")

# Persistent collectives: every collective moves its data at each MPI_Start, with the
# displacements of the v and w variants, and the request is inactive before a start and
# after each completion. Portable: the test needs one process.
# PersistentCollective.stub also checks the stub's answers to erroneous calls.
mpi_stubs_add_test_executable(test_persistent_collective test_persistent_collective.c)
add_test(NAME PersistentCollective COMMAND test_persistent_collective)
add_test(NAME PersistentCollective.stub COMMAND test_persistent_collective stub)
set_tests_properties(PersistentCollective.stub PROPERTIES LABELS "stub")

# Collectives in which every process sends and receives, and the neighbourhood collectives:
# each in its blocking, nonblocking and persistent forms, with int and with large counts, and
# with MPI_IN_PLACE where allowed. Every element of the receive buffer is checked. The
# large-count forms of the v and w variants take absolute addresses as displacements, which
# exceed INT_MAX on 64-bit Linux and macOS. Portable: the test needs one process.
# Collectives.stub also checks that MPI_Exscan leaves its receive buffer untouched.
mpi_stubs_add_test_executable(test_collectives test_collectives.c)
add_test(NAME Collectives COMMAND test_collectives)
add_test(NAME Collectives.stub COMMAND test_collectives stub)
set_tests_properties(Collectives.stub PROPERTIES LABELS "stub")

# Partitioned communication: partitions arrive only when the send partitions they need are
# ready, with different numbers of partitions on the two sides and with derived datatypes;
# requests are reusable, and sends and receives match in the order of their initialization.
# Portable: the test needs one process. Partitioned.stub also checks the stub's answers to
# erroneous calls.
mpi_stubs_add_test_executable(test_partitioned test_partitioned.c)
add_test(NAME Partitioned COMMAND test_partitioned)
add_test(NAME Partitioned.stub COMMAND test_partitioned stub)
set_tests_properties(Partitioned.stub PROPERTIES LABELS "stub")

# Generalized requests: when the query, free and cancel callbacks run, and which errors the
# calls that run them return. Portable: the test needs one process. Grequest.stub also checks
# the stub's answers to erroneous calls.
mpi_stubs_add_test_executable(test_grequest test_grequest.c)
add_test(NAME Grequest COMMAND test_grequest)
add_test(NAME Grequest.stub COMMAND test_grequest stub)
set_tests_properties(Grequest.stub PROPERTIES LABELS "stub")

# Buffers for buffered mode: attach and detach for the process, communicators and sessions,
# MPI_BUFFER_AUTOMATIC, the flush functions, and buffered sends. Portable: the test needs one
# process. Buffer.stub also checks the stub's answers to erroneous calls.
mpi_stubs_add_test_executable(test_buffer test_buffer.c)
add_test(NAME Buffer COMMAND test_buffer)
add_test(NAME Buffer.stub COMMAND test_buffer stub)
set_tests_properties(Buffer.stub PROPERTIES LABELS "stub")

# File I/O: file properties, views with gaps, the file pointers, seeking, nonblocking and
# split collective accesses, MPI_MODE_APPEND, MPI_MODE_DELETE_ON_CLOSE and
# MPI_Register_datarep. Portable: the test needs one process. FileIO.stub also checks the
# stub's error classes and its answers to erroneous calls.
mpi_stubs_add_test_executable(test_file_io test_file_io.c)
add_test(NAME FileIO COMMAND test_file_io)
add_test(NAME FileIO.stub COMMAND test_file_io stub)
set_tests_properties(FileIO.stub PROPERTIES LABELS "stub")

# Error handling: the predefined error classes, the error classes, codes and strings a user
# adds and removes, MPI_LASTUSEDCODE, error handlers on communicators, windows, files and
# sessions, and the process sets of a session. Portable: the test needs one process.
# Errors.stub also checks the stub's answers to erroneous calls and the values of user error
# codes, which the standard leaves open. Errors.fatal checks that MPI_ERRORS_ARE_FATAL ends
# the process with the error string, and Errors.fatal_user that it ends it with a nonzero
# exit status for a user error class.
mpi_stubs_add_test_executable(test_errors test_errors.c)
add_test(NAME Errors COMMAND test_errors)
add_test(NAME Errors.stub COMMAND test_errors stub)
add_test(NAME Errors.fatal COMMAND test_errors fatal)
set_tests_properties(Errors.stub PROPERTIES LABELS "stub")
add_test(NAME Errors.fatal_user COMMAND test_errors fatal_user)
set_tests_properties(Errors.fatal_user PROPERTIES WILL_FAIL TRUE)
set_tests_properties(Errors.fatal PROPERTIES
  PASS_REGULAR_EXPRESSION "MPI error 16: MPI_ERR_OTHER"
  FAIL_REGULAR_EXPRESSION "returned")

# MPI_Comm_spawn and MPI_Comm_spawn_multiple fail with MPI_ERR_SPAWN.
# Stub-specific: another MPI may start the processes.
mpi_stubs_add_test_executable(test_spawn test_spawn.c)
add_test(NAME Spawn COMMAND test_spawn)
set_tests_properties(Spawn PROPERTIES LABELS "stub")

# The Fortran kinds MPI_ADDRESS_KIND, MPI_OFFSET_KIND and MPI_COUNT_KIND have the sizes of
# MPI_Aint, MPI_Offset and MPI_Count, in mpif.h and in the mpi module. Only with the stub's own
# Fortran layer, built in the same tree; Windows test programs go next to the stub DLL.
if(TARGET mpistub AND MPI_STUBS_ENABLE_FORTRAN)
  add_executable(test_fortran_kinds test_fortran_kinds.f90 test_fortran_kinds_c.c)
  target_link_libraries(test_fortran_kinds PRIVATE mpistub)
  if(WIN32)
    set_target_properties(test_fortran_kinds PROPERTIES RUNTIME_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:mpistub>)
  endif()
  add_test(NAME FortranKinds COMMAND test_fortran_kinds)
endif()

# mpi.h compiles without warnings under strict flags, in C and, when the project has C++, in C++.
# Projects that include it, such as HDF5 with -Wredundant-decls, would otherwise warn in every
# file. The flags turn warnings into errors, so a regression fails the build.
set(MPI_STUBS_HEADER_FLAGS -Wall -Wextra -Wpedantic -Wredundant-decls -Werror)
mpi_stubs_add_test_executable(test_header test_header.c)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(test_header PRIVATE ${MPI_STUBS_HEADER_FLAGS}
                         $<$<C_COMPILER_ID:Clang,AppleClang>:-Wnewline-eof>)
endif()
add_test(NAME HeaderWarnings.C COMMAND test_header)
get_property(MPI_STUBS_LANGUAGES GLOBAL PROPERTY ENABLED_LANGUAGES)
if("CXX" IN_LIST MPI_STUBS_LANGUAGES)
  mpi_stubs_add_test_executable(test_header_cxx test_header.cpp)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_header_cxx PRIVATE ${MPI_STUBS_HEADER_FLAGS}
                           $<$<CXX_COMPILER_ID:Clang,AppleClang>:-Wnewline-eof>)
  endif()
  add_test(NAME HeaderWarnings.CXX COMMAND test_header_cxx)
endif()

# ABI properties: the versions, the layout of MPI_Status, predefined handles below 1024 and created
# handles above, and the toint/fromint conversions of every handle type. test_abi_handles.h lists
# the predefined handles of the mpi.h in use: the stub's in the same tree, otherwise the one that
# FindMPI found. Abi.stub also checks that toint returns a predefined constant's own value.
if(TARGET mpistub)
  set(MPI_STUBS_ABI_HEADER ${CMAKE_CURRENT_SOURCE_DIR}/../include/mpi.h)
else()
  find_file(MPI_STUBS_ABI_HEADER mpi.h HINTS ${MPI_C_HEADER_DIR} ${MPI_C_INCLUDE_DIRS} NO_DEFAULT_PATH)
endif()
if(MPI_STUBS_ABI_HEADER AND EXISTS "${MPI_STUBS_ABI_HEADER}")
  set(handle_regex "^#define (MPI_[A-Z0-9_]+) +\\(\\(MPI_(Comm|Datatype|Errhandler|File|Group|Info|Message|Op|Request|Session|Win)\\)0x[0-9A-Fa-f]+\\)")
  file(STRINGS "${MPI_STUBS_ABI_HEADER}" handle_lines REGEX "${handle_regex}")
  set(handles "/* Generated by tests/CMakeLists.txt from ${MPI_STUBS_ABI_HEADER}. */\n")
  foreach(line IN LISTS handle_lines)
    string(REGEX REPLACE "${handle_regex}.*" "ABI_HANDLE(\\1)\n" entry "${line}")
    string(APPEND handles "${entry}")
  endforeach()
  file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/test_abi_handles.h "${handles}")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${MPI_STUBS_ABI_HEADER}")
  mpi_stubs_add_test_executable(test_abi test_abi.c)
  target_include_directories(test_abi PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
  add_test(NAME Abi COMMAND test_abi)
  add_test(NAME Abi.stub COMMAND test_abi stub)
  set_tests_properties(Abi.stub PROPERTIES LABELS "stub")
else()
  message(STATUS "mpi.h not found: the ABI test is not built")
endif()

# The stub's mpiexec: one process, an error for more, and the options it honours or skips.
# Only with the stub built in the same tree, and where a POSIX shell can run the script.
find_program(MPI_STUBS_SH sh)
if(TARGET mpistub AND MPI_STUBS_SH)
  add_test(NAME Mpiexec COMMAND ${MPI_STUBS_SH} ${CMAKE_CURRENT_SOURCE_DIR}/test_mpiexec.sh
           ${CMAKE_BINARY_DIR}/mpiexec)
  set_tests_properties(Mpiexec PROPERTIES LABELS "stub")
endif()
