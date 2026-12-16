/* Tests the collectives in which every process of a communicator sends and receives, and the
 * neighbourhood collectives, with one process (MPI-5.0 Chapter 6 and Section 9.6).
 *
 * Every collective runs in six forms: blocking, nonblocking and persistent, each with int
 * counts and with large counts (the _c variants). With one process, each collective copies
 * the send buffer to the receive buffer, so the test checks every element of the receive
 * buffer: those that must receive data and those that must stay untouched. A persistent
 * collective runs twice, with new send data before the second MPI_Start. The send datatype
 * of some collectives has gaps, and those that allow it also run with MPI_IN_PLACE, which
 * must leave the receive buffer as it is.
 *
 * The v and w variants use nonzero displacements. Their _c forms pass MPI_BOTTOM and the
 * absolute addresses of the buffers as displacements, in bytes: the v variants move
 * MPI_BYTE, whose extent is 1, and the displacements of the w variants are in bytes. On
 * 64-bit Linux and macOS, these addresses exceed INT_MAX, so a displacement truncated to
 * int would send the data to the wrong place. The neighbourhood collectives run on a periodic Cartesian communicator of one
 * process, which is its own neighbour in both directions: block 0 of the send buffer arrives
 * in block 1 of the receive buffer, and block 1 in block 0 (Section 9.6.2).
 *
 * Every check holds for any MPI run with one process, except those run with the argument
 * "stub": the receive buffer of MPI_Exscan, which the standard leaves undefined on process 0,
 * stays untouched. */
#include <mpi.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "check.h"

enum form { BLOCKING, BLOCKING_C, NONBLOCKING, NONBLOCKING_C, PERSISTENT, PERSISTENT_C, NFORMS };
static const char *const form_names[NFORMS] = {
  "blocking", "blocking large-count", "nonblocking", "nonblocking large-count",
  "persistent", "persistent large-count"};

static int stub;

/* The collective and form being tested, which the test reports when a check fails. */
static const char *context_name;
static enum form context_form;
static int context_in_place;

static void report_context(void)
{
  if (context_name)
    fprintf(stderr, "test_collectives: failed in the %s form of %s%s\n", form_names[context_form],
            context_name, context_in_place ? " with MPI_IN_PLACE" : "");
}

/* A displacement that has lost its upper bits points at unmapped memory, so the test reports
 * the context of a crash too, then lets the signal end the process. */
static void report_crash(int sig)
{
  report_context();
  signal(sig, SIG_DFL);
  raise(sig);
}

static void begin(const char *name, enum form f, int in_place)
{
  context_name = name;
  context_form = f;
  context_in_place = in_place;
}

/* Issue one call to a collective in form f: B is its blocking name and I its nonblocking
 * name; args are the arguments of the int forms and cargs those of the large-count forms,
 * both without the request (and info) arguments. */
#define EXPAND(...) __VA_ARGS__
#define FORM_CALL(f, req, B, I, args, cargs) do { \
    int form_err_ = MPI_ERR_OTHER; \
    switch (f) { \
    case BLOCKING: form_err_ = B(EXPAND args); break; \
    case BLOCKING_C: form_err_ = B##_c(EXPAND cargs); break; \
    case NONBLOCKING: form_err_ = I(EXPAND args, req); break; \
    case NONBLOCKING_C: form_err_ = I##_c(EXPAND cargs, req); break; \
    case PERSISTENT: form_err_ = B##_init(EXPAND args, MPI_INFO_NULL, req); break; \
    case PERSISTENT_C: form_err_ = B##_init_c(EXPAND cargs, MPI_INFO_NULL, req); break; \
    default: break; \
    } \
    CHECK_MPI(form_err_); \
} while (0)

/* A blocking form has completed when it returns. A nonblocking form completes in MPI_Wait,
 * which frees the request. A persistent form moves data at each MPI_Start, and its request
 * stays allocated. */
static int rounds(enum form f) { return f >= PERSISTENT ? 2 : 1; }

static void complete(enum form f, MPI_Request *req)
{
  if (f == BLOCKING || f == BLOCKING_C) return;
  if (f >= PERSISTENT) CHECK_MPI(MPI_Start(req));
  CHECK_MPI(MPI_Wait(req, MPI_STATUS_IGNORE));
  CHECK((*req == MPI_REQUEST_NULL) == (f < PERSISTENT));
}

static void release(enum form f, MPI_Request *req)
{
  if (f >= PERSISTENT) CHECK_MPI(MPI_Request_free(req));
  CHECK(*req == MPI_REQUEST_NULL);
}

/* The buffers are on the heap, whose addresses exceed INT_MAX on 64-bit Linux and macOS. */
#define NBUF 16
#define UNTOUCHED (-1)
static int *sendbuf, *recvbuf;

/* Send element k holds base + k. */
#define S(k) (base + (k))

static void fill(int *buf, int base)
{
  for (int i = 0; i < NBUF; i++) buf[i] = base + i;
}

static void reset(int *buf)
{
  for (int i = 0; i < NBUF; i++) buf[i] = UNTOUCHED;
}

/* The receive buffer must hold want in its first n elements and be untouched after them. An
 * element of want that is UNTOUCHED must be untouched too. */
static void expect(const int *want, int n)
{
  for (int i = 0; i < NBUF; i++) {
    int w = i < n ? want[i] : UNTOUCHED;
    if (recvbuf[i] != w) {
      fprintf(stderr, "test_collectives: recvbuf[%d] is %d, expected %d\n", i, recvbuf[i], w);
      exit(EXIT_FAILURE);
    }
  }
}

/* With MPI_IN_PLACE, the receive buffer must still hold what fill() put there. */
static void expect_filled(int base)
{
  int want[NBUF];
  for (int i = 0; i < NBUF; i++) want[i] = S(i);
  expect(want, NBUF);
}

/* The receive buffer is filled for MPI_IN_PLACE and reset otherwise; the send buffer gets
 * new data in every round. */
static void prepare(int in_place, int base)
{
  fill(sendbuf, base);
  if (in_place) fill(recvbuf, base);
  else reset(recvbuf);
}

/* The address of p, for MPI_BOTTOM. */
static MPI_Aint address(const void *p)
{
  MPI_Aint a = 0;
  CHECK_MPI(MPI_Get_address(p, &a));
  return a;
}

/* The datatype of two ints with a gap of one int between them. */
static MPI_Datatype gap_type(void)
{
  MPI_Datatype t;
  CHECK_MPI(MPI_Type_vector(2, 1, 2, MPI_INT, &t));
  CHECK_MPI(MPI_Type_commit(&t));
  return t;
}

static const MPI_Aint n = sizeof(int);
#define INT_BYTES ((int)sizeof(int))

static void test_allgather(enum form f, MPI_Comm comm, int in_place)
{
  /* The send datatype takes ints 0 and 2 of the send buffer. */
  MPI_Datatype gap = gap_type();
  const void *s = in_place ? MPI_IN_PLACE : sendbuf;
  MPI_Request req = MPI_REQUEST_NULL;
  begin("MPI_Allgather", f, in_place);
  for (int round = 0, base = 100; round < rounds(f); round++, base += 100) {
    prepare(in_place, base);
    if (round == 0)
      FORM_CALL(f, &req, MPI_Allgather, MPI_Iallgather, (s, 1, gap, recvbuf, 2, MPI_INT, comm),
                (s, 1, gap, recvbuf, 2, MPI_INT, comm));
    complete(f, &req);
    if (in_place) expect_filled(base);
    else expect((int[]){S(0), S(2)}, 2);
  }
  release(f, &req);
  CHECK_MPI(MPI_Type_free(&gap));
}

static void test_allgatherv(enum form f, MPI_Comm comm, int in_place)
{
  /* The block of the process is 2 ints at int 3 of the receive buffer. The datatype is
   * MPI_BYTE, so the counts and displacements are in bytes. */
  int counts[1] = {2 * INT_BYTES}, displs[1] = {3 * INT_BYTES};
  MPI_Count ccounts[1] = {2 * INT_BYTES};
  MPI_Aint cdispls[1] = {in_place ? 3 * n : address(recvbuf + 3)};
  const void *s = in_place ? MPI_IN_PLACE : sendbuf;
  void *r = in_place ? (void *)recvbuf : MPI_BOTTOM;
  MPI_Request req = MPI_REQUEST_NULL;
  begin("MPI_Allgatherv", f, in_place);
  for (int round = 0, base = 100; round < rounds(f); round++, base += 100) {
    prepare(in_place, base);
    if (round == 0)
      FORM_CALL(f, &req, MPI_Allgatherv, MPI_Iallgatherv,
                (s, 2 * INT_BYTES, MPI_BYTE, recvbuf, counts, displs, MPI_BYTE, comm),
                (s, 2 * INT_BYTES, MPI_BYTE, r, ccounts, cdispls, MPI_BYTE, comm));
    complete(f, &req);
    if (in_place) expect_filled(base);
    else expect((int[]){UNTOUCHED, UNTOUCHED, UNTOUCHED, S(0), S(1)}, 5);
  }
  release(f, &req);
}

static void test_allreduce(enum form f, MPI_Comm comm, int in_place)
{
  const void *s = in_place ? MPI_IN_PLACE : sendbuf;
  MPI_Request req = MPI_REQUEST_NULL;
  begin("MPI_Allreduce", f, in_place);
  for (int round = 0, base = 100; round < rounds(f); round++, base += 100) {
    prepare(in_place, base);
    if (round == 0)
      FORM_CALL(f, &req, MPI_Allreduce, MPI_Iallreduce, (s, recvbuf, 3, MPI_INT, MPI_SUM, comm),
                (s, recvbuf, 3, MPI_INT, MPI_SUM, comm));
    complete(f, &req);
    if (in_place) expect_filled(base);
    else expect((int[]){S(0), S(1), S(2)}, 3);
  }
  release(f, &req);
}

static void test_alltoall(enum form f, MPI_Comm comm, int in_place)
{
  const void *s = in_place ? MPI_IN_PLACE : sendbuf;
  MPI_Request req = MPI_REQUEST_NULL;
  begin("MPI_Alltoall", f, in_place);
  for (int round = 0, base = 100; round < rounds(f); round++, base += 100) {
    prepare(in_place, base);
    if (round == 0)
      FORM_CALL(f, &req, MPI_Alltoall, MPI_Ialltoall, (s, 2, MPI_INT, recvbuf, 2, MPI_INT, comm),
                (s, 2, MPI_INT, recvbuf, 2, MPI_INT, comm));
    complete(f, &req);
    if (in_place) expect_filled(base);
    else expect((int[]){S(0), S(1)}, 2);
  }
  release(f, &req);
}

static void test_alltoallv(enum form f, MPI_Comm comm, int in_place)
{
  /* Ints 1 and 2 of the send buffer arrive in ints 2 and 3 of the receive buffer. The
   * datatype is MPI_BYTE, so the counts and displacements are in bytes. */
  int counts[1] = {2 * INT_BYTES}, sdispls[1] = {INT_BYTES}, rdispls[1] = {2 * INT_BYTES};
  MPI_Count ccounts[1] = {2 * INT_BYTES};
  MPI_Aint csdispls[1] = {in_place ? n : address(sendbuf + 1)};
  MPI_Aint crdispls[1] = {in_place ? 2 * n : address(recvbuf + 2)};
  const void *s = in_place ? MPI_IN_PLACE : MPI_BOTTOM;
  void *r = in_place ? (void *)recvbuf : MPI_BOTTOM;
  const void *si = in_place ? MPI_IN_PLACE : sendbuf;
  MPI_Request req = MPI_REQUEST_NULL;
  begin("MPI_Alltoallv", f, in_place);
  for (int round = 0, base = 100; round < rounds(f); round++, base += 100) {
    prepare(in_place, base);
    if (round == 0)
      FORM_CALL(f, &req, MPI_Alltoallv, MPI_Ialltoallv,
                (si, counts, sdispls, MPI_BYTE, recvbuf, counts, rdispls, MPI_BYTE, comm),
                (s, ccounts, csdispls, MPI_BYTE, r, ccounts, crdispls, MPI_BYTE, comm));
    complete(f, &req);
    if (in_place) expect_filled(base);
    else expect((int[]){UNTOUCHED, UNTOUCHED, S(1), S(2)}, 4);
  }
  release(f, &req);
}

static void test_alltoallw(enum form f, MPI_Comm comm, int in_place)
{
  /* The send datatype takes ints 1 and 3 of the send buffer, which arrive in ints 2 and 3 of
   * the receive buffer. The displacements are in bytes. */
  MPI_Datatype gap = gap_type();
  MPI_Datatype stypes[1] = {gap}, rtypes[1] = {MPI_INT};
  int scounts[1] = {1}, rcounts[1] = {2}, sdispls[1] = {(int)n}, rdispls[1] = {2 * (int)n};
  MPI_Count cscounts[1] = {1}, crcounts[1] = {2};
  MPI_Aint csdispls[1] = {in_place ? n : address(sendbuf + 1)};
  MPI_Aint crdispls[1] = {in_place ? 2 * n : address(recvbuf + 2)};
  const void *s = in_place ? MPI_IN_PLACE : MPI_BOTTOM;
  void *r = in_place ? (void *)recvbuf : MPI_BOTTOM;
  const void *si = in_place ? MPI_IN_PLACE : sendbuf;
  MPI_Request req = MPI_REQUEST_NULL;
  begin("MPI_Alltoallw", f, in_place);
  for (int round = 0, base = 100; round < rounds(f); round++, base += 100) {
    prepare(in_place, base);
    if (round == 0)
      FORM_CALL(f, &req, MPI_Alltoallw, MPI_Ialltoallw,
                (si, scounts, sdispls, stypes, recvbuf, rcounts, rdispls, rtypes, comm),
                (s, cscounts, csdispls, stypes, r, crcounts, crdispls, rtypes, comm));
    complete(f, &req);
    if (in_place) expect_filled(base);
    else expect((int[]){UNTOUCHED, UNTOUCHED, S(1), S(3)}, 4);
  }
  release(f, &req);
  CHECK_MPI(MPI_Type_free(&gap));
}

static void test_reduce_scatter(enum form f, MPI_Comm comm, int in_place)
{
  int counts[1] = {3};
  MPI_Count ccounts[1] = {3};
  const void *s = in_place ? MPI_IN_PLACE : sendbuf;
  MPI_Request req = MPI_REQUEST_NULL;
  begin("MPI_Reduce_scatter", f, in_place);
  for (int round = 0, base = 100; round < rounds(f); round++, base += 100) {
    prepare(in_place, base);
    if (round == 0)
      FORM_CALL(f, &req, MPI_Reduce_scatter, MPI_Ireduce_scatter,
                (s, recvbuf, counts, MPI_INT, MPI_SUM, comm),
                (s, recvbuf, ccounts, MPI_INT, MPI_SUM, comm));
    complete(f, &req);
    if (in_place) expect_filled(base);
    else expect((int[]){S(0), S(1), S(2)}, 3);
  }
  release(f, &req);
}

static void test_reduce_scatter_block(enum form f, MPI_Comm comm, int in_place)
{
  const void *s = in_place ? MPI_IN_PLACE : sendbuf;
  MPI_Request req = MPI_REQUEST_NULL;
  begin("MPI_Reduce_scatter_block", f, in_place);
  for (int round = 0, base = 100; round < rounds(f); round++, base += 100) {
    prepare(in_place, base);
    if (round == 0)
      FORM_CALL(f, &req, MPI_Reduce_scatter_block, MPI_Ireduce_scatter_block,
                (s, recvbuf, 2, MPI_INT, MPI_MAX, comm), (s, recvbuf, 2, MPI_INT, MPI_MAX, comm));
    complete(f, &req);
    if (in_place) expect_filled(base);
    else expect((int[]){S(0), S(1)}, 2);
  }
  release(f, &req);
}

static void test_scan(enum form f, MPI_Comm comm, int in_place)
{
  const void *s = in_place ? MPI_IN_PLACE : sendbuf;
  MPI_Request req = MPI_REQUEST_NULL;
  begin("MPI_Scan", f, in_place);
  for (int round = 0, base = 100; round < rounds(f); round++, base += 100) {
    prepare(in_place, base);
    if (round == 0)
      FORM_CALL(f, &req, MPI_Scan, MPI_Iscan, (s, recvbuf, 3, MPI_INT, MPI_SUM, comm),
                (s, recvbuf, 3, MPI_INT, MPI_SUM, comm));
    complete(f, &req);
    if (in_place) expect_filled(base);
    else expect((int[]){S(0), S(1), S(2)}, 3);
  }
  release(f, &req);
}

/* The standard leaves the receive buffer of process 0 undefined, so only the stub's answer,
 * an untouched buffer, is checked. */
static void test_exscan(enum form f, MPI_Comm comm, int in_place)
{
  const void *s = in_place ? MPI_IN_PLACE : sendbuf;
  MPI_Request req = MPI_REQUEST_NULL;
  begin("MPI_Exscan", f, in_place);
  for (int round = 0, base = 100; round < rounds(f); round++, base += 100) {
    prepare(in_place, base);
    if (round == 0)
      FORM_CALL(f, &req, MPI_Exscan, MPI_Iexscan, (s, recvbuf, 3, MPI_INT, MPI_SUM, comm),
                (s, recvbuf, 3, MPI_INT, MPI_SUM, comm));
    complete(f, &req);
    if (stub) {
      if (in_place) expect_filled(base);
      else expect(NULL, 0);
    }
  }
  release(f, &req);
}

/* MPI_Barrier has no large-count form. */
static void test_barrier(enum form f, MPI_Comm comm)
{
  MPI_Request req = MPI_REQUEST_NULL;
  begin("MPI_Barrier", f, 0);
  if (f == BLOCKING) CHECK_MPI(MPI_Barrier(comm));
  else if (f == NONBLOCKING) CHECK_MPI(MPI_Ibarrier(comm, &req));
  else if (f == PERSISTENT) CHECK_MPI(MPI_Barrier_init(comm, MPI_INFO_NULL, &req));
  else return;
  for (int round = 0; round < rounds(f); round++) complete(f, &req);
  release(f, &req);
}

static void test_neighbor_allgather(enum form f, MPI_Comm cart)
{
  MPI_Request req = MPI_REQUEST_NULL;
  begin("MPI_Neighbor_allgather", f, 0);
  for (int round = 0, base = 100; round < rounds(f); round++, base += 100) {
    prepare(0, base);
    if (round == 0)
      FORM_CALL(f, &req, MPI_Neighbor_allgather, MPI_Ineighbor_allgather,
                (sendbuf, 2, MPI_INT, recvbuf, 2, MPI_INT, cart),
                (sendbuf, 2, MPI_INT, recvbuf, 2, MPI_INT, cart));
    complete(f, &req);
    expect((int[]){S(0), S(1), S(0), S(1)}, 4);
  }
  release(f, &req);
}

static void test_neighbor_allgatherv(enum form f, MPI_Comm cart)
{
  /* Block 0 is at int 5 of the receive buffer and block 1 at int 0. The datatype is
   * MPI_BYTE, so the counts and displacements are in bytes. */
  int counts[2] = {2 * INT_BYTES, 2 * INT_BYTES}, displs[2] = {5 * INT_BYTES, 0};
  MPI_Count ccounts[2] = {2 * INT_BYTES, 2 * INT_BYTES};
  MPI_Aint cdispls[2] = {address(recvbuf + 5), address(recvbuf)};
  MPI_Request req = MPI_REQUEST_NULL;
  begin("MPI_Neighbor_allgatherv", f, 0);
  for (int round = 0, base = 100; round < rounds(f); round++, base += 100) {
    prepare(0, base);
    if (round == 0)
      FORM_CALL(f, &req, MPI_Neighbor_allgatherv, MPI_Ineighbor_allgatherv,
                (sendbuf, 2 * INT_BYTES, MPI_BYTE, recvbuf, counts, displs, MPI_BYTE, cart),
                (sendbuf, 2 * INT_BYTES, MPI_BYTE, MPI_BOTTOM, ccounts, cdispls, MPI_BYTE, cart));
    complete(f, &req);
    expect((int[]){S(0), S(1), UNTOUCHED, UNTOUCHED, UNTOUCHED, S(0), S(1)}, 7);
  }
  release(f, &req);
}

static void test_neighbor_alltoall(enum form f, MPI_Comm cart)
{
  MPI_Request req = MPI_REQUEST_NULL;
  begin("MPI_Neighbor_alltoall", f, 0);
  for (int round = 0, base = 100; round < rounds(f); round++, base += 100) {
    prepare(0, base);
    if (round == 0)
      FORM_CALL(f, &req, MPI_Neighbor_alltoall, MPI_Ineighbor_alltoall,
                (sendbuf, 2, MPI_INT, recvbuf, 2, MPI_INT, cart),
                (sendbuf, 2, MPI_INT, recvbuf, 2, MPI_INT, cart));
    complete(f, &req);
    expect((int[]){S(2), S(3), S(0), S(1)}, 4);
  }
  release(f, &req);
}

static void test_neighbor_alltoallv(enum form f, MPI_Comm cart)
{
  /* Send block 0 is int 0 and block 1 ints 3 and 4. Receive block 0, 2 ints at int 4, takes
   * send block 1; receive block 1, 1 int at int 0, takes send block 0. The datatype is
   * MPI_BYTE, so the counts and displacements are in bytes. */
  int scounts[2] = {INT_BYTES, 2 * INT_BYTES}, sdispls[2] = {0, 3 * INT_BYTES};
  int rcounts[2] = {2 * INT_BYTES, INT_BYTES}, rdispls[2] = {4 * INT_BYTES, 0};
  MPI_Count cscounts[2] = {INT_BYTES, 2 * INT_BYTES}, crcounts[2] = {2 * INT_BYTES, INT_BYTES};
  MPI_Aint csdispls[2] = {address(sendbuf), address(sendbuf + 3)};
  MPI_Aint crdispls[2] = {address(recvbuf + 4), address(recvbuf)};
  MPI_Request req = MPI_REQUEST_NULL;
  begin("MPI_Neighbor_alltoallv", f, 0);
  for (int round = 0, base = 100; round < rounds(f); round++, base += 100) {
    prepare(0, base);
    if (round == 0)
      FORM_CALL(f, &req, MPI_Neighbor_alltoallv, MPI_Ineighbor_alltoallv,
                (sendbuf, scounts, sdispls, MPI_BYTE, recvbuf, rcounts, rdispls, MPI_BYTE, cart),
                (MPI_BOTTOM, cscounts, csdispls, MPI_BYTE, MPI_BOTTOM, crcounts, crdispls, MPI_BYTE, cart));
    complete(f, &req);
    expect((int[]){S(0), UNTOUCHED, UNTOUCHED, UNTOUCHED, S(3), S(4)}, 6);
  }
  release(f, &req);
}

static void test_neighbor_alltoallw(enum form f, MPI_Comm cart)
{
  /* Send block 0 is ints 0 and 1; send block 1, with the gap datatype, ints 4 and 6. Receive
   * block 0, at int 0, takes send block 1; receive block 1, at int 3, takes send block 0. The
   * displacements are in bytes. */
  MPI_Datatype gap = gap_type();
  MPI_Datatype stypes[2] = {MPI_INT, gap}, rtypes[2] = {MPI_INT, MPI_INT};
  int scounts[2] = {2, 1}, rcounts[2] = {2, 2};
  MPI_Aint sdispls[2] = {0, 4 * n}, rdispls[2] = {0, 3 * n};
  MPI_Count cscounts[2] = {2, 1}, crcounts[2] = {2, 2};
  MPI_Aint csdispls[2] = {address(sendbuf), address(sendbuf + 4)};
  MPI_Aint crdispls[2] = {address(recvbuf), address(recvbuf + 3)};
  MPI_Request req = MPI_REQUEST_NULL;
  begin("MPI_Neighbor_alltoallw", f, 0);
  for (int round = 0, base = 100; round < rounds(f); round++, base += 100) {
    prepare(0, base);
    if (round == 0)
      FORM_CALL(f, &req, MPI_Neighbor_alltoallw, MPI_Ineighbor_alltoallw,
                (sendbuf, scounts, sdispls, stypes, recvbuf, rcounts, rdispls, rtypes, cart),
                (MPI_BOTTOM, cscounts, csdispls, stypes, MPI_BOTTOM, crcounts, crdispls, rtypes, cart));
    complete(f, &req);
    expect((int[]){S(4), S(6), UNTOUCHED, S(0), S(1)}, 5);
  }
  release(f, &req);
  CHECK_MPI(MPI_Type_free(&gap));
}

int main(int argc, char **argv)
{
  stub = argc > 1 && strcmp(argv[1], "stub") == 0;
  CHECK_MPI(MPI_Init(&argc, &argv));
  CHECK_MPI(MPI_Comm_set_errhandler(MPI_COMM_WORLD, MPI_ERRORS_RETURN));
  CHECK_MPI(MPI_Comm_set_errhandler(MPI_COMM_SELF, MPI_ERRORS_RETURN));
  atexit(report_context);
  signal(SIGSEGV, report_crash);
#ifdef SIGBUS
  signal(SIGBUS, report_crash);
#endif
  sendbuf = (int *)malloc(NBUF * sizeof(int));
  recvbuf = (int *)malloc(NBUF * sizeof(int));
  CHECK(sendbuf && recvbuf);

  MPI_Comm comms[2] = {MPI_COMM_WORLD, MPI_COMM_SELF};
  for (int c = 0; c < 2; c++) {
    for (int f = 0; f < NFORMS; f++) {
      for (int in_place = 0; in_place < 2; in_place++) {
        test_allgather((enum form)f, comms[c], in_place);
        test_allgatherv((enum form)f, comms[c], in_place);
        test_allreduce((enum form)f, comms[c], in_place);
        test_alltoall((enum form)f, comms[c], in_place);
        test_alltoallv((enum form)f, comms[c], in_place);
        test_alltoallw((enum form)f, comms[c], in_place);
        test_reduce_scatter((enum form)f, comms[c], in_place);
        test_reduce_scatter_block((enum form)f, comms[c], in_place);
        test_scan((enum form)f, comms[c], in_place);
        test_exscan((enum form)f, comms[c], in_place);
      }
      test_barrier((enum form)f, comms[c]);
    }
  }

  int dims[1] = {1}, periods[1] = {1};
  MPI_Comm cart;
  CHECK_MPI(MPI_Cart_create(MPI_COMM_WORLD, 1, dims, periods, 0, &cart));
  for (int f = 0; f < NFORMS; f++) {
    test_neighbor_allgather((enum form)f, cart);
    test_neighbor_allgatherv((enum form)f, cart);
    test_neighbor_alltoall((enum form)f, cart);
    test_neighbor_alltoallv((enum form)f, cart);
    test_neighbor_alltoallw((enum form)f, cart);
  }
  CHECK_MPI(MPI_Comm_free(&cart));

  context_name = NULL;
  free(sendbuf);
  free(recvbuf);
  CHECK_MPI(MPI_Finalize());
  printf("test_collectives: all checks passed\n");
  return 0;
}
