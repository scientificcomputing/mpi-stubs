/* mpi.h compiles without warnings under strict flags (see HeaderWarnings in CMakeLists.txt), as
 * projects such as HDF5 compile it with -Wredundant-decls. tests/test_header.cpp does the same
 * for C++. The program only checks that it links and runs. */
#include <mpi.h>

int main(void) {
  int major = 0, minor = 0;
  return MPI_Abi_get_version(&major, &minor) == MPI_SUCCESS && major == MPI_ABI_VERSION ? 0 : 1;
}
