/* The sizes of MPI_Aint, MPI_Offset and MPI_Count in mpi.h, for test_fortran_kinds.f90. */
#include <mpi.h>

int c_sizeof_aint(void) { return (int)sizeof(MPI_Aint); }
int c_sizeof_offset(void) { return (int)sizeof(MPI_Offset); }
int c_sizeof_count(void) { return (int)sizeof(MPI_Count); }
