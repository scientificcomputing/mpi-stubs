# 3.17 for MACHO_COMPATIBILITY_VERSION and MACHO_CURRENT_VERSION.
cmake_minimum_required(VERSION 3.17)
project(mpistub LANGUAGES C CXX Fortran)

# Source files
set(MPI_STUB_SOURCES src/mpi.c src/mpi.f90)

# Tell CMake where to put the generated .mod file during build and install
set(CMAKE_Fortran_MODULE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/mod)

# Build as a shared library
add_library(mpistub SHARED ${MPI_STUB_SOURCES})

# MPI-5.0 Section 21.2.1 names the ABI library "mpi_abi". Its version is the ABI's major version,
# MPI_ABI_VERSION in mpi.h, as in MPICH, Open MPI and the MPI Forum's reference stubs
# (mpi-forum/mpi-abi-stubs). The library is then libmpi_abi.so.1 on Linux and libmpi_abi.1.dylib
# on macOS, so a program built against another MPI-5 ABI library loads this one too.
# On macOS, dyld also compares Mach-O versions: a program needs a library whose compatibility
# version is at least that of the library it was linked against. MPICH builds libmpi_abi with
# libtool version 1:0:0, which libtool turns into compatibility version 2 and current version 2.0
# (current + 1). The stub records the same versions, so a program linked against MPICH loads it.
file(STRINGS ${CMAKE_CURRENT_SOURCE_DIR}/include/mpi.h MPI_ABI_VERSION_LINE REGEX "^#define MPI_ABI_VERSION +[0-9]+$")
string(REGEX REPLACE "^#define MPI_ABI_VERSION +" "" MPI_ABI_MAJOR "${MPI_ABI_VERSION_LINE}")
if(NOT MPI_ABI_MAJOR MATCHES "^[0-9]+$")
  message(FATAL_ERROR "No MPI_ABI_VERSION in include/mpi.h")
endif()
set_target_properties(mpistub PROPERTIES
    OUTPUT_NAME "mpi_abi"
    SOVERSION "${MPI_ABI_MAJOR}"
    MACHO_COMPATIBILITY_VERSION 2
    MACHO_CURRENT_VERSION 2.0
    C_STANDARD 11
    C_STANDARD_REQUIRED YES
)
# On Windows, the DLL is mpi_abi.dll without MinGW's "lib" prefix, the name that mpi4py and the
# reference stubs load. The import library keeps the prefix, libmpi_abi.dll.a, so -lmpi_abi links.
if(WIN32)
  set_target_properties(mpistub PROPERTIES PREFIX "")
endif()

# Setup include directories
target_include_directories(mpistub PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

# Create standard CMake namespace aliases
add_library(MPI::MPI_C ALIAS mpistub)
add_library(MPI::MPI_CXX ALIAS mpistub)

include(GNUInstallDirs)

# ==============================================================================
# WRAPPER GENERATION
# ==============================================================================

# Use $0 to resolve the base directory at runtime so scripts are relocatable in Python wheels
set(SCRIPT_BASE "#!/bin/sh\nDIR=\"$( cd \"$( dirname \"$0\" )/..\" && pwd )\"\n")

set(WRAPPER_SCRIPT_C "${SCRIPT_BASE}exec \"${CMAKE_C_COMPILER}\" -I\"$DIR/${CMAKE_INSTALL_INCLUDEDIR}\" \"$@\" -L\"$DIR/${CMAKE_INSTALL_LIBDIR}\" -Wl,-rpath,\"$DIR/${CMAKE_INSTALL_LIBDIR}\" -lmpi_abi\n")
set(WRAPPER_SCRIPT_CXX "${SCRIPT_BASE}exec \"${CMAKE_CXX_COMPILER}\" -I\"$DIR/${CMAKE_INSTALL_INCLUDEDIR}\" \"$@\" -L\"$DIR/${CMAKE_INSTALL_LIBDIR}\" -Wl,-rpath,\"$DIR/${CMAKE_INSTALL_LIBDIR}\" -lmpi_abi\n")
set(WRAPPER_SCRIPT_FC "${SCRIPT_BASE}exec gfortran -I\"$DIR/${CMAKE_INSTALL_INCLUDEDIR}\" \"$@\" -L\"$DIR/${CMAKE_INSTALL_LIBDIR}\" -Wl,-rpath,\"$DIR/${CMAKE_INSTALL_LIBDIR}\" -lmpi_abi\n")

# Copy the physical mpiexec script and FORCE Unix line endings (LF)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/bin/mpiexec ${CMAKE_CURRENT_BINARY_DIR}/mpiexec NEWLINE_STYLE LF)



file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/mpicc ${WRAPPER_SCRIPT_C})
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/mpicxx ${WRAPPER_SCRIPT_CXX})
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/mpif90 ${WRAPPER_SCRIPT_FC})


# Ensure the generated scripts are executable
file(CHMOD ${CMAKE_CURRENT_BINARY_DIR}/mpicc PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
file(CHMOD ${CMAKE_CURRENT_BINARY_DIR}/mpicxx PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
file(CHMOD ${CMAKE_CURRENT_BINARY_DIR}/mpif90 PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
file(CHMOD ${CMAKE_CURRENT_BINARY_DIR}/mpiexec PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)

# ==============================================================================
# INSTALLATION
# ==============================================================================

install(TARGETS mpistub
    EXPORT MPIStubTargets
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

install(FILES 
    include/mpi.h 
    include/mpif.h 
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

install(PROGRAMS 
    ${CMAKE_CURRENT_BINARY_DIR}/mpicc
    ${CMAKE_CURRENT_BINARY_DIR}/mpicxx
    ${CMAKE_CURRENT_BINARY_DIR}/mpif90
    ${CMAKE_CURRENT_BINARY_DIR}/mpiexec
    DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/mod/ 
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR} 
        OPTIONAL)

# --- Testing ---
# Tests are off by default, so package builds (pip wheel, Docker, emscripten-forge) skip them.
# Enable with -DBUILD_TESTING=ON. The tests directory can also be configured on its own against
# an installed MPI; see tests/CMakeLists.txt.
option(BUILD_TESTING "Build the mpi-stubs tests" OFF)
include(CTest)
if(BUILD_TESTING)
  add_subdirectory(tests)
endif()
