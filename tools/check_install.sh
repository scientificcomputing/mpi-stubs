#!/usr/bin/env bash
# Install a build of mpi-stubs and check the installed files and the answers of the compiler
# wrappers. Then build and run a program with the installed mpicc and mpicc_abi, and, outside
# Windows, with a CMake project that finds MPI through mpicc.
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

# FindMPI asks mpicc for its flags (-showme:compile and others). Native Windows CMake cannot run
# a shell script, so the check runs only outside Windows.
if [ "${shared_files[0]}" != bin/mpi_abi.dll ]; then
  mkdir "$work/cmake"
  cp "$work/hello.c" "$work/cmake/"
  cat > "$work/cmake/CMakeLists.txt" <<'CMAKE'
cmake_minimum_required(VERSION 3.17)
project(hello LANGUAGES C)
find_package(MPI REQUIRED COMPONENTS C)
add_executable(hello hello.c)
target_link_libraries(hello PRIVATE MPI::MPI_C)
CMAKE
  if cmake -S "$work/cmake" -B "$work/cmake/build" -DMPI_C_COMPILER="$mpicc" > "$work/cmake.log" 2>&1 &&
     cmake --build "$work/cmake/build" >> "$work/cmake.log" 2>&1 &&
     "$work/cmake/build/hello"; then
    :
  else
    cat "$work/cmake.log"; echo "the CMake project that finds MPI through mpicc failed"; failed=1
  fi
fi

if [ "$failed" -ne 0 ]; then
  echo "check_install: $variant installation in $prefix is wrong"
  exit 1
fi
echo "check_install: $variant installation in $prefix is right"
