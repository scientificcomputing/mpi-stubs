/* Tests that rooted collectives reject a root that is not a rank of the communicator.
 *
 * With one process, rank 0 is the only valid root. Any other root must give
 * MPI_ERR_ROOT before the call reads a buffer, because a process that is not the
 * root may pass a NULL send buffer to MPI_Scatter. (mpi4py's pickle-based scatter
 * does.) After the invalid roots, the test checks that root 0 still works.
 *
 * Because the test sets MPI_ERRORS_RETURN on MPI_COMM_WORLD and needs only one
 * process, it runs against any MPI. */
#include <mpi.h>
#include <stdio.h>

#include "check.h"

static const int bad_roots[] = {-1, 1};
#define NBAD ((int)(sizeof(bad_roots) / sizeof(bad_roots[0])))

/* Returns 1 if `err` is an error code of class MPI_ERR_ROOT. */
static int is_err_root(int err)
{
  if (err == MPI_SUCCESS)
    return 0;
  int cls = MPI_SUCCESS;
  MPI_Error_class(err, &cls);
  return cls == MPI_ERR_ROOT;
}

static void test_blocking(void)
{
  MPI_Comm comm = MPI_COMM_WORLD;
  int recv = -1, count = 1, displ = 0;
  for (int i = 0; i < NBAD; i++)
  {
    int root = bad_roots[i];
    int buf = 5;
    CHECK(is_err_root(MPI_Bcast(&buf, 1, MPI_INT, root, comm)));
    CHECK(is_err_root(MPI_Bcast_c(&buf, 1, MPI_INT, root, comm)));
    /* Not the root: the send buffer of a scatter is not significant. */
    CHECK(is_err_root(MPI_Scatter(NULL, 1, MPI_INT, &recv, 1, MPI_INT, root, comm)));
    CHECK(is_err_root(MPI_Scatter_c(NULL, 1, MPI_INT, &recv, 1, MPI_INT, root, comm)));
    CHECK(is_err_root(MPI_Scatterv(NULL, NULL, NULL, MPI_INT, &recv, 1, MPI_INT, root, comm)));
    CHECK(
        is_err_root(MPI_Scatterv_c(NULL, NULL, NULL, MPI_INT, &recv, 1, MPI_INT, root, comm)));
    CHECK(recv == -1);
    /* Not the root: the receive buffer of a gather is not significant. */
    CHECK(is_err_root(MPI_Gather(&buf, 1, MPI_INT, NULL, 1, MPI_INT, root, comm)));
    CHECK(is_err_root(MPI_Gather_c(&buf, 1, MPI_INT, NULL, 1, MPI_INT, root, comm)));
    CHECK(is_err_root(MPI_Gatherv(&buf, 1, MPI_INT, NULL, NULL, NULL, MPI_INT, root, comm)));
    CHECK(is_err_root(MPI_Gatherv_c(&buf, 1, MPI_INT, NULL, NULL, NULL, MPI_INT, root, comm)));
    CHECK(is_err_root(MPI_Reduce(&buf, NULL, 1, MPI_INT, MPI_SUM, root, comm)));
    CHECK(is_err_root(MPI_Reduce_c(&buf, NULL, 1, MPI_INT, MPI_SUM, root, comm)));
  }

  /* Root 0 still works. */
  int send[1] = {7};
  recv = -1;
  CHECK(MPI_Scatter(send, 1, MPI_INT, &recv, 1, MPI_INT, 0, comm) == MPI_SUCCESS);
  CHECK(recv == 7);
  recv = -1;
  CHECK(MPI_Scatterv(send, &count, &displ, MPI_INT, &recv, 1, MPI_INT, 0, comm) == MPI_SUCCESS);
  CHECK(recv == 7);
  recv = -1;
  CHECK(MPI_Gather(send, 1, MPI_INT, &recv, 1, MPI_INT, 0, comm) == MPI_SUCCESS);
  CHECK(recv == 7);
  recv = -1;
  CHECK(MPI_Reduce(send, &recv, 1, MPI_INT, MPI_SUM, 0, comm) == MPI_SUCCESS);
  CHECK(recv == 7);
  int buf = 3;
  CHECK(MPI_Bcast(&buf, 1, MPI_INT, 0, comm) == MPI_SUCCESS);
  CHECK(buf == 3);
}

static void test_nonblocking_and_persistent(void)
{
  MPI_Comm comm = MPI_COMM_WORLD;
  MPI_Info info = MPI_INFO_NULL;
  int buf = 5, recv = -1;
  for (int i = 0; i < NBAD; i++)
  {
    int root = bad_roots[i];
    MPI_Request req;
    CHECK(is_err_root(MPI_Ibcast(&buf, 1, MPI_INT, root, comm, &req)));
    CHECK(is_err_root(MPI_Ibcast_c(&buf, 1, MPI_INT, root, comm, &req)));
    CHECK(is_err_root(MPI_Iscatter(NULL, 1, MPI_INT, &recv, 1, MPI_INT, root, comm, &req)));
    CHECK(is_err_root(MPI_Iscatter_c(NULL, 1, MPI_INT, &recv, 1, MPI_INT, root, comm, &req)));
    CHECK(is_err_root(
        MPI_Iscatterv(NULL, NULL, NULL, MPI_INT, &recv, 1, MPI_INT, root, comm, &req)));
    CHECK(is_err_root(
        MPI_Iscatterv_c(NULL, NULL, NULL, MPI_INT, &recv, 1, MPI_INT, root, comm, &req)));
    CHECK(is_err_root(MPI_Igather(&buf, 1, MPI_INT, NULL, 1, MPI_INT, root, comm, &req)));
    CHECK(is_err_root(MPI_Igather_c(&buf, 1, MPI_INT, NULL, 1, MPI_INT, root, comm, &req)));
    CHECK(is_err_root(
        MPI_Igatherv(&buf, 1, MPI_INT, NULL, NULL, NULL, MPI_INT, root, comm, &req)));
    CHECK(is_err_root(
        MPI_Igatherv_c(&buf, 1, MPI_INT, NULL, NULL, NULL, MPI_INT, root, comm, &req)));
    CHECK(is_err_root(MPI_Ireduce(&buf, NULL, 1, MPI_INT, MPI_SUM, root, comm, &req)));
    CHECK(is_err_root(MPI_Ireduce_c(&buf, NULL, 1, MPI_INT, MPI_SUM, root, comm, &req)));

    CHECK(is_err_root(MPI_Bcast_init(&buf, 1, MPI_INT, root, comm, info, &req)));
    CHECK(is_err_root(MPI_Bcast_init_c(&buf, 1, MPI_INT, root, comm, info, &req)));
    CHECK(is_err_root(
        MPI_Scatter_init(NULL, 1, MPI_INT, &recv, 1, MPI_INT, root, comm, info, &req)));
    CHECK(is_err_root(
        MPI_Scatter_init_c(NULL, 1, MPI_INT, &recv, 1, MPI_INT, root, comm, info, &req)));
    CHECK(is_err_root(MPI_Scatterv_init(NULL, NULL, NULL, MPI_INT, &recv, 1, MPI_INT, root,
                                        comm, info, &req)));
    CHECK(is_err_root(MPI_Scatterv_init_c(NULL, NULL, NULL, MPI_INT, &recv, 1, MPI_INT, root,
                                          comm, info, &req)));
    CHECK(is_err_root(
        MPI_Gather_init(&buf, 1, MPI_INT, NULL, 1, MPI_INT, root, comm, info, &req)));
    CHECK(is_err_root(
        MPI_Gather_init_c(&buf, 1, MPI_INT, NULL, 1, MPI_INT, root, comm, info, &req)));
    CHECK(is_err_root(MPI_Gatherv_init(&buf, 1, MPI_INT, NULL, NULL, NULL, MPI_INT, root, comm,
                                       info, &req)));
    CHECK(is_err_root(MPI_Gatherv_init_c(&buf, 1, MPI_INT, NULL, NULL, NULL, MPI_INT, root,
                                         comm, info, &req)));
    CHECK(is_err_root(
        MPI_Reduce_init(&buf, NULL, 1, MPI_INT, MPI_SUM, root, comm, info, &req)));
    CHECK(is_err_root(
        MPI_Reduce_init_c(&buf, NULL, 1, MPI_INT, MPI_SUM, root, comm, info, &req)));
  }
  CHECK(recv == -1);

  /* Root 0 still works. */
  int send[1] = {9};
  MPI_Request req;
  CHECK(MPI_Iscatter(send, 1, MPI_INT, &recv, 1, MPI_INT, 0, comm, &req) == MPI_SUCCESS);
  CHECK(MPI_Wait(&req, MPI_STATUS_IGNORE) == MPI_SUCCESS);
  CHECK(recv == 9);
}

int main(int argc, char** argv)
{
  MPI_Init(&argc, &argv);
  int size = 0;
  MPI_Comm_size(MPI_COMM_WORLD, &size);
  CHECK(size == 1);
  MPI_Comm_set_errhandler(MPI_COMM_WORLD, MPI_ERRORS_RETURN);

  test_blocking();
  test_nonblocking_and_persistent();

  MPI_Finalize();
  printf("collective root tests passed\n");
  return 0;
}
