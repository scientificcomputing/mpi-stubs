#!/usr/bin/env bash
# Install a build of mpi-stubs and check the installed files, then build and run a program with
# the installed mpicc.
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

expect present include/mpi.h bin/mpicc bin/mpicxx bin/mpiexec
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

# A program built with the installed mpicc must run. On Windows, it finds the DLL on PATH.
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
"$prefix/bin/mpicc" "$work/hello.c" -o "$work/hello"
PATH="$prefix/bin:$PATH" "$work/hello" || { echo "the program built with mpicc failed"; failed=1; }

if [ "$failed" -ne 0 ]; then
  echo "check_install: $variant installation in $prefix is wrong"
  exit 1
fi
echo "check_install: $variant installation in $prefix is right"
