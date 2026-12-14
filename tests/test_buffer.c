/* Tests the buffers for buffered mode (MPI-5.0 Section 3.6) with one process.
 *
 * The test attaches and detaches buffers for the process, for communicators and for a
 * session, as Examples 3.11 and 3.12 do, checks that each detach returns the address and
 * size given to its attach, MPI_BUFFER_AUTOMATIC included, and that buffered sends and the
 * flush functions work with the buffers attached.
 *
 * Every check holds for any MPI run with one process, except those run with the argument
 * "stub", which check the stub's answers to erroneous calls. */
#include <mpi.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "check.h"

static int error_class(int err)
{
  int cls = MPI_SUCCESS;
  MPI_Error_class(err, &cls);
  return cls;
}

/* Whether a detach result says that no buffer was attached. */
static int none(int err, void *addr, MPI_Count size)
{
  return err == MPI_SUCCESS && addr == NULL && size == 0;
}

#define SIZE1 (10000 + MPI_BSEND_OVERHEAD)
#define SIZE2 (20000 + MPI_BSEND_OVERHEAD)

/* Example 3.11: a detached buffer can be attached again. */
static void test_process(void)
{
  char *buf = malloc(SIZE1), *addr = NULL;
  int size = -1;
  CHECK_MPI(MPI_Buffer_attach(buf, SIZE1));
  CHECK_MPI(MPI_Buffer_detach(&addr, &size));
  CHECK(addr == buf && size == SIZE1);
  CHECK_MPI(MPI_Buffer_attach(addr, size));
  CHECK_MPI(MPI_Buffer_flush());
  MPI_Request req;
  CHECK_MPI(MPI_Buffer_iflush(&req));
  CHECK_MPI(MPI_Wait(&req, MPI_STATUS_IGNORE));
  MPI_Count csize = -1;
  addr = NULL;
  CHECK_MPI(MPI_Buffer_detach_c(&addr, &csize));
  CHECK(addr == buf && csize == SIZE1);
  CHECK_MPI(MPI_Buffer_attach_c(buf, 100));
  CHECK_MPI(MPI_Buffer_detach(&addr, &size));
  CHECK(addr == buf && size == 100);

  /* With MPI_BUFFER_AUTOMATIC, the detach returns MPI_BUFFER_AUTOMATIC. */
  CHECK_MPI(MPI_Buffer_attach(MPI_BUFFER_AUTOMATIC, 0));
  CHECK_MPI(MPI_Buffer_detach(&addr, &size));
  CHECK(addr == MPI_BUFFER_AUTOMATIC);
  free(buf);
}

/* Example 3.12: a communicator buffer and a process buffer are separate. */
static void test_comm(void)
{
  MPI_Comm dup;
  CHECK_MPI(MPI_Comm_dup(MPI_COMM_WORLD, &dup));
  char *buf1 = malloc(SIZE1), *buf2 = malloc(SIZE2), *addr = NULL;
  int size = -1;
  CHECK_MPI(MPI_Comm_attach_buffer(MPI_COMM_WORLD, buf2, SIZE2));
  CHECK_MPI(MPI_Buffer_attach(buf1, SIZE1));
  CHECK_MPI(MPI_Comm_attach_buffer(dup, MPI_BUFFER_AUTOMATIC, 0));
  CHECK_MPI(MPI_Comm_flush_buffer(MPI_COMM_WORLD));
  MPI_Request req;
  CHECK_MPI(MPI_Comm_iflush_buffer(dup, &req));
  CHECK_MPI(MPI_Wait(&req, MPI_STATUS_IGNORE));
  CHECK_MPI(MPI_Comm_detach_buffer(MPI_COMM_WORLD, &addr, &size));
  CHECK(addr == buf2 && size == SIZE2);
  CHECK_MPI(MPI_Comm_detach_buffer(dup, &addr, &size));
  CHECK(addr == MPI_BUFFER_AUTOMATIC);
  MPI_Count csize = -1;
  CHECK_MPI(MPI_Buffer_detach_c(&addr, &csize));
  CHECK(addr == buf1 && csize == SIZE1);
  CHECK_MPI(MPI_Comm_attach_buffer_c(dup, buf2, 64));
  CHECK_MPI(MPI_Comm_detach_buffer_c(dup, &addr, &csize));
  CHECK(addr == buf2 && csize == 64);
  CHECK_MPI(MPI_Comm_free(&dup));
  free(buf1);
  free(buf2);
}

static void test_session(void)
{
  MPI_Session session;
  CHECK_MPI(MPI_Session_init(MPI_INFO_NULL, MPI_ERRORS_RETURN, &session));
  char *buf = malloc(SIZE1), *addr = NULL;
  int size = -1;
  CHECK_MPI(MPI_Session_attach_buffer(session, buf, SIZE1));
  CHECK_MPI(MPI_Session_flush_buffer(session));
  MPI_Request req;
  CHECK_MPI(MPI_Session_iflush_buffer(session, &req));
  CHECK_MPI(MPI_Wait(&req, MPI_STATUS_IGNORE));
  CHECK_MPI(MPI_Session_detach_buffer(session, &addr, &size));
  CHECK(addr == buf && size == SIZE1);
  MPI_Count csize = -1;
  CHECK_MPI(MPI_Session_attach_buffer_c(session, MPI_BUFFER_AUTOMATIC, 0));
  CHECK_MPI(MPI_Session_detach_buffer_c(session, &addr, &csize));
  CHECK(addr == MPI_BUFFER_AUTOMATIC);
  CHECK_MPI(MPI_Session_finalize(&session));
  free(buf);
}

/* Buffered sends through an attached buffer arrive like other sends. */
static void test_bsend(void)
{
  int size = 0;
  CHECK_MPI(MPI_Pack_size(4, MPI_INT, MPI_COMM_WORLD, &size));
  size = 3 * (size + MPI_BSEND_OVERHEAD);
  char *buf = malloc(size), *addr = NULL;
  CHECK_MPI(MPI_Buffer_attach(buf, size));
  int send[4] = {1, 2, 3, 4}, recv[4];
  CHECK_MPI(MPI_Bsend(send, 4, MPI_INT, 0, 1, MPI_COMM_WORLD));
  MPI_Request reqs[2];
  CHECK_MPI(MPI_Ibsend(send, 4, MPI_INT, 0, 2, MPI_COMM_WORLD, &reqs[0]));
  CHECK_MPI(MPI_Bsend_init(send, 4, MPI_INT, 0, 3, MPI_COMM_WORLD, &reqs[1]));
  CHECK_MPI(MPI_Start(&reqs[1]));
  CHECK_MPI(MPI_Waitall(2, reqs, MPI_STATUSES_IGNORE));
  for (int tag = 3; tag >= 1; tag--)
  {
    memset(recv, 0, sizeof(recv));
    CHECK_MPI(MPI_Recv(recv, 4, MPI_INT, 0, tag, MPI_COMM_WORLD, MPI_STATUS_IGNORE));
    CHECK(recv[0] == 1 && recv[3] == 4);
  }
  CHECK_MPI(MPI_Request_free(&reqs[1]));
  CHECK_MPI(MPI_Buffer_detach(&addr, &size));
  CHECK(addr == buf);
  free(buf);
}

static void test_stub(void)
{
  char buf[64];
  void *addr = NULL;
  int size = -1;
  MPI_Count csize = -1;
  /* One buffer per scope. A detach without an attached buffer returns a null address and
   * size 0. */
  addr = buf;
  size = -1;
  int err = MPI_Buffer_detach(&addr, &size);
  CHECK(none(err, addr, size));
  addr = buf;
  csize = -1;
  err = MPI_Buffer_detach_c(&addr, &csize);
  CHECK(none(err, addr, csize));
  CHECK_MPI(MPI_Buffer_attach(buf, sizeof(buf)));
  CHECK(error_class(MPI_Buffer_attach(buf, sizeof(buf))) == MPI_ERR_BUFFER);
  CHECK(error_class(MPI_Buffer_attach(MPI_BUFFER_AUTOMATIC, 0)) == MPI_ERR_BUFFER);
  CHECK(error_class(MPI_Buffer_detach(NULL, &size)) == MPI_ERR_ARG);
  CHECK(error_class(MPI_Buffer_detach(&addr, NULL)) == MPI_ERR_ARG);
  CHECK(error_class(MPI_Buffer_detach_c(&addr, NULL)) == MPI_ERR_ARG);
  CHECK_MPI(MPI_Buffer_detach(&addr, &size));
  CHECK(error_class(MPI_Buffer_attach(buf, -1)) == MPI_ERR_ARG);
  CHECK(error_class(MPI_Buffer_iflush(NULL)) == MPI_ERR_ARG);
  /* A size an int cannot hold is MPI_UNDEFINED. */
  CHECK_MPI(MPI_Buffer_attach_c(buf, (MPI_Count)INT_MAX + 1));
  CHECK_MPI(MPI_Buffer_detach(&addr, &size));
  CHECK(addr == buf && size == MPI_UNDEFINED);

  /* Invalid communicators and sessions. */
  CHECK(error_class(MPI_Comm_attach_buffer(MPI_COMM_NULL, buf, 8)) == MPI_ERR_COMM);
  CHECK(error_class(MPI_Comm_detach_buffer(MPI_COMM_NULL, &addr, &size)) == MPI_ERR_COMM);
  CHECK(error_class(MPI_Comm_flush_buffer(MPI_COMM_NULL)) == MPI_ERR_COMM);
  MPI_Request req;
  CHECK(error_class(MPI_Comm_iflush_buffer(MPI_COMM_NULL, &req)) == MPI_ERR_COMM);
  CHECK(error_class(MPI_Session_attach_buffer(MPI_SESSION_NULL, buf, 8)) == MPI_ERR_SESSION);
  CHECK(error_class(MPI_Session_detach_buffer_c(MPI_SESSION_NULL, &addr, &csize)) == MPI_ERR_SESSION);
  CHECK(error_class(MPI_Session_flush_buffer(MPI_SESSION_NULL)) == MPI_ERR_SESSION);
  CHECK(error_class(MPI_Session_iflush_buffer(MPI_SESSION_NULL, &req)) == MPI_ERR_SESSION);
  addr = buf;
  size = -1;
  err = MPI_Comm_detach_buffer(MPI_COMM_WORLD, &addr, &size);
  CHECK(none(err, addr, size));
  CHECK_MPI(MPI_Comm_attach_buffer(MPI_COMM_SELF, buf, 8));
  CHECK(error_class(MPI_Comm_attach_buffer_c(MPI_COMM_SELF, buf, 8)) == MPI_ERR_BUFFER);
  CHECK_MPI(MPI_Comm_detach_buffer(MPI_COMM_SELF, &addr, &size));

  /* Freeing a communicator or finalizing a session drops its buffer: a new communicator or
   * session has none, even if it reuses the handle. */
  MPI_Comm dup;
  CHECK_MPI(MPI_Comm_dup(MPI_COMM_WORLD, &dup));
  CHECK_MPI(MPI_Comm_attach_buffer(dup, buf, 8));
  CHECK_MPI(MPI_Comm_free(&dup));
  CHECK_MPI(MPI_Comm_dup(MPI_COMM_WORLD, &dup));
  addr = buf;
  size = -1;
  err = MPI_Comm_detach_buffer(dup, &addr, &size);
  CHECK(none(err, addr, size));
  CHECK_MPI(MPI_Comm_free(&dup));
  MPI_Session session;
  CHECK_MPI(MPI_Session_init(MPI_INFO_NULL, MPI_ERRORS_RETURN, &session));
  CHECK_MPI(MPI_Session_attach_buffer(session, buf, 8));
  CHECK(error_class(MPI_Session_attach_buffer(session, buf, 8)) == MPI_ERR_BUFFER);
  CHECK_MPI(MPI_Session_finalize(&session));
  CHECK_MPI(MPI_Session_init(MPI_INFO_NULL, MPI_ERRORS_RETURN, &session));
  addr = buf;
  size = -1;
  err = MPI_Session_detach_buffer(session, &addr, &size);
  CHECK(none(err, addr, size));
  CHECK_MPI(MPI_Session_finalize(&session));

  /* The size given with MPI_BUFFER_AUTOMATIC is irrelevant; the stub returns 0. */
  CHECK_MPI(MPI_Buffer_attach(MPI_BUFFER_AUTOMATIC, -1));
  size = -1;
  CHECK_MPI(MPI_Buffer_detach(&addr, &size));
  CHECK(addr == MPI_BUFFER_AUTOMATIC && size == 0);

  /* The stub reuses the id of a freed communicator once its ids wrap around. A buffer of a
   * freed communicator is not attached to the next communicator with the same handle, and a
   * communicator buffer is separate from a session buffer with the same handle value. */
  CHECK_MPI(MPI_Comm_dup(MPI_COMM_WORLD, &dup));
  MPI_Comm first = dup;
  CHECK_MPI(MPI_Comm_attach_buffer(dup, buf, 8));
  CHECK_MPI(MPI_Comm_free(&dup));
  CHECK_MPI(MPI_Session_init(MPI_INFO_NULL, MPI_ERRORS_RETURN, &session));
  CHECK_MPI(MPI_Session_attach_buffer(session, buf, 16));
  int reused = 0, same_value = 0;
  for (int k = 0; k < 70000 && !(reused && same_value); k++)
  {
    CHECK_MPI(MPI_Comm_dup(MPI_COMM_WORLD, &dup));
    if (dup == first)
    {
      reused = 1;
      addr = buf;
  size = -1;
  err = MPI_Comm_detach_buffer(dup, &addr, &size);
  CHECK(none(err, addr, size));
    }
    if ((intptr_t)dup == (intptr_t)session)
    {
      same_value = 1;
      addr = buf;
  size = -1;
  err = MPI_Comm_detach_buffer(dup, &addr, &size);
  CHECK(none(err, addr, size));
    }
    CHECK_MPI(MPI_Comm_free(&dup));
  }
  CHECK(reused && same_value);
  CHECK_MPI(MPI_Session_detach_buffer(session, &addr, &size));
  CHECK(addr == buf && size == 16);
  CHECK_MPI(MPI_Session_finalize(&session));

  /* The stub copies every message at once, so a buffered send needs no buffer. */
  int v = 5, w = 0;
  CHECK_MPI(MPI_Bsend(&v, 1, MPI_INT, 0, 0, MPI_COMM_WORLD));
  CHECK_MPI(MPI_Recv(&w, 1, MPI_INT, 0, 0, MPI_COMM_WORLD, MPI_STATUS_IGNORE));
  CHECK(w == 5);
}

int main(int argc, char **argv)
{
  int stub = argc > 1 && strcmp(argv[1], "stub") == 0;
  CHECK_MPI(MPI_Init(&argc, &argv));
  CHECK_MPI(MPI_Comm_set_errhandler(MPI_COMM_WORLD, MPI_ERRORS_RETURN));
  CHECK_MPI(MPI_Comm_set_errhandler(MPI_COMM_SELF, MPI_ERRORS_RETURN));
  test_process();
  test_comm();
  test_session();
  test_bsend();
  if (stub)
    test_stub();
  CHECK_MPI(MPI_Finalize());
  printf("test_buffer: all checks passed\n");
  return 0;
}
