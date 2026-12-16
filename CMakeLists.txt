# 3.17 for MACHO_COMPATIBILITY_VERSION and MACHO_CURRENT_VERSION.
cmake_minimum_required(VERSION 3.17)
# The version comes from pyproject.toml, so that the Python package, the CMake package and the
# pkg-config files give the same one: from scikit-build-core when it runs the build, otherwise read
# from the file. CMake versions are numeric, so a suffix such as rc1 or .dev0 is dropped.
if(DEFINED SKBUILD_PROJECT_VERSION)
  set(MPI_STUBS_VERSION "${SKBUILD_PROJECT_VERSION}")
else()
  file(STRINGS ${CMAKE_CURRENT_SOURCE_DIR}/pyproject.toml MPI_STUBS_VERSION
       REGEX "^version *= *[\"'][0-9]" LIMIT_COUNT 1)
endif()
string(REGEX MATCH "[0-9]+(\\.[0-9]+)*" MPI_STUBS_VERSION "${MPI_STUBS_VERSION}")
if(NOT MPI_STUBS_VERSION)
  message(FATAL_ERROR "No version in pyproject.toml")
endif()
project(mpistub VERSION ${MPI_STUBS_VERSION} LANGUAGES C CXX)
# Before any use of CMAKE_INSTALL_<dir>, such as the installed include directory of the library.
include(GNUInstallDirs)

# The Fortran layer (mpif.h, the mpi module and mpif90) is optional, because the MPI-5 ABI covers
# C only and emscripten has no Fortran compiler. It is on by default when CMake finds a Fortran
# compiler, except under emscripten; with -DMPI_STUBS_ENABLE_FORTRAN=ON, a missing compiler is an
# error. The C library always defines the Fortran sentinels and the mpi_*_ entry points, so it
# links without any Fortran object.
include(CheckLanguage)
check_language(Fortran)
if(CMAKE_Fortran_COMPILER AND NOT EMSCRIPTEN)
  set(MPI_STUBS_FORTRAN_DEFAULT ON)
else()
  set(MPI_STUBS_FORTRAN_DEFAULT OFF)
endif()
option(MPI_STUBS_ENABLE_FORTRAN "Build the Fortran layer: mpif.h, the mpi module and mpif90"
       ${MPI_STUBS_FORTRAN_DEFAULT})
message(STATUS "mpi-stubs: Fortran layer ${MPI_STUBS_ENABLE_FORTRAN}")

set(MPI_STUB_SOURCES src/mpi.c)
if(MPI_STUBS_ENABLE_FORTRAN)
  enable_language(Fortran)
  list(APPEND MPI_STUB_SOURCES src/mpi.f90)
  # Tell CMake where to put the generated .mod file during build and install
  set(CMAKE_Fortran_MODULE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/mod)

  # mpif.h is generated from include/mpif.h.in. MPI_ADDRESS_KIND, MPI_OFFSET_KIND and
  # MPI_COUNT_KIND must be integer kinds as wide as MPI_Aint, MPI_Offset and MPI_Count, which
  # depend on the target: MPI_Aint has 4 bytes on wasm32. check_type_size only compiles, so it
  # works when cross-compiling. A kind is written as SELECTED_INT_KIND(r), the smallest kind
  # with r decimal digits, because kind numbers equal byte counts only by convention.
  include(CheckTypeSize)
  set(CMAKE_REQUIRED_INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/include)
  set(CMAKE_EXTRA_INCLUDE_FILES mpi.h)
  foreach(kind ADDRESS:MPI_Aint OFFSET:MPI_Offset COUNT:MPI_Count)
    string(REPLACE ":" ";" kind "${kind}")
    list(GET kind 0 name)
    list(GET kind 1 ctype)
    check_type_size(${ctype} MPI_STUBS_SIZEOF_${ctype} LANGUAGE C)
    if(MPI_STUBS_SIZEOF_${ctype} EQUAL 4)
      set(MPI_STUBS_${name}_KIND "SELECTED_INT_KIND(9)")
    elseif(MPI_STUBS_SIZEOF_${ctype} EQUAL 8)
      set(MPI_STUBS_${name}_KIND "SELECTED_INT_KIND(18)")
    else()
      message(FATAL_ERROR "${ctype} has ${MPI_STUBS_SIZEOF_${ctype}} bytes; mpif.h supports 4 or 8")
    endif()
    message(STATUS "mpi-stubs: MPI_${name}_KIND = ${MPI_STUBS_${name}_KIND}, for ${MPI_STUBS_SIZEOF_${ctype}}-byte ${ctype}")
  endforeach()
  unset(CMAKE_REQUIRED_INCLUDES)
  unset(CMAKE_EXTRA_INCLUDE_FILES)
  configure_file(include/mpif.h.in ${CMAKE_CURRENT_BINARY_DIR}/include/mpif.h @ONLY)
endif()

# Shared by default, static under emscripten, where packages link a static libmpi_abi.a into the
# program. -DBUILD_SHARED_LIBS=ON or OFF overrides the default. The code is position independent
# either way, so that a static library can go into a Python extension module.
if(EMSCRIPTEN)
  option(BUILD_SHARED_LIBS "Build libmpi_abi as a shared library" OFF)
else()
  option(BUILD_SHARED_LIBS "Build libmpi_abi as a shared library" ON)
endif()
add_library(mpistub ${MPI_STUB_SOURCES})
set_target_properties(mpistub PROPERTIES POSITION_INDEPENDENT_CODE ON)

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
# A static library keeps the prefix too: libmpi_abi.a.
if(WIN32 AND BUILD_SHARED_LIBS)
  set_target_properties(mpistub PROPERTIES PREFIX "")
endif()

# Setup include directories
target_include_directories(mpistub PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
# The generated mpif.h, for src/mpi.f90 and for Fortran tests in the build tree.
if(MPI_STUBS_ENABLE_FORTRAN)
  target_include_directories(mpistub PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>)
endif()

# Create standard CMake namespace aliases
add_library(MPI::MPI_C ALIAS mpistub)
add_library(MPI::MPI_CXX ALIAS mpistub)

# ==============================================================================
# WRAPPER GENERATION
# ==============================================================================

# cmake/mpicc.in is the template for mpicc, mpicxx and mpif90, and for mpicc_abi and mpicxx_abi,
# the names MPI-5.0 implementations give their ABI wrappers. The scripts find the installation from
# their own location, so an installation can move (as in a Python wheel). The _abi names are copies,
# not symbolic links, because a wheel cannot hold links.
# Relative install directories are taken from the script's prefix; absolute ones are kept.
foreach(dir INCLUDEDIR LIBDIR BINDIR)
  if(IS_ABSOLUTE "${CMAKE_INSTALL_${dir}}")
    set(WRAPPER_${dir} "\"${CMAKE_INSTALL_${dir}}\"")
  else()
    set(WRAPPER_${dir} "$prefix/${CMAKE_INSTALL_${dir}}")
  endif()
endforeach()
# A program records the library's directory only when the library is shared. Windows has no rpath,
# and emscripten links everything into the program.
if(BUILD_SHARED_LIBS AND NOT WIN32 AND NOT EMSCRIPTEN)
  set(WRAPPER_RPATH 1)
else()
  set(WRAPPER_RPATH 0)
endif()

set(MPI_STUBS_WRAPPERS mpicc mpicxx mpicc_abi mpicxx_abi)
if(MPI_STUBS_ENABLE_FORTRAN)
  list(APPEND MPI_STUBS_WRAPPERS mpif90)
endif()
set(MPI_STUBS_SCRIPT_PERMISSIONS
    OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
foreach(WRAPPER_NAME IN LISTS MPI_STUBS_WRAPPERS)
  if(WRAPPER_NAME MATCHES "^mpicc")
    set(WRAPPER_LANGUAGE C)
    set(WRAPPER_VAR CC)
    set(WRAPPER_OPTION cc)
    set(WRAPPER_COMPILER "${CMAKE_C_COMPILER}")
  elseif(WRAPPER_NAME MATCHES "^mpicxx")
    set(WRAPPER_LANGUAGE C++)
    set(WRAPPER_VAR CXX)
    set(WRAPPER_OPTION cxx)
    set(WRAPPER_COMPILER "${CMAKE_CXX_COMPILER}")
  else()
    set(WRAPPER_LANGUAGE Fortran)
    set(WRAPPER_VAR FC)
    set(WRAPPER_OPTION fc)
    set(WRAPPER_COMPILER "${CMAKE_Fortran_COMPILER}")
  endif()
  # configure_file cannot set permissions before CMake 3.19, so configure into a staging
  # directory and copy with permissions. The scripts keep LF line endings on Windows too.
  configure_file(cmake/mpicc.in ${CMAKE_CURRENT_BINARY_DIR}/wrappers/${WRAPPER_NAME} @ONLY NEWLINE_STYLE UNIX)
  file(COPY ${CMAKE_CURRENT_BINARY_DIR}/wrappers/${WRAPPER_NAME}
       DESTINATION ${CMAKE_CURRENT_BINARY_DIR}
       FILE_PERMISSIONS ${MPI_STUBS_SCRIPT_PERMISSIONS})
endforeach()

configure_file(cmake/mpiexec.in ${CMAKE_CURRENT_BINARY_DIR}/wrappers/mpiexec @ONLY NEWLINE_STYLE UNIX)
file(COPY ${CMAKE_CURRENT_BINARY_DIR}/wrappers/mpiexec
     DESTINATION ${CMAKE_CURRENT_BINARY_DIR}
     FILE_PERMISSIONS ${MPI_STUBS_SCRIPT_PERMISSIONS})

# ==============================================================================
# INSTALLATION
# ==============================================================================

# Installed as MPIStubs::mpi_abi in the CMake package below.
set_target_properties(mpistub PROPERTIES EXPORT_NAME mpi_abi)
install(TARGETS mpistub
    EXPORT MPIStubTargets
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(FILES include/mpi.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

foreach(script IN LISTS MPI_STUBS_WRAPPERS ITEMS mpiexec)
  install(PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/${script} DESTINATION ${CMAKE_INSTALL_BINDIR})
endforeach()

if(MPI_STUBS_ENABLE_FORTRAN)
  install(FILES ${CMAKE_CURRENT_BINARY_DIR}/include/mpif.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
  install(DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/mod/
          DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
          OPTIONAL)
endif()

# The CMake package, for find_package(MPIStubs CONFIG). Unlike FindMPI with the compiler wrappers,
# it needs no shell, so it also works with native CMake on Windows.
include(CMakePackageConfigHelpers)
set(MPI_STUBS_CMAKE_DIR ${CMAKE_INSTALL_LIBDIR}/cmake/MPIStubs)
install(EXPORT MPIStubTargets
        NAMESPACE MPIStubs::
        FILE MPIStubsTargets.cmake
        DESTINATION ${MPI_STUBS_CMAKE_DIR})
# MPIStubs_FORTRAN and MPIStubs_SHARED are ON or OFF, whatever spelling the options were given in.
foreach(flag MPI_STUBS_ENABLE_FORTRAN BUILD_SHARED_LIBS)
  if(${flag})
    set(${flag}_VALUE ON)
  else()
    set(${flag}_VALUE OFF)
  endif()
endforeach()
configure_package_config_file(cmake/MPIStubsConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/MPIStubsConfig.cmake
    INSTALL_DESTINATION ${MPI_STUBS_CMAKE_DIR})
# Versions 0.x make no promise of compatibility between minor versions.
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/MPIStubsConfigVersion.cmake
    COMPATIBILITY SameMinorVersion)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/MPIStubsConfig.cmake
              ${CMAKE_CURRENT_BINARY_DIR}/MPIStubsConfigVersion.cmake
        DESTINATION ${MPI_STUBS_CMAKE_DIR})

# pkg-config files: mpi_abi.pc, after the library, and mpi.pc, the generic name that Debian's
# mpi-default-dev also uses. A relative install directory is written relative to the .pc file
# (${pcfiledir}), so the installation can move; an absolute one is kept. With an absolute libdir,
# the .pc files are outside the prefix, so both directories are written as absolute paths.
if(IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}")
  set(PC_INCLUDEDIR "${CMAKE_INSTALL_FULL_INCLUDEDIR}")
  set(PC_LIBDIR "${CMAKE_INSTALL_LIBDIR}")
else()
  foreach(dir INCLUDEDIR LIBDIR)
    if(IS_ABSOLUTE "${CMAKE_INSTALL_${dir}}")
      set(PC_${dir} "${CMAKE_INSTALL_${dir}}")
    else()
      file(RELATIVE_PATH rel "/prefix/${CMAKE_INSTALL_LIBDIR}/pkgconfig" "/prefix/${CMAKE_INSTALL_${dir}}")
      string(REGEX REPLACE "/$" "" rel "${rel}")
      set(PC_${dir} "\${pcfiledir}/${rel}")
    endif()
  endforeach()
endif()
configure_file(cmake/mpi.pc.in ${CMAKE_CURRENT_BINARY_DIR}/mpi.pc @ONLY)
foreach(pc mpi_abi.pc mpi.pc)
  install(FILES ${CMAKE_CURRENT_BINARY_DIR}/mpi.pc RENAME ${pc}
          DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)
endforeach()

# --- Testing ---
# Tests are off by default, so package builds (pip wheel, Docker, emscripten-forge) skip them.
# Enable with -DBUILD_TESTING=ON. The tests directory can also be configured on its own against
# an installed MPI; see tests/CMakeLists.txt.
option(BUILD_TESTING "Build the mpi-stubs tests" OFF)
include(CTest)
if(BUILD_TESTING)
  add_subdirectory(tests)
endif()
