/* Minimal test harness for the mpi-stubs C test suite.
 *
 * Unlike assert(), these checks are always compiled in, so tests keep
 * checking in Release builds (where NDEBUG is defined).
 */
#ifndef MPI_STUBS_TESTS_CHECK_H
#define MPI_STUBS_TESTS_CHECK_H

#include <stdio.h>
#include <stdlib.h>

/* Abort the test if `cond` is false. */
#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

/* Abort the test if an MPI call does not return MPI_SUCCESS. */
#define CHECK_MPI(call) do { \
    int check_mpi_err_ = (call); \
    if (check_mpi_err_ != MPI_SUCCESS) { \
        fprintf(stderr, "%s:%d: %s returned %d, expected MPI_SUCCESS\n", \
                __FILE__, __LINE__, #call, check_mpi_err_); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

#endif /* MPI_STUBS_TESTS_CHECK_H */
