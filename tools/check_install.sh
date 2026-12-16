#!/usr/bin/env bash
# Install a build of mpi-stubs and check the installed files and the answers of the compiler
# wrappers. Then build and run a program in every way the installation offers: with mpicc and
# mpicc_abi, with a CMake project that uses find_package(MPIStubs), with pkg-config where it is
# installed, and, outside Windows, with a CMake project that finds MPI through mpicc.
#
# Usage: tools/check_install.sh BUILD_DIR PREFIX VARIANT
#   VARIANT is "shared" (shared library and Fortran layer) or "static-no-fortran" (static
#   library, no Fortran layer), as in .github/workflows/test.yml.
set -euo pipefail

build=$1
prefix=$(mkdir -p "$2" && cd "$2" && pwd)
variant=$3

cmake --install "$build" --prefix "$prefix" > /dev/null

failed=0
expect() {  # expect present|absent FILE...
  local want=$1; shift
  for f in "$@"; do
    if [ "$want" = present ] && [ ! -e "$prefix/$f" ]; then
      echo "missing: $f"; failed=1
    elif [ "$want" = absent ] && [ -e "$prefix/$f" ]; then
      echo "unexpected: $f"; failed=1
    fi
  done
}

case "$(uname -s)" in
  Linux) shared_files=(lib/libmpi_abi.so lib/libmpi_abi.so.1) ;;
  Darwin) shared_files=(lib/libmpi_abi.dylib lib/libmpi_abi.1.dylib) ;;
  MINGW* | MSYS* | CYGWIN*) shared_files=(bin/mpi_abi.dll lib/libmpi_abi.dll.a) ;;
  *) echo "unknown system $(uname -s)"; exit 1 ;;
esac
static_files=(lib/libmpi_abi.a)
fortran_files=(bin/mpif90 include/mpif.h include/mpi.mod)

expect present include/mpi.h bin/mpicc bin/mpicxx bin/mpicc_abi bin/mpicxx_abi bin/mpiexec
expect present lib/cmake/MPIStubs/MPIStubsConfig.cmake lib/cmake/MPIStubs/MPIStubsConfigVersion.cmake \
  lib/cmake/MPIStubs/MPIStubsTargets.cmake lib/pkgconfig/mpi.pc lib/pkgconfig/mpi_abi.pc
case "$variant" in
  shared)
    expect present "${shared_files[@]}" "${fortran_files[@]}"
    expect absent "${static_files[@]}"
    ;;
  static-no-fortran)
    expect present "${static_files[@]}"
    expect absent "${shared_files[@]}" "${fortran_files[@]}"
    ;;
  *) echo "unknown variant $variant"; exit 1 ;;
esac

# The wrappers' queries. A shared library outside Windows is found through an rpath.
mpicc=$prefix/bin/mpicc
check_answer() {  # check_answer QUERY EXPECTED
  local got
  got=$("$mpicc" "$1")
  if [ "$got" != "$2" ]; then echo "mpicc $1 gives '$got', expected '$2'"; failed=1; fi
}
# The answers print a directory that contains whitespace in double quotes, which FindMPI reads
# as one word, and then give the rpath as "-Xlinker -rpath -Xlinker <dir>".
case "$prefix" in
  *[[:space:]]*) inc="\"$prefix/include\"" lib="\"$prefix/lib\"" rpath_flag="-Xlinker -rpath -Xlinker \"$prefix/lib\"" ;;
  *) inc=$prefix/include lib=$prefix/lib rpath_flag="-Wl,-rpath,$prefix/lib" ;;
esac
rpath=""
if [ "$variant" = shared ] && [ "${shared_files[0]}" != bin/mpi_abi.dll ]; then
  rpath=$lib
fi
check_answer -showme:libs mpi_abi
check_answer -showme:incdirs "$inc"
check_answer -showme:libdirs "$lib"
check_answer -showme:compile "-I$inc"
check_answer -showme:rpath "$rpath"
if [ -n "$rpath" ]; then
  check_answer -showme:link "-L$lib $rpath_flag -lmpi_abi"
else
  check_answer -showme:link "-L$lib -lmpi_abi"
fi
case "$("$mpicc" -show -c x.c)" in
  *-lmpi_abi*) echo "mpicc -show -c adds link flags when compiling"; failed=1 ;;
esac

# Programs built with the installed wrappers must run. On Windows, they find the DLL on PATH.
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cat > "$work/hello.c" <<'EOF'
#include <mpi.h>
#include <stdio.h>
int main(int argc, char **argv) {
  int major = 0, minor = 0, in = 5, out = 0;
  MPI_Init(&argc, &argv);
  MPI_Abi_get_version(&major, &minor);
  MPI_Allreduce(&in, &out, 1, MPI_INT, MPI_SUM, MPI_COMM_WORLD);
  MPI_Finalize();
  printf("MPI ABI %d.%d, sum %d\n", major, minor, out);
  return (major == MPI_ABI_VERSION && out == 5) ? 0 : 1;
}
EOF
for wrapper in mpicc mpicc_abi; do
  "$prefix/bin/$wrapper" "$work/hello.c" -o "$work/hello-$wrapper"
  PATH="$prefix/bin:$PATH" "$work/hello-$wrapper" || { echo "the program built with $wrapper failed"; failed=1; }
done

windows=no
if [ "${shared_files[0]}" = bin/mpi_abi.dll ]; then windows=yes; fi
# Native Windows programs, such as CMake, take Windows paths.
native_path() { if [ "$windows" = yes ]; then cygpath -m "$1"; else echo "$1"; fi; }
generator=()
if command -v ninja > /dev/null; then generator=(-G Ninja); fi

# cmake_project NAME FIND LINK [CMAKE_ARGS...]: configure, build and run a CMake project whose
# CMakeLists.txt runs FIND and links hello.c with LINK.
cmake_project() {
  local name=$1 find=$2 link=$3
  shift 3
  local dir=$work/$name
  mkdir "$dir"
  cp "$work/hello.c" "$dir/"
  printf 'cmake_minimum_required(VERSION 3.17)\nproject(hello LANGUAGES C)\n%s\nadd_executable(hello hello.c)\ntarget_link_libraries(hello PRIVATE %s)\n' \
    "$find" "$link" > "$dir/CMakeLists.txt"
  if cmake -S "$dir" -B "$dir/build" ${generator[@]+"${generator[@]}"} "$@" > "$dir.log" 2>&1 &&
     cmake --build "$dir/build" >> "$dir.log" 2>&1 &&
     PATH="$prefix/bin:$PATH" "$dir/build/hello"; then
    :
  else
    cat "$dir.log"; echo "the CMake project that uses $name failed"; failed=1
  fi
}

# The CMake package needs no shell, so it runs on Windows too. It must also report the variant.
if [ "$variant" = shared ]; then expected="ON ON"; else expected="OFF OFF"; fi
cmake_project find_package-MPIStubs "find_package(MPIStubs CONFIG REQUIRED)
if(NOT \"\${MPIStubs_FORTRAN} \${MPIStubs_SHARED}\" STREQUAL \"$expected\")
  message(FATAL_ERROR \"MPIStubs_FORTRAN and MPIStubs_SHARED are \${MPIStubs_FORTRAN} \${MPIStubs_SHARED}, expected $expected\")
endif()" MPIStubs::mpi_abi -DCMAKE_PREFIX_PATH="$(native_path "$prefix")"

# FindMPI asks mpicc for its flags (-showme:compile and others). Native Windows CMake cannot run
# a shell script, so the check runs only outside Windows.
if [ "$windows" = no ]; then
  cmake_project FindMPI "find_package(MPI REQUIRED COMPONENTS C)" MPI::MPI_C -DMPI_C_COMPILER="$mpicc"
fi

# pkg-config: mpi.pc and mpi_abi.pc give the same flags. Its Libs have no rpath, so the program
# finds a shared library through the loader's search path. The C compiler is the build's own.
# pkg-config escapes spaces in paths with a backslash, which eval turns back into one word.
if command -v pkg-config > /dev/null; then
  compiler=$(sed -n 's/^CMAKE_C_COMPILER:[A-Z]*=//p' "$build/CMakeCache.txt")
  for pc in mpi mpi_abi; do
    pc_flags=$(PKG_CONFIG_PATH="$prefix/lib/pkgconfig" pkg-config --cflags --libs $pc)
    eval "flags=($pc_flags)"
    if "$compiler" "$work/hello.c" -o "$work/hello-$pc" "${flags[@]}" &&
       PATH="$prefix/bin:$PATH" LD_LIBRARY_PATH="$prefix/lib" DYLD_LIBRARY_PATH="$prefix/lib" "$work/hello-$pc"; then
      :
    else
      echo "the program built with pkg-config $pc failed"; failed=1
    fi
  done
else
  echo "pkg-config is not installed; the .pc files are not checked"
fi

if [ "$failed" -ne 0 ]; then
  echo "check_install: $variant installation in $prefix is wrong"
  exit 1
fi
echo "check_install: $variant installation in $prefix is right"
