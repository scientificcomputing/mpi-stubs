// mpi.h compiles without warnings in C++ under strict flags; see tests/test_header.c.
#include <mpi.h>

int main() {
  int major = 0, minor = 0;
  return MPI_Abi_get_version(&major, &minor) == MPI_SUCCESS && major == MPI_ABI_VERSION ? 0 : 1;
}
