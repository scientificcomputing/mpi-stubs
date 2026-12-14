/* Tests partitioned point-to-point communication (MPI-5.0 Chapter 4) with one process.
 *
 * The test sends from the process to itself with MPI_Psend_init and MPI_Precv_init. It
 * checks that a partition does not arrive before the send partitions it depends on are
 * ready, that the data arrive when they are, also with different numbers of send and receive
 * partitions and with derived datatypes, that requests are reusable and inactive between
 * rounds, that MPI_Pready_range and MPI_Pready_list work, that sends and receives match in
 * the order of their initialization calls, and the statuses, MPI_PROC_NULL included.
 *
 * Every check holds for any MPI run with one process, except those run with the argument
 * "stub", which check the stub's answers to erroneous calls and the stub's early delivery of
 * a receive partition. */
#include <mpi.h>
#include <string.h>

#include "check.h"

static int error_class(int err)
{
  int cls = MPI_SUCCESS;
  MPI_Error_class(err, &cls);
  return cls;
}

static int arrived(MPI_Request req, int partition)
{
  int flag = -1;
  CHECK_MPI(MPI_Parrived(req, partition, &flag));
  return flag;
}

/* Wait until partition has arrived; an MPI that progresses only in other calls may need
 * several. */
static void await(MPI_Request req, int partition)
{
  while (!arrived(req, partition))
    ;
}

/* Four partitions of two ints on each side, three rounds with new data. */
static void test_rounds(MPI_Comm comm)
{
  int send[8], recv[8];
  MPI_Request sreq, rreq;
  CHECK_MPI(MPI_Psend_init(send, 4, 2, MPI_INT, 0, 3, comm, MPI_INFO_NULL, &sreq));
  CHECK_MPI(MPI_Precv_init(recv, 4, 2, MPI_INT, 0, 3, comm, MPI_INFO_NULL, &rreq));
  /* Before MPI_Start, the receive is inactive and MPI_Parrived gives true. */
  CHECK(arrived(rreq, 0));
  for (int round = 0; round < 3; round++)
  {
    for (int i = 0; i < 8; i++)
    {
      send[i] = 10 * round + i;
      recv[i] = -1;
    }
    CHECK_MPI(MPI_Start(&rreq));
    for (int i = 0; i < 4; i++)
      CHECK(!arrived(rreq, i));
    CHECK_MPI(MPI_Start(&sreq));
    for (int i = 0; i < 4; i++)
    {
      CHECK_MPI(MPI_Pready(i, sreq));
      for (int j = i + 1; j < 4; j++)
        CHECK(!arrived(rreq, j));
    }
    for (int i = 0; i < 4; i++)
      await(rreq, i);
    MPI_Status status;
    CHECK_MPI(MPI_Wait(&rreq, &status));
    CHECK_MPI(MPI_Wait(&sreq, MPI_STATUS_IGNORE));
    CHECK(rreq != MPI_REQUEST_NULL && sreq != MPI_REQUEST_NULL);
    for (int i = 0; i < 8; i++)
      CHECK(recv[i] == 10 * round + i);
    int count = -1;
    CHECK_MPI(MPI_Get_count(&status, MPI_INT, &count));
    CHECK(count == 8 && status.MPI_SOURCE == 0 && status.MPI_TAG == 3);
    /* After completion, both requests are inactive. */
    int index = -2, flag = 0;
    MPI_Request both[2] = {sreq, rreq};
    CHECK_MPI(MPI_Testany(2, both, &index, &flag, MPI_STATUS_IGNORE));
    CHECK(flag && index == MPI_UNDEFINED);
    CHECK(arrived(rreq, 1));
  }
  CHECK_MPI(MPI_Request_free(&sreq));
  CHECK_MPI(MPI_Request_free(&rreq));
  CHECK(sreq == MPI_REQUEST_NULL && rreq == MPI_REQUEST_NULL);
}

/* Two send partitions of three ints and three receive partitions of two. Receive partition
 * 1 holds ints 2 and 3, so it needs both send partitions; partition 2 needs send partition 1. */
static void test_uneven(int stub)
{
  int send[6] = {1, 2, 3, 4, 5, 6}, recv[6] = {0, 0, 0, 0, 0, 0};
  MPI_Request reqs[2];
  CHECK_MPI(MPI_Precv_init(recv, 3, 2, MPI_INT, 0, 0, MPI_COMM_WORLD, MPI_INFO_NULL, &reqs[1]));
  CHECK_MPI(MPI_Psend_init(send, 2, 3, MPI_INT, 0, 0, MPI_COMM_WORLD, MPI_INFO_NULL, &reqs[0]));
  CHECK_MPI(MPI_Startall(2, reqs));
  CHECK_MPI(MPI_Pready(0, reqs[0]));
  CHECK(!arrived(reqs[1], 1) && !arrived(reqs[1], 2));
  /* The stub delivers a receive partition as soon as its data are ready. */
  if (stub)
    CHECK(arrived(reqs[1], 0) && recv[0] == 1 && recv[1] == 2 && recv[2] == 0);
  CHECK_MPI(MPI_Pready(1, reqs[0]));
  for (int i = 0; i < 3; i++)
    await(reqs[1], i);
  CHECK_MPI(MPI_Waitall(2, reqs, MPI_STATUSES_IGNORE));
  for (int i = 0; i < 6; i++)
    CHECK(recv[i] == i + 1);
  CHECK_MPI(MPI_Request_free(&reqs[0]));
  CHECK_MPI(MPI_Request_free(&reqs[1]));
}

/* The send partitions are every other int of a strided buffer, the receive is contiguous;
 * the datatype of the send is freed before the request runs. */
static void test_datatype(void)
{
  MPI_Datatype strided;
  CHECK_MPI(MPI_Type_vector(2, 1, 2, MPI_INT, &strided));
  CHECK_MPI(MPI_Type_create_resized(strided, 0, 4 * sizeof(int), &strided));
  CHECK_MPI(MPI_Type_commit(&strided));
  int send[8] = {1, -1, 2, -1, 3, -1, 4, -1}, recv[4] = {0, 0, 0, 0};
  MPI_Request sreq, rreq;
  CHECK_MPI(MPI_Psend_init(send, 2, 1, strided, 0, 0, MPI_COMM_SELF, MPI_INFO_NULL, &sreq));
  CHECK_MPI(MPI_Type_free(&strided));
  CHECK_MPI(MPI_Precv_init(recv, 2, 2, MPI_INT, 0, 0, MPI_COMM_SELF, MPI_INFO_NULL, &rreq));
  CHECK_MPI(MPI_Start(&sreq));
  CHECK_MPI(MPI_Start(&rreq));
  CHECK_MPI(MPI_Pready_range(0, 1, sreq));
  await(rreq, 0);
  await(rreq, 1);
  CHECK_MPI(MPI_Wait(&rreq, MPI_STATUS_IGNORE));
  CHECK_MPI(MPI_Wait(&sreq, MPI_STATUS_IGNORE));
  CHECK(recv[0] == 1 && recv[1] == 2 && recv[2] == 3 && recv[3] == 4);
  CHECK_MPI(MPI_Request_free(&sreq));
  CHECK_MPI(MPI_Request_free(&rreq));
}

/* Requests with the same communicator, source and tag match in the order of their
 * initialization calls; a different tag or communicator does not match. */
static void test_matching(void)
{
  MPI_Comm dup;
  CHECK_MPI(MPI_Comm_dup(MPI_COMM_WORLD, &dup));
  int a = 1, b = 2, c = 3, d = 4, x = 0, y = 0, z = 0, w = 0;
  MPI_Request reqs[8];
  CHECK_MPI(MPI_Psend_init(&d, 1, 1, MPI_INT, 0, 6, MPI_COMM_WORLD, MPI_INFO_NULL, &reqs[6]));
  CHECK_MPI(MPI_Psend_init(&a, 1, 1, MPI_INT, 0, 5, MPI_COMM_WORLD, MPI_INFO_NULL, &reqs[0]));
  CHECK_MPI(MPI_Psend_init(&c, 1, 1, MPI_INT, 0, 5, dup, MPI_INFO_NULL, &reqs[1]));
  CHECK_MPI(MPI_Psend_init(&b, 1, 1, MPI_INT, 0, 5, MPI_COMM_WORLD, MPI_INFO_NULL, &reqs[2]));
  CHECK_MPI(MPI_Precv_init(&z, 1, 1, MPI_INT, 0, 5, dup, MPI_INFO_NULL, &reqs[3]));
  CHECK_MPI(MPI_Precv_init(&x, 1, 1, MPI_INT, 0, 5, MPI_COMM_WORLD, MPI_INFO_NULL, &reqs[4]));
  CHECK_MPI(MPI_Precv_init(&y, 1, 1, MPI_INT, 0, 5, MPI_COMM_WORLD, MPI_INFO_NULL, &reqs[5]));
  CHECK_MPI(MPI_Precv_init(&w, 1, 1, MPI_INT, 0, 6, MPI_COMM_WORLD, MPI_INFO_NULL, &reqs[7]));
  CHECK_MPI(MPI_Startall(8, reqs));
  int list[1] = {0};
  for (int i = 0; i < 3; i++)
    CHECK_MPI(MPI_Pready_list(1, list, reqs[i]));
  CHECK_MPI(MPI_Pready(0, reqs[6]));
  for (int i = 3; i < 6; i++)
    await(reqs[i], 0);
  await(reqs[7], 0);
  CHECK_MPI(MPI_Waitall(8, reqs, MPI_STATUSES_IGNORE));
  CHECK(x == 1 && y == 2 && z == 3 && w == 4);
  for (int i = 0; i < 8; i++)
    CHECK_MPI(MPI_Request_free(&reqs[i]));
  CHECK_MPI(MPI_Comm_free(&dup));
}

/* One side starts its next round before the other side has completed the current one: the
 * receive of round 2 must not take the data of round 1, nor round 1 those of round 2. */
static void test_overlapping_rounds(void)
{
  int send[2] = {1, 2}, recv[2] = {0, 0};
  MPI_Request sreq, rreq;
  CHECK_MPI(MPI_Psend_init(send, 2, 1, MPI_INT, 0, 0, MPI_COMM_WORLD, MPI_INFO_NULL, &sreq));
  CHECK_MPI(MPI_Precv_init(recv, 2, 1, MPI_INT, 0, 0, MPI_COMM_WORLD, MPI_INFO_NULL, &rreq));
  /* The receive completes round 1 and starts round 2 while the send is still in round 1. */
  CHECK_MPI(MPI_Start(&rreq));
  CHECK_MPI(MPI_Start(&sreq));
  CHECK_MPI(MPI_Pready_range(0, 1, sreq));
  await(rreq, 0);
  await(rreq, 1);
  CHECK_MPI(MPI_Wait(&rreq, MPI_STATUS_IGNORE));
  CHECK(recv[0] == 1 && recv[1] == 2);
  CHECK_MPI(MPI_Start(&rreq));
  CHECK(!arrived(rreq, 0) && !arrived(rreq, 1));
  CHECK_MPI(MPI_Wait(&sreq, MPI_STATUS_IGNORE));
  send[0] = 3;
  send[1] = 4;
  CHECK_MPI(MPI_Start(&sreq));
  CHECK_MPI(MPI_Pready_range(0, 1, sreq));
  await(rreq, 0);
  await(rreq, 1);
  CHECK_MPI(MPI_Wait(&rreq, MPI_STATUS_IGNORE));
  CHECK_MPI(MPI_Wait(&sreq, MPI_STATUS_IGNORE));
  CHECK(recv[0] == 3 && recv[1] == 4);

  /* The send completes round 3 and starts round 4 while the receive is still in round 3. */
  CHECK_MPI(MPI_Start(&rreq));
  send[0] = 5;
  CHECK_MPI(MPI_Start(&sreq));
  CHECK_MPI(MPI_Pready_range(0, 1, sreq));
  CHECK_MPI(MPI_Wait(&sreq, MPI_STATUS_IGNORE));
  send[0] = 7;
  CHECK_MPI(MPI_Start(&sreq));
  CHECK_MPI(MPI_Pready_range(0, 1, sreq));
  await(rreq, 0);
  await(rreq, 1);
  CHECK_MPI(MPI_Wait(&rreq, MPI_STATUS_IGNORE));
  CHECK(recv[0] == 5);
  CHECK_MPI(MPI_Start(&rreq));
  await(rreq, 0);
  await(rreq, 1);
  CHECK_MPI(MPI_Wait(&rreq, MPI_STATUS_IGNORE));
  CHECK_MPI(MPI_Wait(&sreq, MPI_STATUS_IGNORE));
  CHECK(recv[0] == 7);
  CHECK_MPI(MPI_Request_free(&sreq));
  CHECK_MPI(MPI_Request_free(&rreq));
}

static void test_proc_null(void)
{
  int buf[2] = {7, 7};
  MPI_Request sreq, rreq;
  CHECK_MPI(MPI_Psend_init(buf, 2, 1, MPI_INT, MPI_PROC_NULL, 0, MPI_COMM_WORLD, MPI_INFO_NULL, &sreq));
  CHECK_MPI(MPI_Precv_init(buf, 2, 1, MPI_INT, MPI_PROC_NULL, 0, MPI_COMM_WORLD, MPI_INFO_NULL, &rreq));
  CHECK_MPI(MPI_Start(&rreq));
  await(rreq, 1);
  MPI_Status status;
  CHECK_MPI(MPI_Wait(&rreq, &status));
  int count = -1;
  CHECK_MPI(MPI_Get_count(&status, MPI_INT, &count));
  CHECK(status.MPI_SOURCE == MPI_PROC_NULL && status.MPI_TAG == MPI_ANY_TAG && count == 0);
  CHECK(buf[0] == 7 && buf[1] == 7);
  CHECK_MPI(MPI_Start(&sreq));
  CHECK_MPI(MPI_Pready_range(0, 1, sreq));
  CHECK_MPI(MPI_Wait(&sreq, MPI_STATUS_IGNORE));
  CHECK_MPI(MPI_Request_free(&sreq));
  CHECK_MPI(MPI_Request_free(&rreq));
  int flag = 0;
  CHECK_MPI(MPI_Parrived(MPI_REQUEST_NULL, 0, &flag));
  CHECK(flag);
}

static void test_stub(void)
{
  int send[4] = {1, 2, 3, 4}, recv[4] = {0, 0, 0, 0};
  MPI_Request sreq, rreq, req;
  MPI_Comm comm = MPI_COMM_WORLD;
  /* Wildcards, no partitions, and buffers of different sizes are erroneous. */
  CHECK(error_class(MPI_Precv_init(recv, 1, 4, MPI_INT, MPI_ANY_SOURCE, 0, comm, MPI_INFO_NULL, &req)) == MPI_ERR_RANK);
  CHECK(error_class(MPI_Precv_init(recv, 1, 4, MPI_INT, 0, MPI_ANY_TAG, comm, MPI_INFO_NULL, &req)) == MPI_ERR_TAG);
  CHECK(error_class(MPI_Psend_init(send, 0, 4, MPI_INT, 0, 0, comm, MPI_INFO_NULL, &req)) == MPI_ERR_ARG);
  CHECK(error_class(MPI_Psend_init(send, 1, 4, MPI_INT, 1, 0, comm, MPI_INFO_NULL, &req)) == MPI_ERR_RANK);
  CHECK(error_class(MPI_Psend_init(send, 1, 4, MPI_DATATYPE_NULL, 0, 0, comm, MPI_INFO_NULL, &req)) == MPI_ERR_TYPE);
  CHECK(error_class(MPI_Psend_init(send, 1, 4, MPI_INT, 0, 0, MPI_COMM_NULL, MPI_INFO_NULL, &req)) == MPI_ERR_COMM);
  CHECK(error_class(MPI_Psend_init(send, 1, 4, MPI_INT, 0, 0, comm, MPI_INFO_NULL, NULL)) == MPI_ERR_REQUEST);
  CHECK_MPI(MPI_Psend_init(send, 2, 2, MPI_INT, 0, 0, comm, MPI_INFO_NULL, &sreq));
  CHECK(error_class(MPI_Precv_init(recv, 1, 3, MPI_INT, 0, 0, comm, MPI_INFO_NULL, &req)) == MPI_ERR_TRUNCATE);
  CHECK_MPI(MPI_Precv_init(recv, 2, 2, MPI_INT, 0, 0, comm, MPI_INFO_NULL, &rreq));

  /* MPI_Pready needs an active partitioned send, and each partition once. */
  CHECK(error_class(MPI_Pready(0, sreq)) == MPI_ERR_REQUEST);
  CHECK_MPI(MPI_Start(&sreq));
  CHECK(error_class(MPI_Start(&sreq)) == MPI_ERR_REQUEST);
  CHECK(error_class(MPI_Pready(0, rreq)) == MPI_ERR_REQUEST);
  CHECK(error_class(MPI_Pready(2, sreq)) == MPI_ERR_ARG);
  CHECK(error_class(MPI_Pready(-1, sreq)) == MPI_ERR_ARG);
  int dup[2] = {1, 1};
  CHECK(error_class(MPI_Pready_list(2, dup, sreq)) == MPI_ERR_ARG);
  CHECK(error_class(MPI_Pready_range(0, 2, sreq)) == MPI_ERR_ARG);
  CHECK(error_class(MPI_Parrived(sreq, 0, &dup[0])) == MPI_ERR_REQUEST);

  /* A failed call marks no partition: the receive still has nothing after it starts. */
  CHECK(error_class(MPI_Pready_list(1, NULL, sreq)) == MPI_ERR_ARG);
  CHECK_MPI(MPI_Start(&rreq));
  CHECK(!arrived(rreq, 0) && !arrived(rreq, 1));
  CHECK(error_class(MPI_Pready(0, rreq)) == MPI_ERR_REQUEST);
  CHECK(error_class(MPI_Parrived(rreq, 2, &dup[0])) == MPI_ERR_ARG);
  CHECK(error_class(MPI_Request_free(&rreq)) == MPI_ERR_REQUEST);
  /* Neither side can complete before every partition is ready. */
  int flag = 1;
  CHECK_MPI(MPI_Test(&rreq, &flag, MPI_STATUS_IGNORE));
  CHECK(!flag);
  CHECK(error_class(MPI_Wait(&sreq, MPI_STATUS_IGNORE)) == MPI_ERR_OTHER);
  CHECK_MPI(MPI_Pready(1, sreq));
  CHECK(arrived(rreq, 1) && !arrived(rreq, 0));
  CHECK(error_class(MPI_Pready(1, sreq)) == MPI_ERR_ARG);
  CHECK_MPI(MPI_Pready_range(0, 0, sreq));
  /* An empty range marks nothing. */
  CHECK_MPI(MPI_Pready_range(2, 0, sreq));
  CHECK_MPI(MPI_Wait(&sreq, MPI_STATUS_IGNORE));
  CHECK_MPI(MPI_Wait(&rreq, MPI_STATUS_IGNORE));
  CHECK(recv[0] == 1 && recv[3] == 4);

  /* A send whose receive has not started cannot complete. */
  CHECK_MPI(MPI_Start(&sreq));
  CHECK_MPI(MPI_Pready_range(0, 1, sreq));
  CHECK(error_class(MPI_Wait(&sreq, MPI_STATUS_IGNORE)) == MPI_ERR_OTHER);
  recv[0] = 0;
  CHECK_MPI(MPI_Start(&rreq));
  CHECK(recv[0] == 1);
  CHECK_MPI(MPI_Wait(&sreq, MPI_STATUS_IGNORE));
  CHECK_MPI(MPI_Wait(&rreq, MPI_STATUS_IGNORE));
  CHECK_MPI(MPI_Request_free(&sreq));
  /* With its send freed, the receive is unmatched and a new send matches it. */
  send[0] = 9;
  CHECK_MPI(MPI_Psend_init(send, 1, 4, MPI_INT, 0, 0, comm, MPI_INFO_NULL, &sreq));
  CHECK_MPI(MPI_Start(&rreq));
  CHECK_MPI(MPI_Start(&sreq));
  CHECK_MPI(MPI_Pready(0, sreq));
  CHECK_MPI(MPI_Wait(&rreq, MPI_STATUS_IGNORE));
  CHECK_MPI(MPI_Wait(&sreq, MPI_STATUS_IGNORE));
  CHECK(recv[0] == 9);
  CHECK_MPI(MPI_Request_free(&sreq));
  CHECK_MPI(MPI_Request_free(&rreq));
}

int main(int argc, char **argv)
{
  int stub = argc > 1 && strcmp(argv[1], "stub") == 0;
  CHECK_MPI(MPI_Init(&argc, &argv));
  CHECK_MPI(MPI_Comm_set_errhandler(MPI_COMM_WORLD, MPI_ERRORS_RETURN));
  CHECK_MPI(MPI_Comm_set_errhandler(MPI_COMM_SELF, MPI_ERRORS_RETURN));
  test_rounds(MPI_COMM_WORLD);
  test_rounds(MPI_COMM_SELF);
  test_uneven(stub);
  test_datatype();
  test_matching();
  test_overlapping_rounds();
  test_proc_null();
  if (stub)
    test_stub();
  CHECK_MPI(MPI_Finalize());
  printf("test_partitioned: all checks passed\n");
  return 0;
}
