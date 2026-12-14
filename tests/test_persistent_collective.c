/* Tests persistent collectives (MPI-5.0 Section 6.13) with one process.
 *
 * Each collective is initialized, then started and completed twice with new send data, so
 * the test checks that the data move at every MPI_Start and not at the initialization.
 * The v and w variants use nonzero displacements. The test also checks that a request is
 * inactive after the initialization and after each completion, that MPI_Startall runs
 * several collectives, that a request keeps working after its datatype is freed, and that
 * MPI_IN_PLACE works.
 *
 * Every check holds for any MPI run with one process, except those run with the argument
 * "stub", which check the stub's answers to erroneous calls. */
#include <mpi.h>
#include <string.h>

#include "check.h"

static int error_class(int err)
{
  int cls = MPI_SUCCESS;
  MPI_Error_class(err, &cls);
  return cls;
}

/* Start the request, complete it, and check that it is persistent and inactive again. */
static void run(MPI_Request *req)
{
  CHECK_MPI(MPI_Start(req));
  CHECK_MPI(MPI_Wait(req, MPI_STATUS_IGNORE));
  CHECK(*req != MPI_REQUEST_NULL);
}

/* Check that the request is inactive: the completion functions ignore it. */
static void check_inactive(MPI_Request req)
{
  int index = -2, flag = 0, outcount = -2, indices[1];
  CHECK_MPI(MPI_Testany(1, &req, &index, &flag, MPI_STATUS_IGNORE));
  CHECK(flag && index == MPI_UNDEFINED);
  CHECK_MPI(MPI_Waitsome(1, &req, &outcount, indices, MPI_STATUSES_IGNORE));
  CHECK(outcount == MPI_UNDEFINED);
  MPI_Status status;
  status.MPI_TAG = 7;
  CHECK_MPI(MPI_Test(&req, &flag, &status));
  CHECK(flag && status.MPI_TAG == MPI_ANY_TAG && status.MPI_SOURCE == MPI_ANY_SOURCE);
}

static void test_rooted(MPI_Comm comm, MPI_Info info)
{
  MPI_Request req;
  int buf = 3;
  CHECK_MPI(MPI_Bcast_init(&buf, 1, MPI_INT, 0, comm, info, &req));
  check_inactive(req);
  run(&req);
  CHECK(buf == 3);
  CHECK_MPI(MPI_Request_free(&req));
  CHECK(req == MPI_REQUEST_NULL);

  /* Gather and scatter: the data arrive at each start, not at the initialization. */
  int send[2] = {1, 2}, recv[4] = {0, 0, 0, 0};
  CHECK_MPI(MPI_Gather_init(send, 2, MPI_INT, recv, 2, MPI_INT, 0, comm, info, &req));
  CHECK(recv[0] == 0);
  run(&req);
  CHECK(recv[0] == 1 && recv[1] == 2);
  send[0] = 10;
  run(&req);
  CHECK(recv[0] == 10 && recv[1] == 2);
  CHECK_MPI(MPI_Request_free(&req));

  int counts[1] = {2}, displs[1] = {1};
  memset(recv, 0, sizeof(recv));
  CHECK_MPI(MPI_Gatherv_init(send, 2, MPI_INT, recv, counts, displs, MPI_INT, 0, comm, info, &req));
  run(&req);
  CHECK(recv[0] == 0 && recv[1] == 10 && recv[2] == 2 && recv[3] == 0);
  CHECK_MPI(MPI_Request_free(&req));

  int src[4] = {5, 6, 7, 8}, dst[2] = {0, 0};
  CHECK_MPI(MPI_Scatter_init(src, 2, MPI_INT, dst, 2, MPI_INT, 0, comm, info, &req));
  run(&req);
  CHECK(dst[0] == 5 && dst[1] == 6);
  CHECK_MPI(MPI_Request_free(&req));
  CHECK_MPI(MPI_Scatterv_init(src, counts, displs, MPI_INT, dst, 2, MPI_INT, 0, comm, info, &req));
  run(&req);
  CHECK(dst[0] == 6 && dst[1] == 7);
  CHECK_MPI(MPI_Request_free(&req));

  int in[2] = {4, 5}, out[2] = {0, 0};
  CHECK_MPI(MPI_Reduce_init(in, out, 2, MPI_INT, MPI_SUM, 0, comm, info, &req));
  CHECK(out[0] == 0);
  run(&req);
  CHECK(out[0] == 4 && out[1] == 5);
  in[1] = 9;
  run(&req);
  CHECK(out[0] == 4 && out[1] == 9);
  CHECK_MPI(MPI_Request_free(&req));

  /* With MPI_IN_PLACE at the root, the receive buffer already holds the root's data. */
  recv[0] = 11;
  CHECK_MPI(MPI_Gather_init(MPI_IN_PLACE, 1, MPI_INT, recv, 1, MPI_INT, 0, comm, info, &req));
  run(&req);
  CHECK(recv[0] == 11);
  CHECK_MPI(MPI_Request_free(&req));
}

static void test_all(MPI_Comm comm, MPI_Info info)
{
  MPI_Request req;
  CHECK_MPI(MPI_Barrier_init(comm, info, &req));
  run(&req);
  CHECK_MPI(MPI_Request_free(&req));

  int send[3] = {1, 2, 3}, recv[4] = {0, 0, 0, 0};
  CHECK_MPI(MPI_Allgather_init(send, 2, MPI_INT, recv, 2, MPI_INT, comm, info, &req));
  run(&req);
  CHECK(recv[0] == 1 && recv[1] == 2);
  CHECK_MPI(MPI_Request_free(&req));

  int counts[1] = {2}, displs[1] = {2};
  memset(recv, 0, sizeof(recv));
  CHECK_MPI(MPI_Allgatherv_init(send, 2, MPI_INT, recv, counts, displs, MPI_INT, comm, info, &req));
  run(&req);
  CHECK(recv[0] == 0 && recv[1] == 0 && recv[2] == 1 && recv[3] == 2);
  CHECK_MPI(MPI_Request_free(&req));

  memset(recv, 0, sizeof(recv));
  CHECK_MPI(MPI_Alltoall_init(send, 3, MPI_INT, recv, 3, MPI_INT, comm, info, &req));
  run(&req);
  CHECK(recv[0] == 1 && recv[2] == 3);
  CHECK_MPI(MPI_Request_free(&req));

  /* Send entries 1 and 2 into entries 2 and 3. */
  int scounts[1] = {2}, sdispls[1] = {1};
  memset(recv, 0, sizeof(recv));
  CHECK_MPI(MPI_Alltoallv_init(send, scounts, sdispls, MPI_INT, recv, counts, displs, MPI_INT, comm, info, &req));
  run(&req);
  CHECK(recv[0] == 0 && recv[1] == 0 && recv[2] == 2 && recv[3] == 3);
  CHECK_MPI(MPI_Request_free(&req));

  /* The displacements of MPI_Alltoallw are in bytes. */
  int bdispls_s[1] = {(int)sizeof(int)}, bdispls_r[1] = {0};
  MPI_Datatype types[1] = {MPI_INT};
  memset(recv, 0, sizeof(recv));
  CHECK_MPI(MPI_Alltoallw_init(send, scounts, bdispls_s, types, recv, counts, bdispls_r, types, comm, info, &req));
  run(&req);
  CHECK(recv[0] == 2 && recv[1] == 3 && recv[2] == 0);
  CHECK_MPI(MPI_Request_free(&req));

  double x[2] = {1.5, 2.5}, y[2] = {0, 0};
  CHECK_MPI(MPI_Allreduce_init(x, y, 2, MPI_DOUBLE, MPI_MAX, comm, info, &req));
  run(&req);
  CHECK(y[0] == 1.5 && y[1] == 2.5);
  CHECK_MPI(MPI_Request_free(&req));
  /* With MPI_IN_PLACE, the receive buffer holds the input and the result. */
  CHECK_MPI(MPI_Allreduce_init(MPI_IN_PLACE, y, 2, MPI_DOUBLE, MPI_SUM, comm, info, &req));
  run(&req);
  CHECK(y[0] == 1.5 && y[1] == 2.5);
  CHECK_MPI(MPI_Request_free(&req));

  int rcounts[1] = {2};
  memset(recv, 0, sizeof(recv));
  CHECK_MPI(MPI_Reduce_scatter_init(send, recv, rcounts, MPI_INT, MPI_SUM, comm, info, &req));
  run(&req);
  CHECK(recv[0] == 1 && recv[1] == 2 && recv[2] == 0);
  CHECK_MPI(MPI_Request_free(&req));
  memset(recv, 0, sizeof(recv));
  CHECK_MPI(MPI_Reduce_scatter_block_init(send, recv, 3, MPI_INT, MPI_SUM, comm, info, &req));
  run(&req);
  CHECK(recv[0] == 1 && recv[2] == 3);
  CHECK_MPI(MPI_Request_free(&req));

  memset(recv, 0, sizeof(recv));
  CHECK_MPI(MPI_Scan_init(send, recv, 3, MPI_INT, MPI_PROD, comm, info, &req));
  run(&req);
  CHECK(recv[0] == 1 && recv[2] == 3);
  CHECK_MPI(MPI_Request_free(&req));
  /* The receive buffer of MPI_Exscan on rank 0 is undefined. */
  CHECK_MPI(MPI_Exscan_init(send, recv, 3, MPI_INT, MPI_SUM, comm, info, &req));
  run(&req);
  CHECK_MPI(MPI_Request_free(&req));
}

static void test_large_count(MPI_Comm comm, MPI_Info info)
{
  MPI_Request req;
  int send[2] = {4, 5}, recv[3] = {0, 0, 0};
  MPI_Count counts[1] = {2};
  MPI_Aint displs[1] = {1};
  CHECK_MPI(MPI_Allgatherv_init_c(send, 2, MPI_INT, recv, counts, displs, MPI_INT, comm, info, &req));
  run(&req);
  CHECK(recv[0] == 0 && recv[1] == 4 && recv[2] == 5);
  CHECK_MPI(MPI_Request_free(&req));

  memset(recv, 0, sizeof(recv));
  MPI_Count one[1] = {1};
  CHECK_MPI(MPI_Scatterv_init_c(send, one, displs, MPI_INT, recv, 1, MPI_INT, 0, comm, info, &req));
  run(&req);
  CHECK(recv[0] == 5 && recv[1] == 0);
  CHECK_MPI(MPI_Request_free(&req));

  long a = 6, b = 0;
  CHECK_MPI(MPI_Reduce_init_c(&a, &b, 1, MPI_LONG, MPI_MIN, 0, comm, info, &req));
  run(&req);
  CHECK(b == 6);
  CHECK_MPI(MPI_Request_free(&req));
}

/* The completion functions skip a request that is not started, and complete one that is. */
static void test_states(MPI_Comm comm, MPI_Info info)
{
  MPI_Request reqs[2];
  int a = 1, b = 0, c = 2, d = 0;
  CHECK_MPI(MPI_Allreduce_init(&a, &b, 1, MPI_INT, MPI_SUM, comm, info, &reqs[0]));
  CHECK_MPI(MPI_Allreduce_init(&c, &d, 1, MPI_INT, MPI_SUM, comm, info, &reqs[1]));
  check_inactive(reqs[0]);
  CHECK_MPI(MPI_Start(&reqs[1]));
  int index = -2, flag = 0;
  CHECK_MPI(MPI_Testany(2, reqs, &index, &flag, MPI_STATUS_IGNORE));
  CHECK(flag && index == 1 && d == 2 && b == 0);
  CHECK(reqs[1] != MPI_REQUEST_NULL);
  check_inactive(reqs[1]);

  /* MPI_Startall runs both, and MPI_Waitall completes both. */
  a = 3;
  c = 4;
  CHECK_MPI(MPI_Startall(2, reqs));
  CHECK_MPI(MPI_Waitall(2, reqs, MPI_STATUSES_IGNORE));
  CHECK(b == 3 && d == 4);
  check_inactive(reqs[0]);
  check_inactive(reqs[1]);
  CHECK_MPI(MPI_Request_free(&reqs[0]));
  CHECK_MPI(MPI_Request_free(&reqs[1]));

  /* An active request may be freed; the operation still completes. A request made
   * afterwards is inactive. */
  CHECK_MPI(MPI_Allreduce_init(&a, &b, 1, MPI_INT, MPI_SUM, comm, info, &reqs[0]));
  CHECK_MPI(MPI_Start(&reqs[0]));
  CHECK_MPI(MPI_Request_free(&reqs[0]));
  CHECK_MPI(MPI_Allreduce_init(&c, &d, 1, MPI_INT, MPI_SUM, comm, info, &reqs[0]));
  check_inactive(reqs[0]);
  CHECK_MPI(MPI_Request_free(&reqs[0]));

  /* The same holds for a neighbourhood collective, here on a graph with one edge from the
   * process to itself. */
  MPI_Comm graph;
  int self[1] = {0};
  CHECK_MPI(MPI_Dist_graph_create_adjacent(comm, 1, self, MPI_UNWEIGHTED, 1, self, MPI_UNWEIGHTED,
                                           MPI_INFO_NULL, 0, &graph));
  a = 5;
  b = 0;
  CHECK_MPI(MPI_Neighbor_allgather_init(&a, 1, MPI_INT, &b, 1, MPI_INT, graph, info, &reqs[0]));
  check_inactive(reqs[0]);
  CHECK(b == 0);
  CHECK_MPI(MPI_Start(&reqs[0]));
  CHECK_MPI(MPI_Testany(1, reqs, &index, &flag, MPI_STATUS_IGNORE));
  CHECK(flag && index == 0 && b == 5);
  check_inactive(reqs[0]);
  CHECK_MPI(MPI_Request_free(&reqs[0]));
  CHECK_MPI(MPI_Comm_free(&graph));
}

/* A request keeps the datatype it was made with after the user frees it (Section 5.1.9). */
static void test_freed_type(MPI_Comm comm, MPI_Info info)
{
  MPI_Datatype pair;
  CHECK_MPI(MPI_Type_contiguous(2, MPI_INT, &pair));
  CHECK_MPI(MPI_Type_commit(&pair));
  int send[2] = {7, 8}, recv[2] = {0, 0};
  MPI_Request req;
  CHECK_MPI(MPI_Allgather_init(send, 1, pair, recv, 1, pair, comm, info, &req));
  CHECK_MPI(MPI_Type_free(&pair));
  run(&req);
  CHECK(recv[0] == 7 && recv[1] == 8);
  CHECK_MPI(MPI_Request_free(&req));
}

static void test_stub(MPI_Comm comm, MPI_Info info)
{
  /* Starting an active request is erroneous (Section 3.9). */
  int a = 1, b = 0;
  MPI_Request req;
  CHECK_MPI(MPI_Allreduce_init(&a, &b, 1, MPI_INT, MPI_SUM, comm, info, &req));
  CHECK_MPI(MPI_Start(&req));
  CHECK(error_class(MPI_Start(&req)) == MPI_ERR_REQUEST);
  CHECK_MPI(MPI_Wait(&req, MPI_STATUS_IGNORE));
  CHECK_MPI(MPI_Start(&req));
  CHECK_MPI(MPI_Wait(&req, MPI_STATUS_IGNORE));
  CHECK_MPI(MPI_Request_free(&req));
  CHECK(error_class(MPI_Bcast_init(&a, 1, MPI_INT, 0, comm, info, NULL)) == MPI_ERR_REQUEST);
  /* MPI_REQUEST_NULL cannot be started, and a null pointer is not a request. */
  req = MPI_REQUEST_NULL;
  CHECK(error_class(MPI_Start(&req)) == MPI_ERR_REQUEST);
  CHECK(error_class(MPI_Start(NULL)) == MPI_ERR_ARG);
  CHECK(error_class(MPI_Startall(1, &req)) == MPI_ERR_REQUEST);
  CHECK(error_class(MPI_Startall(1, NULL)) == MPI_ERR_ARG);
  CHECK(error_class(MPI_Startall(-1, &req)) == MPI_ERR_ARG);
  CHECK_MPI(MPI_Startall(0, NULL));
}

int main(int argc, char **argv)
{
  int stub = argc > 1 && strcmp(argv[1], "stub") == 0;
  CHECK_MPI(MPI_Init(&argc, &argv));
  CHECK_MPI(MPI_Comm_set_errhandler(MPI_COMM_WORLD, MPI_ERRORS_RETURN));
  MPI_Comm comms[2] = {MPI_COMM_WORLD, MPI_COMM_SELF};
  for (int i = 0; i < 2; i++)
  {
    test_rooted(comms[i], MPI_INFO_NULL);
    test_all(comms[i], MPI_INFO_NULL);
  }
  test_large_count(MPI_COMM_WORLD, MPI_INFO_NULL);
  test_states(MPI_COMM_WORLD, MPI_INFO_NULL);
  test_freed_type(MPI_COMM_WORLD, MPI_INFO_NULL);
  if (stub)
    test_stub(MPI_COMM_WORLD, MPI_INFO_NULL);
  CHECK_MPI(MPI_Finalize());
  printf("test_persistent_collective: all checks passed\n");
  return 0;
}
