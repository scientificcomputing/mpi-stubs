/* Tests that a blocking call that could never complete fails instead of blocking.
 *
 * With one process, a receive without a matching message, or a synchronous send without a
 * matching receive, can only be completed by a later call of the program. A real MPI would
 * block forever, so these checks are specific to the stub, which returns MPI_ERR_OTHER.
 * A failed blocking receive must not stay posted, so a later message must stay available
 * to the next receive. */
#include <mpi.h>
#include <stdio.h>

#include "check.h"

static int error_class(int err)
{
  int cls = MPI_SUCCESS;
  MPI_Error_class(err, &cls);
  return cls;
}

int main(int argc, char **argv)
{
  CHECK_MPI(MPI_Init(&argc, &argv));
  CHECK_MPI(MPI_Comm_set_errhandler(MPI_COMM_WORLD, MPI_ERRORS_RETURN));
  MPI_Comm comm = MPI_COMM_WORLD;
  int v = 1, r = 0, flag = 1;
  MPI_Status status;

  CHECK(error_class(MPI_Recv(&r, 1, MPI_INT, 0, 0, comm, &status)) == MPI_ERR_OTHER);
  CHECK(error_class(MPI_Probe(0, 0, comm, &status)) == MPI_ERR_OTHER);
  MPI_Message msg;
  CHECK(error_class(MPI_Mprobe(0, 0, comm, &msg, &status)) == MPI_ERR_OTHER);
  CHECK(error_class(MPI_Ssend(&v, 1, MPI_INT, 0, 0, comm)) == MPI_ERR_OTHER);
  CHECK(error_class(MPI_Sendrecv(&v, 1, MPI_INT, 0, 0, &r, 1, MPI_INT, 0, 1, comm, &status)) ==
        MPI_ERR_OTHER);

  /* Neither the failed receives nor the failed synchronous send are left behind; the
   * standard send of MPI_Sendrecv is. */
  CHECK_MPI(MPI_Iprobe(0, 0, comm, &flag, &status));
  CHECK(flag);
  CHECK_MPI(MPI_Recv(&r, 1, MPI_INT, 0, 0, comm, &status));
  CHECK(r == 1);
  CHECK_MPI(MPI_Iprobe(MPI_ANY_SOURCE, MPI_ANY_TAG, comm, &flag, &status));
  CHECK(!flag);
  v = 2;
  CHECK_MPI(MPI_Send(&v, 1, MPI_INT, 0, 1, comm));
  CHECK_MPI(MPI_Recv(&r, 1, MPI_INT, 0, 1, comm, &status));
  CHECK(r == 2);

  /* A wait on a pending request fails and leaves the request, which a later send can
   * still complete. */
  MPI_Request reqs[2];
  CHECK_MPI(MPI_Irecv(&r, 1, MPI_INT, 0, 2, comm, &reqs[0]));
  CHECK_MPI(MPI_Isend(&v, 1, MPI_INT, MPI_PROC_NULL, 2, comm, &reqs[1]));
  CHECK(error_class(MPI_Wait(&reqs[0], &status)) == MPI_ERR_OTHER);
  CHECK(error_class(MPI_Waitall(2, reqs, MPI_STATUSES_IGNORE)) == MPI_ERR_OTHER);
  int idx, outcount, indices[2];
  CHECK_MPI(MPI_Wait(&reqs[1], MPI_STATUS_IGNORE));
  CHECK(error_class(MPI_Waitany(2, reqs, &idx, &status)) == MPI_ERR_OTHER);
  CHECK(error_class(MPI_Waitsome(2, reqs, &outcount, indices, MPI_STATUSES_IGNORE)) ==
        MPI_ERR_OTHER);
  CHECK(reqs[0] != MPI_REQUEST_NULL);
  v = 3;
  CHECK_MPI(MPI_Send(&v, 1, MPI_INT, 0, 2, comm));
  CHECK_MPI(MPI_Wait(&reqs[0], MPI_STATUS_IGNORE));
  CHECK(r == 3);

  CHECK_MPI(MPI_Finalize());
  printf("deadlock tests passed\n");
  return 0;
}
