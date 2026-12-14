/* Tests point-to-point communication of a process with itself (MPI-5.0 Chapter 3).
 *
 * Messages must arrive in the order they were sent, a receive must take the oldest message
 * that matches it, and a probe must report a message without taking it, unless it is a
 * matched probe. The test also covers truncation, MPI_PROC_NULL, synchronous sends,
 * cancellation, persistent requests, and the functions that complete or query several
 * requests. Messages are small, so that any MPI buffers a send to itself. Every check holds
 * for any MPI run with one process. */
#include <mpi.h>
#include <stdio.h>
#include <string.h>

#include "check.h"

static int error_class(int err)
{
  int cls = MPI_SUCCESS;
  MPI_Error_class(err, &cls);
  return cls;
}

static int count_of(const MPI_Status *status, MPI_Datatype type)
{
  int count = -1;
  CHECK_MPI(MPI_Get_count(status, type, &count));
  return count;
}

static int cancelled(const MPI_Status *status)
{
  int flag = -1;
  CHECK_MPI(MPI_Test_cancelled(status, &flag));
  return flag;
}

/* A blocking send copies or delivers its data before it returns. */
static void test_send_then_recv(void)
{
  int send[3] = {1, 2, 3}, recv[3] = {0, 0, 0};
  CHECK_MPI(MPI_Send(send, 3, MPI_INT, 0, 5, MPI_COMM_WORLD));
  send[0] = send[1] = send[2] = -1;
  MPI_Status status;
  CHECK_MPI(MPI_Recv(recv, 3, MPI_INT, MPI_ANY_SOURCE, MPI_ANY_TAG, MPI_COMM_WORLD, &status));
  CHECK(recv[0] == 1 && recv[1] == 2 && recv[2] == 3);
  CHECK(status.MPI_SOURCE == 0 && status.MPI_TAG == 5);
  CHECK(count_of(&status, MPI_INT) == 3);
  int source = -5, tag = -5;
  CHECK_MPI(MPI_Status_get_source(&status, &source));
  CHECK_MPI(MPI_Status_get_tag(&status, &tag));
  CHECK(source == 0 && tag == 5);
}

/* Messages that match the same receive arrive in the order sent; a tag selects a later
 * one. */
static void test_order(void)
{
  for (int i = 0; i < 4; i++) CHECK_MPI(MPI_Send(&i, 1, MPI_INT, 0, i % 2, MPI_COMM_WORLD));
  int v = -1;
  CHECK_MPI(MPI_Recv(&v, 1, MPI_INT, 0, 1, MPI_COMM_WORLD, MPI_STATUS_IGNORE));
  CHECK(v == 1);
  CHECK_MPI(MPI_Recv(&v, 1, MPI_INT, 0, MPI_ANY_TAG, MPI_COMM_WORLD, MPI_STATUS_IGNORE));
  CHECK(v == 0);
  CHECK_MPI(MPI_Recv(&v, 1, MPI_INT, 0, MPI_ANY_TAG, MPI_COMM_WORLD, MPI_STATUS_IGNORE));
  CHECK(v == 2);
  CHECK_MPI(MPI_Recv(&v, 1, MPI_INT, 0, 1, MPI_COMM_WORLD, MPI_STATUS_IGNORE));
  CHECK(v == 3);

  /* A message goes to the oldest posted receive that matches it. */
  int a = -1, b = -1, c = -1;
  MPI_Request reqs[3];
  CHECK_MPI(MPI_Irecv(&a, 1, MPI_INT, 0, 7, MPI_COMM_WORLD, &reqs[0]));
  CHECK_MPI(MPI_Irecv(&b, 1, MPI_INT, MPI_ANY_SOURCE, MPI_ANY_TAG, MPI_COMM_WORLD, &reqs[1]));
  CHECK_MPI(MPI_Irecv(&c, 1, MPI_INT, 0, 7, MPI_COMM_WORLD, &reqs[2]));
  int x = 10, y = 20, z = 30;
  CHECK_MPI(MPI_Send(&x, 1, MPI_INT, 0, 7, MPI_COMM_WORLD));
  CHECK_MPI(MPI_Send(&y, 1, MPI_INT, 0, 8, MPI_COMM_WORLD));
  CHECK_MPI(MPI_Send(&z, 1, MPI_INT, 0, 7, MPI_COMM_WORLD));
  CHECK_MPI(MPI_Waitall(3, reqs, MPI_STATUSES_IGNORE));
  CHECK(a == 10 && b == 20 && c == 30);
}

/* A message is received only on the communicator it was sent on. */
static void test_communicators(void)
{
  MPI_Comm dup;
  CHECK_MPI(MPI_Comm_dup(MPI_COMM_WORLD, &dup));
  CHECK_MPI(MPI_Comm_set_errhandler(dup, MPI_ERRORS_RETURN));
  int one = 1, two = 2, v = 0, flag = 1;
  CHECK_MPI(MPI_Send(&one, 1, MPI_INT, 0, 0, dup));
  CHECK_MPI(MPI_Iprobe(0, 0, MPI_COMM_WORLD, &flag, MPI_STATUS_IGNORE));
  CHECK(!flag);
  CHECK_MPI(MPI_Send(&two, 1, MPI_INT, 0, 0, MPI_COMM_WORLD));
  CHECK_MPI(MPI_Recv(&v, 1, MPI_INT, 0, 0, MPI_COMM_WORLD, MPI_STATUS_IGNORE));
  CHECK(v == 2);
  CHECK_MPI(MPI_Recv(&v, 1, MPI_INT, 0, 0, dup, MPI_STATUS_IGNORE));
  CHECK(v == 1);
  CHECK_MPI(MPI_Comm_free(&dup));
}

/* A message longer than the receive buffer is an error (MPI-5.0 Section 3.2.4), and a
 * count is MPI_UNDEFINED unless the data are whole elements (Section 3.2.5). */
static void test_truncate_and_count(void)
{
  char text[5] = "abcd", buf[5] = "";
  MPI_Status status;
  CHECK_MPI(MPI_Send(text, 4, MPI_CHAR, 0, 0, MPI_COMM_WORLD));
  CHECK(error_class(MPI_Recv(buf, 2, MPI_CHAR, 0, 0, MPI_COMM_WORLD, &status)) == MPI_ERR_TRUNCATE);

  CHECK_MPI(MPI_Send(text, 3, MPI_CHAR, 0, 0, MPI_COMM_WORLD));
  int ints[2];
  CHECK_MPI(MPI_Recv(ints, 2, MPI_INT, 0, 0, MPI_COMM_WORLD, &status));
  CHECK(count_of(&status, MPI_CHAR) == 3);
  CHECK(count_of(&status, MPI_INT) == MPI_UNDEFINED);
}

/* Communication with MPI_PROC_NULL completes at once (MPI-5.0 Section 3.10). */
static void test_proc_null(void)
{
  int v = 7;
  CHECK_MPI(MPI_Send(&v, 1, MPI_INT, MPI_PROC_NULL, 0, MPI_COMM_WORLD));
  MPI_Status status;
  CHECK_MPI(MPI_Recv(&v, 1, MPI_INT, MPI_PROC_NULL, 0, MPI_COMM_WORLD, &status));
  CHECK(v == 7);
  CHECK(status.MPI_SOURCE == MPI_PROC_NULL && status.MPI_TAG == MPI_ANY_TAG);
  CHECK(count_of(&status, MPI_INT) == 0);

  MPI_Request req;
  CHECK_MPI(MPI_Isend(&v, 1, MPI_INT, MPI_PROC_NULL, 0, MPI_COMM_WORLD, &req));
  CHECK(req != MPI_REQUEST_NULL);
  int flag = 0;
  CHECK_MPI(MPI_Test(&req, &flag, MPI_STATUS_IGNORE));
  CHECK(flag && req == MPI_REQUEST_NULL);

  MPI_Message msg;
  CHECK_MPI(MPI_Mprobe(MPI_PROC_NULL, 0, MPI_COMM_WORLD, &msg, &status));
  CHECK(msg == MPI_MESSAGE_NO_PROC);
  CHECK_MPI(MPI_Mrecv(&v, 1, MPI_INT, &msg, &status));
  CHECK(msg == MPI_MESSAGE_NULL);
  CHECK(status.MPI_SOURCE == MPI_PROC_NULL);
}

/* A probe reports a message and leaves it; a matched probe takes it. */
static void test_probe(void)
{
  int flag = 1;
  MPI_Status status;
  CHECK_MPI(MPI_Iprobe(MPI_ANY_SOURCE, MPI_ANY_TAG, MPI_COMM_WORLD, &flag, &status));
  CHECK(!flag);

  double d[2] = {1.5, 2.5}, r[2] = {0, 0};
  CHECK_MPI(MPI_Send(d, 2, MPI_DOUBLE, 0, 3, MPI_COMM_WORLD));
  CHECK_MPI(MPI_Probe(MPI_ANY_SOURCE, MPI_ANY_TAG, MPI_COMM_WORLD, &status));
  CHECK(status.MPI_SOURCE == 0 && status.MPI_TAG == 3 && count_of(&status, MPI_DOUBLE) == 2);
  CHECK_MPI(MPI_Iprobe(0, 3, MPI_COMM_WORLD, &flag, &status));
  CHECK(flag);
  CHECK_MPI(MPI_Recv(r, 2, MPI_DOUBLE, 0, 3, MPI_COMM_WORLD, MPI_STATUS_IGNORE));
  CHECK(r[0] == 1.5 && r[1] == 2.5);

  /* After MPI_Mprobe, no other receive can take the message. */
  MPI_Message msg;
  CHECK_MPI(MPI_Improbe(0, 4, MPI_COMM_WORLD, &flag, &msg, &status));
  CHECK(!flag);
  CHECK_MPI(MPI_Send(d, 2, MPI_DOUBLE, 0, 4, MPI_COMM_WORLD));
  CHECK_MPI(MPI_Send(d, 1, MPI_DOUBLE, 0, 4, MPI_COMM_WORLD));
  CHECK_MPI(MPI_Mprobe(0, 4, MPI_COMM_WORLD, &msg, &status));
  CHECK(msg != MPI_MESSAGE_NULL && count_of(&status, MPI_DOUBLE) == 2);
  CHECK_MPI(MPI_Probe(0, 4, MPI_COMM_WORLD, &status));
  CHECK(count_of(&status, MPI_DOUBLE) == 1);
  MPI_Message msg2;
  CHECK_MPI(MPI_Improbe(0, 4, MPI_COMM_WORLD, &flag, &msg2, &status));
  CHECK(flag && msg2 != msg);
  r[0] = r[1] = 0;
  MPI_Request req;
  CHECK_MPI(MPI_Imrecv(r, 2, MPI_DOUBLE, &msg, &req));
  CHECK(msg == MPI_MESSAGE_NULL);
  CHECK_MPI(MPI_Wait(&req, &status));
  CHECK(r[0] == 1.5 && r[1] == 2.5 && status.MPI_TAG == 4);
  CHECK_MPI(MPI_Mrecv(r, 2, MPI_DOUBLE, &msg2, &status));
  CHECK(count_of(&status, MPI_DOUBLE) == 1);
  CHECK_MPI(MPI_Iprobe(0, 4, MPI_COMM_WORLD, &flag, &status));
  CHECK(!flag);
}

/* A synchronous send completes only when a receive takes its message. */
static void test_synchronous(void)
{
  int v = 9, r = 0, flag = 1;
  MPI_Request sreq, rreq;
  CHECK_MPI(MPI_Issend(&v, 1, MPI_INT, 0, 0, MPI_COMM_WORLD, &sreq));
  CHECK_MPI(MPI_Test(&sreq, &flag, MPI_STATUS_IGNORE));
  CHECK(!flag && sreq != MPI_REQUEST_NULL);
  CHECK_MPI(MPI_Request_get_status(sreq, &flag, MPI_STATUS_IGNORE));
  CHECK(!flag);
  CHECK_MPI(MPI_Irecv(&r, 1, MPI_INT, 0, 0, MPI_COMM_WORLD, &rreq));
  CHECK_MPI(MPI_Request_get_status(sreq, &flag, MPI_STATUS_IGNORE));
  CHECK(flag && sreq != MPI_REQUEST_NULL);
  CHECK_MPI(MPI_Wait(&sreq, MPI_STATUS_IGNORE));
  CHECK_MPI(MPI_Wait(&rreq, MPI_STATUS_IGNORE));
  CHECK(r == 9);

  /* With the receive posted first, MPI_Ssend returns. */
  CHECK_MPI(MPI_Irecv(&r, 1, MPI_INT, 0, 1, MPI_COMM_WORLD, &rreq));
  v = 11;
  CHECK_MPI(MPI_Ssend(&v, 1, MPI_INT, 0, 1, MPI_COMM_WORLD));
  CHECK_MPI(MPI_Wait(&rreq, MPI_STATUS_IGNORE));
  CHECK(r == 11);
}

/* A receive, or a send whose message nobody has received, can be cancelled
 * (MPI-5.0 Section 3.8.4). */
static void test_cancel(void)
{
  int v = 1, flag = 0;
  MPI_Request req;
  MPI_Status status;
  CHECK_MPI(MPI_Issend(&v, 1, MPI_INT, 0, 0, MPI_COMM_WORLD, &req));
  CHECK_MPI(MPI_Cancel(&req));
  CHECK_MPI(MPI_Wait(&req, &status));
  CHECK(cancelled(&status));
  CHECK_MPI(MPI_Iprobe(0, 0, MPI_COMM_WORLD, &flag, MPI_STATUS_IGNORE));
  CHECK(!flag);

  /* A completed receive is not cancelled. */
  int r = 0;
  CHECK_MPI(MPI_Send(&v, 1, MPI_INT, 0, 0, MPI_COMM_WORLD));
  CHECK_MPI(MPI_Irecv(&r, 1, MPI_INT, 0, 0, MPI_COMM_WORLD, &req));
  CHECK_MPI(MPI_Cancel(&req));
  CHECK_MPI(MPI_Wait(&req, &status));
  CHECK(!cancelled(&status) && r == 1);

  MPI_Request null = MPI_REQUEST_NULL;
  CHECK(error_class(MPI_Cancel(&null)) == MPI_ERR_REQUEST);
  CHECK(error_class(MPI_Request_free(&null)) == MPI_ERR_REQUEST);
}

/* A receive whose request is freed still takes the next message that matches it. */
static void test_free_pending(void)
{
  int r = 0, v = 13;
  MPI_Request req;
  CHECK_MPI(MPI_Irecv(&r, 1, MPI_INT, 0, 2, MPI_COMM_WORLD, &req));
  CHECK_MPI(MPI_Request_free(&req));
  CHECK(req == MPI_REQUEST_NULL);
  CHECK_MPI(MPI_Send(&v, 1, MPI_INT, 0, 2, MPI_COMM_WORLD));
  CHECK(r == 13);
  int flag = 1;
  CHECK_MPI(MPI_Iprobe(0, 2, MPI_COMM_WORLD, &flag, MPI_STATUS_IGNORE));
  CHECK(!flag);
}

/* The functions that complete one, some or all of several requests. */
static void test_completion(void)
{
  int a = 0, b = 0, v = 4, idx = -5, flag = -1, outcount = -5, indices[3];
  MPI_Request reqs[3] = {MPI_REQUEST_NULL, MPI_REQUEST_NULL, MPI_REQUEST_NULL};
  MPI_Status statuses[3];

  CHECK_MPI(MPI_Testany(3, reqs, &idx, &flag, &statuses[0]));
  CHECK(flag && idx == MPI_UNDEFINED);
  CHECK_MPI(MPI_Waitany(3, reqs, &idx, &statuses[0]));
  CHECK(idx == MPI_UNDEFINED);
  CHECK_MPI(MPI_Testsome(3, reqs, &outcount, indices, statuses));
  CHECK(outcount == MPI_UNDEFINED);
  CHECK_MPI(MPI_Waitall(3, reqs, statuses));

  CHECK_MPI(MPI_Irecv(&a, 1, MPI_INT, 0, 0, MPI_COMM_WORLD, &reqs[0]));
  CHECK_MPI(MPI_Irecv(&b, 1, MPI_INT, 0, 1, MPI_COMM_WORLD, &reqs[2]));
  CHECK_MPI(MPI_Testall(3, reqs, &flag, statuses));
  CHECK(!flag && reqs[0] != MPI_REQUEST_NULL);
  CHECK_MPI(MPI_Testany(3, reqs, &idx, &flag, &statuses[0]));
  CHECK(!flag && idx == MPI_UNDEFINED);
  CHECK_MPI(MPI_Testsome(3, reqs, &outcount, indices, statuses));
  CHECK(outcount == 0);

  CHECK_MPI(MPI_Send(&v, 1, MPI_INT, 0, 1, MPI_COMM_WORLD));
  CHECK_MPI(MPI_Request_get_status_any(3, reqs, &idx, &flag, &statuses[0]));
  CHECK(flag && idx == 2 && reqs[2] != MPI_REQUEST_NULL);
  CHECK_MPI(MPI_Waitany(3, reqs, &idx, &statuses[0]));
  CHECK(idx == 2 && b == 4 && reqs[2] == MPI_REQUEST_NULL && statuses[0].MPI_TAG == 1);

  CHECK_MPI(MPI_Send(&v, 1, MPI_INT, 0, 0, MPI_COMM_WORLD));
  CHECK_MPI(MPI_Waitsome(3, reqs, &outcount, indices, statuses));
  CHECK(outcount == 1 && indices[0] == 0 && a == 4);

  /* An error in one operation is reported in its status. */
  char text[4] = "abc", small[1];
  CHECK_MPI(MPI_Send(text, 3, MPI_CHAR, 0, 0, MPI_COMM_WORLD));
  CHECK_MPI(MPI_Irecv(small, 1, MPI_CHAR, 0, 0, MPI_COMM_WORLD, &reqs[0]));
  CHECK_MPI(MPI_Isend(&v, 1, MPI_INT, MPI_PROC_NULL, 0, MPI_COMM_WORLD, &reqs[1]));
  CHECK(error_class(MPI_Waitall(2, reqs, statuses)) == MPI_ERR_IN_STATUS);
  CHECK(error_class(statuses[0].MPI_ERROR) == MPI_ERR_TRUNCATE);
  CHECK(statuses[1].MPI_ERROR == MPI_SUCCESS);
}

/* A persistent request can be started again once it is complete. */
static void test_persistent(void)
{
  int v = 0, r = 0;
  MPI_Request reqs[2];
  CHECK_MPI(MPI_Send_init(&v, 1, MPI_INT, 0, 6, MPI_COMM_WORLD, &reqs[0]));
  CHECK_MPI(MPI_Recv_init(&r, 1, MPI_INT, 0, 6, MPI_COMM_WORLD, &reqs[1]));
  int flag = 0;
  CHECK_MPI(MPI_Request_get_status(reqs[1], &flag, MPI_STATUS_IGNORE));
  CHECK(flag); /* inactive */
  for (int i = 1; i <= 3; i++) {
    v = 100 * i;
    CHECK_MPI(MPI_Startall(2, reqs));
    MPI_Status statuses[2];
    CHECK_MPI(MPI_Waitall(2, reqs, statuses));
    CHECK(r == 100 * i && statuses[1].MPI_TAG == 6);
    CHECK(reqs[0] != MPI_REQUEST_NULL && reqs[1] != MPI_REQUEST_NULL);
  }
  /* A persistent receive started before the send. */
  CHECK_MPI(MPI_Start(&reqs[1]));
  CHECK_MPI(MPI_Test(&reqs[1], &flag, MPI_STATUS_IGNORE));
  CHECK(!flag);
  v = 7;
  CHECK_MPI(MPI_Start(&reqs[0]));
  CHECK_MPI(MPI_Waitall(2, reqs, MPI_STATUSES_IGNORE));
  CHECK(r == 7);
  CHECK_MPI(MPI_Request_free(&reqs[0]));
  CHECK_MPI(MPI_Request_free(&reqs[1]));
}

/* MPI_Sendrecv and MPI_Sendrecv_replace receive the oldest matching message, which may
 * be an earlier one. */
static void test_sendrecv(void)
{
  int earlier = 1, mine = 2, r = 0;
  CHECK_MPI(MPI_Send(&earlier, 1, MPI_INT, 0, 0, MPI_COMM_WORLD));
  CHECK_MPI(MPI_Sendrecv(&mine, 1, MPI_INT, 0, 0, &r, 1, MPI_INT, 0, 0, MPI_COMM_WORLD, MPI_STATUS_IGNORE));
  CHECK(r == 1);
  int buf = 3;
  CHECK_MPI(MPI_Sendrecv_replace(&buf, 1, MPI_INT, 0, 0, 0, 0, MPI_COMM_WORLD, MPI_STATUS_IGNORE));
  CHECK(buf == 2);
  CHECK_MPI(MPI_Recv(&r, 1, MPI_INT, 0, 0, MPI_COMM_WORLD, MPI_STATUS_IGNORE));
  CHECK(r == 3);

  MPI_Request req;
  CHECK_MPI(MPI_Isendrecv_replace(&buf, 1, MPI_INT, 0, 5, 0, 5, MPI_COMM_WORLD, &req));
  CHECK_MPI(MPI_Wait(&req, MPI_STATUS_IGNORE));
  CHECK(buf == 2);
}

/* Sends and receives with arguments outside the allowed ranges fail. */
static void test_bad_arguments(void)
{
  int v = 0;
  CHECK(error_class(MPI_Send(&v, 1, MPI_INT, 1, 0, MPI_COMM_WORLD)) == MPI_ERR_RANK);
  CHECK(error_class(MPI_Send(&v, 1, MPI_INT, 0, -1, MPI_COMM_WORLD)) == MPI_ERR_TAG);
  CHECK(error_class(MPI_Send(&v, -1, MPI_INT, 0, 0, MPI_COMM_WORLD)) == MPI_ERR_COUNT);
  MPI_Request req;
  CHECK(error_class(MPI_Irecv(&v, 1, MPI_INT, 2, 0, MPI_COMM_WORLD, &req)) == MPI_ERR_RANK);
  CHECK(error_class(MPI_Irecv(&v, 1, MPI_INT, 0, -7, MPI_COMM_WORLD, &req)) == MPI_ERR_TAG);
}

int main(int argc, char **argv)
{
  CHECK_MPI(MPI_Init(&argc, &argv));
  CHECK_MPI(MPI_Comm_set_errhandler(MPI_COMM_WORLD, MPI_ERRORS_RETURN));
  CHECK_MPI(MPI_Comm_set_errhandler(MPI_COMM_SELF, MPI_ERRORS_RETURN));
  test_send_then_recv();
  test_order();
  test_communicators();
  test_truncate_and_count();
  test_proc_null();
  test_probe();
  test_synchronous();
  test_cancel();
  test_free_pending();
  test_completion();
  test_persistent();
  test_sendrecv();
  test_bad_arguments();
  /* Every message has been received. */
  int flag = 1;
  CHECK_MPI(MPI_Iprobe(MPI_ANY_SOURCE, MPI_ANY_TAG, MPI_COMM_WORLD, &flag, MPI_STATUS_IGNORE));
  CHECK(!flag);
  CHECK_MPI(MPI_Finalize());
  printf("point-to-point tests passed\n");
  return 0;
}
