/* Tests generalized requests (MPI-5.0 Section 13.2) with one process.
 *
 * The test checks when the query, free and cancel callbacks run and what they get: a
 * pending request does not complete, MPI_Cancel passes whether the request is complete,
 * MPI_Request_get_status runs only the query, a completion function runs the query and then
 * the free callback and returns their errors, and MPI_Request_free defers the free callback
 * to MPI_Grequest_complete.
 *
 * Every check holds for any MPI run with one process, except those run with the argument
 * "stub", which check the stub's answers to erroneous calls and to waits that cannot end. */
#include <mpi.h>
#include <string.h>

#include "check.h"

static int error_class(int err)
{
  int cls = MPI_SUCCESS;
  MPI_Error_class(err, &cls);
  return cls;
}

/* The extra state: what the callbacks were called with, and what they return. */
struct state
{
  char log[16]; /* 'q', 'f' and 'c' (cancel of a pending request) or 'C' (of a complete one) */
  int nlog;
  int query_err, free_err, cancel_err;
  int status_error; /* if nonzero, the query sets the error field of the status to it */
  int status_valid; /* the query got a status it could write */
};

static void log_call(struct state *st, char c)
{
  if (st->nlog < (int)sizeof(st->log) - 1)
    st->log[st->nlog++] = c;
  st->log[st->nlog] = '\0';
}

static int query_fn(void *extra, MPI_Status *status)
{
  struct state *st = (struct state *)extra;
  log_call(st, 'q');
  st->status_valid = status != NULL && status != MPI_STATUS_IGNORE;
  if (st->status_valid)
  {
    MPI_Status_set_source(status, 3);
    MPI_Status_set_tag(status, 7);
    MPI_Status_set_elements(status, MPI_INT, 2);
    MPI_Status_set_cancelled(status, 0);
    if (st->status_error)
      MPI_Status_set_error(status, st->status_error);
  }
  return st->query_err;
}

static int free_fn(void *extra)
{
  struct state *st = (struct state *)extra;
  log_call(st, 'f');
  return st->free_err;
}

static int cancel_fn(void *extra, int complete)
{
  struct state *st = (struct state *)extra;
  log_call(st, complete ? 'C' : 'c');
  return st->cancel_err;
}

static void start(struct state *st, MPI_Request *req)
{
  memset(st, 0, sizeof(*st));
  CHECK_MPI(MPI_Grequest_start(query_fn, free_fn, cancel_fn, st, req));
  CHECK(*req != MPI_REQUEST_NULL);
}

static void test_life_cycle(void)
{
  struct state st;
  MPI_Request req;
  start(&st, &req);
  int flag = 1;
  CHECK_MPI(MPI_Test(&req, &flag, MPI_STATUS_IGNORE));
  CHECK(!flag && req != MPI_REQUEST_NULL);
  CHECK_MPI(MPI_Request_get_status(req, &flag, MPI_STATUS_IGNORE));
  CHECK(!flag);
  CHECK_MPI(MPI_Cancel(&req));
  CHECK(strcmp(st.log, "c") == 0);

  CHECK_MPI(MPI_Grequest_complete(req));
  CHECK_MPI(MPI_Cancel(&req));
  CHECK(strcmp(st.log, "cC") == 0);
  /* MPI_Request_get_status runs the query only, and keeps the request. */
  MPI_Status status;
  CHECK_MPI(MPI_Request_get_status(req, &flag, &status));
  CHECK(flag && strcmp(st.log, "cCq") == 0 && req != MPI_REQUEST_NULL);
  CHECK(status.MPI_SOURCE == 3 && status.MPI_TAG == 7);
  /* The completion runs the query, then the free callback. */
  memset(&status, 0, sizeof(status));
  CHECK_MPI(MPI_Test(&req, &flag, &status));
  CHECK(flag && req == MPI_REQUEST_NULL && strcmp(st.log, "cCqqf") == 0);
  int count = -1, cancelled = -1;
  CHECK_MPI(MPI_Get_count(&status, MPI_INT, &count));
  CHECK_MPI(MPI_Test_cancelled(&status, &cancelled));
  CHECK(status.MPI_SOURCE == 3 && status.MPI_TAG == 7 && count == 2 && !cancelled);

  /* With MPI_STATUS_IGNORE, the query still gets a status it can write. */
  start(&st, &req);
  CHECK_MPI(MPI_Grequest_complete(req));
  CHECK_MPI(MPI_Wait(&req, MPI_STATUS_IGNORE));
  CHECK(st.status_valid && strcmp(st.log, "qf") == 0);
}

/* The callbacks' errors are returned by the calls that ran them; a completion function
 * returns the error of the free callback, the last one it runs. */
static void test_errors(void)
{
  struct state st;
  MPI_Request req;
  start(&st, &req);
  st.cancel_err = MPI_ERR_BUFFER;
  CHECK(error_class(MPI_Cancel(&req)) == MPI_ERR_BUFFER);
  /* The free callback runs after a failed query. Which error the completion returns then
   * differs between implementations; test_stub checks the stub's. */
  st.query_err = MPI_ERR_BUFFER;
  CHECK_MPI(MPI_Grequest_complete(req));
  MPI_Wait(&req, MPI_STATUS_IGNORE);
  CHECK(req == MPI_REQUEST_NULL && strcmp(st.log, "cqf") == 0);

  start(&st, &req);
  st.free_err = MPI_ERR_TAG;
  CHECK_MPI(MPI_Grequest_complete(req));
  CHECK(error_class(MPI_Wait(&req, MPI_STATUS_IGNORE)) == MPI_ERR_TAG);

  /* MPI_Request_get_status and its multiple forms return the error of the query. */
  start(&st, &req);
  st.query_err = MPI_ERR_BUFFER;
  CHECK_MPI(MPI_Grequest_complete(req));
  int flag = 0, index = -1, outcount = -1, indices[2];
  CHECK(error_class(MPI_Request_get_status(req, &flag, MPI_STATUS_IGNORE)) == MPI_ERR_BUFFER);
  CHECK(flag);
  CHECK(error_class(MPI_Request_get_status_any(1, &req, &index, &flag, MPI_STATUS_IGNORE)) == MPI_ERR_BUFFER);
  CHECK(flag && index == 0);
  MPI_Status one[1];
  CHECK(MPI_Request_get_status_all(1, &req, &flag, one) == MPI_ERR_IN_STATUS);
  CHECK(flag && error_class(one[0].MPI_ERROR) == MPI_ERR_BUFFER);
  CHECK(MPI_Request_get_status_some(1, &req, &outcount, indices, one) == MPI_ERR_IN_STATUS);
  CHECK(outcount == 1 && indices[0] == 0 && error_class(one[0].MPI_ERROR) == MPI_ERR_BUFFER);
  CHECK(req != MPI_REQUEST_NULL && strcmp(st.log, "qqqq") == 0);
  st.query_err = MPI_SUCCESS;
  CHECK_MPI(MPI_Wait(&req, MPI_STATUS_IGNORE));

  /* A multiple completion reports the error of each request in its status. */
  struct state a, b;
  MPI_Request reqs[2];
  start(&a, &reqs[0]);
  start(&b, &reqs[1]);
  b.free_err = MPI_ERR_TAG;
  CHECK_MPI(MPI_Grequest_complete(reqs[0]));
  CHECK_MPI(MPI_Grequest_complete(reqs[1]));
  MPI_Status statuses[2];
  CHECK(MPI_Waitall(2, reqs, statuses) == MPI_ERR_IN_STATUS);
  CHECK(statuses[0].MPI_ERROR == MPI_SUCCESS && error_class(statuses[1].MPI_ERROR) == MPI_ERR_TAG);
  CHECK(reqs[0] == MPI_REQUEST_NULL && reqs[1] == MPI_REQUEST_NULL);
  CHECK(strcmp(a.log, "qf") == 0 && strcmp(b.log, "qf") == 0);
}

/* MPI_Request_free runs the free callback at once if the request is complete, and
 * otherwise MPI_Grequest_complete runs it, through a copy of the handle. */
static void test_request_free(void)
{
  struct state st;
  MPI_Request req, copy;
  start(&st, &req);
  copy = req;
  CHECK_MPI(MPI_Request_free(&req));
  CHECK(req == MPI_REQUEST_NULL && st.nlog == 0);
  st.free_err = MPI_ERR_TAG;
  CHECK(error_class(MPI_Grequest_complete(copy)) == MPI_ERR_TAG);
  CHECK(strcmp(st.log, "f") == 0);

  start(&st, &req);
  CHECK_MPI(MPI_Grequest_complete(req));
  CHECK(st.nlog == 0);
  CHECK_MPI(MPI_Request_free(&req));
  CHECK(req == MPI_REQUEST_NULL && strcmp(st.log, "f") == 0);
}

/* Callbacks may start generalized requests; enough of them that the stub's table moves. */
#define NNESTED 100
static MPI_Request nested[2 * NNESTED];
static int nnested = 0;

static int noop_query(void *extra, MPI_Status *status) { return MPI_SUCCESS; }
static int noop_free(void *extra) { return MPI_SUCCESS; }
static int noop_cancel(void *extra, int complete) { return MPI_SUCCESS; }

static int start_many(void)
{
  for (int k = 0; k < NNESTED; k++)
    if (MPI_Grequest_start(noop_query, noop_free, noop_cancel, NULL, &nested[nnested++]) != MPI_SUCCESS)
      return MPI_ERR_OTHER;
  return MPI_SUCCESS;
}

static int query_starting(void *extra, MPI_Status *status)
{
  log_call((struct state *)extra, 'q');
  MPI_Status_set_tag(status, 9);
  return start_many();
}

static int free_starting(void *extra)
{
  log_call((struct state *)extra, 'f');
  return start_many();
}

static void test_nested(void)
{
  struct state st;
  memset(&st, 0, sizeof(st));
  MPI_Request req;
  CHECK_MPI(MPI_Grequest_start(query_starting, free_starting, cancel_fn, &st, &req));
  CHECK_MPI(MPI_Grequest_complete(req));
  MPI_Status status;
  CHECK_MPI(MPI_Wait(&req, &status));
  CHECK(req == MPI_REQUEST_NULL && status.MPI_TAG == 9 && strcmp(st.log, "qf") == 0);
  CHECK(nnested == 2 * NNESTED);
  for (int k = 0; k < nnested; k++)
  {
    CHECK_MPI(MPI_Grequest_complete(nested[k]));
    CHECK_MPI(MPI_Wait(&nested[k], MPI_STATUS_IGNORE));
  }
}

/* The completion functions find the complete request among pending ones. */
static void test_any(void)
{
  struct state a, b;
  MPI_Request reqs[2];
  start(&a, &reqs[0]);
  start(&b, &reqs[1]);
  CHECK_MPI(MPI_Grequest_complete(reqs[1]));
  int index = -1, flag = 0, outcount = -1, indices[2];
  CHECK_MPI(MPI_Testany(2, reqs, &index, &flag, MPI_STATUS_IGNORE));
  CHECK(flag && index == 1 && reqs[1] == MPI_REQUEST_NULL && strcmp(b.log, "qf") == 0);
  CHECK_MPI(MPI_Testsome(2, reqs, &outcount, indices, MPI_STATUSES_IGNORE));
  CHECK(outcount == 0 && a.nlog == 0);
  CHECK_MPI(MPI_Grequest_complete(reqs[0]));
  CHECK_MPI(MPI_Waitany(2, reqs, &index, MPI_STATUS_IGNORE));
  CHECK(index == 0 && reqs[0] == MPI_REQUEST_NULL && strcmp(a.log, "qf") == 0);
}

static void test_stub(void)
{
  struct state st;
  MPI_Request req;
  /* A failed query alone gives its error; with both callbacks failing, the free callback's
   * error, the last one, wins (Section 13.2). */
  start(&st, &req);
  st.query_err = MPI_ERR_BUFFER;
  CHECK_MPI(MPI_Grequest_complete(req));
  CHECK(error_class(MPI_Wait(&req, MPI_STATUS_IGNORE)) == MPI_ERR_BUFFER);
  start(&st, &req);
  st.query_err = MPI_ERR_BUFFER;
  st.free_err = MPI_ERR_TAG;
  CHECK_MPI(MPI_Grequest_complete(req));
  CHECK(error_class(MPI_Wait(&req, MPI_STATUS_IGNORE)) == MPI_ERR_TAG);

  /* A successful multiple status call keeps an error field that the query set. The
   * standard tells users not to set it, so only the stub's answer is checked. */
  start(&st, &req);
  st.status_error = MPI_ERR_OTHER;
  CHECK_MPI(MPI_Grequest_complete(req));
  MPI_Status one[1];
  int flag = 0;
  CHECK_MPI(MPI_Request_get_status_all(1, &req, &flag, one));
  CHECK(flag && one[0].MPI_ERROR == MPI_ERR_OTHER);
  int outcount = -1, indices[1];
  CHECK_MPI(MPI_Request_get_status_some(1, &req, &outcount, indices, one));
  CHECK(outcount == 1 && one[0].MPI_ERROR == MPI_ERR_OTHER);
  MPI_Request copy = req;
  CHECK_MPI(MPI_Waitall(1, &req, one));
  CHECK(one[0].MPI_ERROR == MPI_ERR_OTHER);

  /* Every completion and status function rejects a stale handle. */
  MPI_Status stale;
  int index = -1;
  CHECK(error_class(MPI_Wait(&copy, &stale)) == MPI_ERR_REQUEST);
  CHECK(error_class(MPI_Test(&copy, &flag, &stale)) == MPI_ERR_REQUEST);
  CHECK(error_class(MPI_Request_free(&copy)) == MPI_ERR_REQUEST);
  CHECK(error_class(MPI_Cancel(&copy)) == MPI_ERR_REQUEST);
  CHECK(error_class(MPI_Request_get_status(copy, &flag, &stale)) == MPI_ERR_REQUEST);
  CHECK(error_class(MPI_Waitall(1, &copy, one)) == MPI_ERR_REQUEST);
  CHECK(error_class(MPI_Waitany(1, &copy, &index, &stale)) == MPI_ERR_REQUEST);
  CHECK(error_class(MPI_Waitsome(1, &copy, &outcount, indices, one)) == MPI_ERR_REQUEST);
  CHECK(error_class(MPI_Testall(1, &copy, &flag, one)) == MPI_ERR_REQUEST);
  CHECK(error_class(MPI_Testany(1, &copy, &index, &flag, &stale)) == MPI_ERR_REQUEST);
  CHECK(error_class(MPI_Testsome(1, &copy, &outcount, indices, one)) == MPI_ERR_REQUEST);
  CHECK(error_class(MPI_Request_get_status_all(1, &copy, &flag, one)) == MPI_ERR_REQUEST);
  CHECK(error_class(MPI_Request_get_status_any(1, &copy, &index, &flag, &stale)) == MPI_ERR_REQUEST);
  CHECK(error_class(MPI_Request_get_status_some(1, &copy, &outcount, indices, one)) == MPI_ERR_REQUEST);

  CHECK(error_class(MPI_Grequest_start(query_fn, free_fn, cancel_fn, &st, NULL)) == MPI_ERR_ARG);
  start(&st, &req);
  /* No other thread can complete the request while the only one waits. */
  CHECK(error_class(MPI_Wait(&req, MPI_STATUS_IGNORE)) == MPI_ERR_OTHER);
  CHECK(req != MPI_REQUEST_NULL && st.nlog == 0);
  CHECK_MPI(MPI_Grequest_complete(req));
  CHECK(error_class(MPI_Grequest_complete(req)) == MPI_ERR_REQUEST);
  MPI_Request old = req;
  CHECK_MPI(MPI_Wait(&req, MPI_STATUS_IGNORE));
  /* The handle of a freed request is not valid any more. */
  CHECK(error_class(MPI_Grequest_complete(old)) == MPI_ERR_REQUEST);
  CHECK(error_class(MPI_Grequest_complete(MPI_REQUEST_NULL)) == MPI_ERR_REQUEST);
  /* A stale handle stays invalid when a new request reuses the entry it named. */
  for (int k = 0; k < 3; k++)
  {
    start(&st, &req);
    CHECK(req != old);
    CHECK(error_class(MPI_Grequest_complete(old)) == MPI_ERR_REQUEST);
    int flag = 1;
    CHECK_MPI(MPI_Test(&req, &flag, MPI_STATUS_IGNORE));
    CHECK(!flag && st.nlog == 0);
    CHECK_MPI(MPI_Grequest_complete(req));
    CHECK_MPI(MPI_Wait(&req, MPI_STATUS_IGNORE));
  }
  /* Released entries are reused: more requests than the table holds can run one after
   * another. */
  for (int k = 0; k < 70000; k++)
  {
    CHECK_MPI(MPI_Grequest_start(NULL, NULL, NULL, NULL, &req));
    CHECK_MPI(MPI_Grequest_complete(req));
    CHECK_MPI(MPI_Wait(&req, MPI_STATUS_IGNORE));
  }
  /* Only a persistent request can be started. */
  start(&st, &req);
  CHECK(error_class(MPI_Start(&req)) == MPI_ERR_REQUEST);
  CHECK(error_class(MPI_Startall(1, &req)) == MPI_ERR_REQUEST);
  CHECK_MPI(MPI_Grequest_complete(req));
  CHECK_MPI(MPI_Wait(&req, MPI_STATUS_IGNORE));
  int v = 0;
  MPI_Request sreq;
  CHECK_MPI(MPI_Isend(&v, 1, MPI_INT, MPI_PROC_NULL, 0, MPI_COMM_WORLD, &sreq));
  CHECK(error_class(MPI_Grequest_complete(sreq)) == MPI_ERR_REQUEST);
  CHECK(error_class(MPI_Start(&sreq)) == MPI_ERR_REQUEST);
  CHECK_MPI(MPI_Wait(&sreq, MPI_STATUS_IGNORE));

  /* Without callbacks, the status is empty. */
  CHECK_MPI(MPI_Grequest_start(NULL, NULL, NULL, NULL, &req));
  CHECK_MPI(MPI_Cancel(&req));
  CHECK_MPI(MPI_Grequest_complete(req));
  MPI_Status status;
  CHECK_MPI(MPI_Wait(&req, &status));
  CHECK(status.MPI_SOURCE == MPI_ANY_SOURCE && status.MPI_TAG == MPI_ANY_TAG);
}

int main(int argc, char **argv)
{
  int stub = argc > 1 && strcmp(argv[1], "stub") == 0;
  CHECK_MPI(MPI_Init(&argc, &argv));
  CHECK_MPI(MPI_Comm_set_errhandler(MPI_COMM_WORLD, MPI_ERRORS_RETURN));
  CHECK_MPI(MPI_Comm_set_errhandler(MPI_COMM_SELF, MPI_ERRORS_RETURN));
  test_life_cycle();
  test_errors();
  test_request_free();
  test_any();
  test_nested();
  if (stub)
    test_stub();
  CHECK_MPI(MPI_Finalize());
  printf("test_grequest: all checks passed\n");
  return 0;
}
