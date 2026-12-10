/* Regression tests for request cancellation, status fields and neighbourhood
 * collectives on distributed-graph communicators.
 *
 * DOLFINx discovers communication graphs with an NBX loop that ends by cancelling
 * its last posted receive. If the cancellation is not reported, the receive's
 * MPI_SOURCE is taken as an extra source rank, the neighbourhood communicator is
 * created with indegree != outdegree, and MPI_Neighbor_alltoallv used to read past
 * the end of the send-side count arrays. */
#include <mpi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                            \
  do                                                                           \
  {                                                                            \
    if (!(cond))                                                               \
    {                                                                          \
      fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
      exit(EXIT_FAILURE);                                                      \
    }                                                                          \
  } while (0)

/* Fill a status with junk, as an uninitialised stack variable would be. */
static void poison(MPI_Status* status) { memset(status, 0xA5, sizeof(*status)); }

static void test_cancel_unmatched_recv(void)
{
  int buf = -1;
  MPI_Request req;
  MPI_Irecv(&buf, 1, MPI_INT, MPI_ANY_SOURCE, 7, MPI_COMM_WORLD, &req);
  MPI_Cancel(&req);

  MPI_Status status;
  poison(&status);
  MPI_Wait(&req, &status);
  CHECK(req == MPI_REQUEST_NULL);
  int cancelled = 0;
  MPI_Test_cancelled(&status, &cancelled);
  CHECK(cancelled == 1);

  /* The cancelled receive must not swallow a later message on the same tag. */
  int send = 42, recv = 0;
  MPI_Request sreq, rreq;
  MPI_Isend(&send, 1, MPI_INT, 0, 7, MPI_COMM_WORLD, &sreq);
  MPI_Irecv(&recv, 1, MPI_INT, 0, 7, MPI_COMM_WORLD, &rreq);
  poison(&status);
  MPI_Wait(&rreq, &status);
  MPI_Wait(&sreq, MPI_STATUS_IGNORE);
  CHECK(recv == 42);
  CHECK(buf == -1);
  MPI_Test_cancelled(&status, &cancelled);
  CHECK(cancelled == 0);
  CHECK(status.MPI_SOURCE == 0);
  CHECK(status.MPI_TAG == 7);
  int count = -1;
  MPI_Get_count(&status, MPI_INT, &count);
  CHECK(count == 1);
}

static void test_cancel_via_test(void)
{
  int buf = 0;
  MPI_Request req;
  MPI_Irecv(&buf, 1, MPI_INT, MPI_ANY_SOURCE, 8, MPI_COMM_WORLD, &req);
  int flag = 1;
  MPI_Test(&req, &flag, MPI_STATUS_IGNORE);
  CHECK(flag == 0); /* nothing sent yet */
  MPI_Cancel(&req);
  MPI_Status status;
  poison(&status);
  MPI_Test(&req, &flag, &status);
  CHECK(flag == 1);
  CHECK(req == MPI_REQUEST_NULL);
  int cancelled = 0;
  MPI_Test_cancelled(&status, &cancelled);
  CHECK(cancelled == 1);
}

static void test_cancel_matched_is_noop(void)
{
  int send = 5, recv = 0;
  MPI_Request sreq, rreq;
  MPI_Irecv(&recv, 1, MPI_INT, 0, 9, MPI_COMM_WORLD, &rreq);
  MPI_Isend(&send, 1, MPI_INT, 0, 9, MPI_COMM_WORLD, &sreq);
  MPI_Cancel(&rreq); /* already matched: cancellation must fail */
  MPI_Status status;
  poison(&status);
  MPI_Wait(&rreq, &status);
  MPI_Wait(&sreq, MPI_STATUS_IGNORE);
  int cancelled = 1;
  MPI_Test_cancelled(&status, &cancelled);
  CHECK(cancelled == 0);
  CHECK(recv == 5);
}

static void test_empty_status(void)
{
  MPI_Request req = MPI_REQUEST_NULL;
  MPI_Status status;
  poison(&status);
  MPI_Wait(&req, &status);
  int cancelled = 1, count = -1;
  MPI_Test_cancelled(&status, &cancelled);
  MPI_Get_count(&status, MPI_INT, &count);
  CHECK(cancelled == 0);
  CHECK(count == 0);
  CHECK(status.MPI_SOURCE == MPI_ANY_SOURCE);
  CHECK(status.MPI_TAG == MPI_ANY_TAG);
}

/* Request slots are recycled once the request queue wraps around. A recycled slot
 * must not inherit state (such as having been waited on) from its previous use,
 * otherwise a receive that matches as soon as it is posted completes without its
 * status being filled in. */
static void test_recycled_requests_report_status(void)
{
  /* Two slots per iteration: enough iterations to wrap the 61440-slot queue once. */
  for (int i = 0; i < 32768; ++i)
  {
    int send = i, recv = -1;
    MPI_Request sreq, rreq;
    MPI_Isend(&send, 1, MPI_INT, 0, 3, MPI_COMM_WORLD, &sreq);
    MPI_Irecv(&recv, 1, MPI_INT, MPI_ANY_SOURCE, MPI_ANY_TAG, MPI_COMM_WORLD, &rreq);
    MPI_Status status;
    poison(&status);
    MPI_Wait(&rreq, &status);
    MPI_Wait(&sreq, MPI_STATUS_IGNORE);
    int count = -1;
    MPI_Get_count(&status, MPI_INT, &count);
    CHECK(recv == i);
    CHECK(status.MPI_SOURCE == 0);
    CHECK(status.MPI_TAG == 3);
    CHECK(count == 1);
  }
}

/* The cancelled flag and the element count are independent status fields. */
static void test_status_fields_independent(void)
{
  MPI_Status status;
  poison(&status);
  MPI_Status_set_cancelled(&status, 1);
  MPI_Status_set_elements(&status, MPI_INT, 3);
  int cancelled = 0, count = -1;
  MPI_Test_cancelled(&status, &cancelled);
  MPI_Get_count(&status, MPI_INT, &count);
  CHECK(cancelled == 1);
  CHECK(count == 3);
  MPI_Status_set_cancelled(&status, 0);
  MPI_Test_cancelled(&status, &cancelled);
  MPI_Get_count(&status, MPI_INT, &count);
  CHECK(cancelled == 0);
  CHECK(count == 3);
}

/* Same algorithm as dolfinx::MPI::compute_graph_edges_nbx (nbx_consensus_rounds). */
static int nbx_sources(MPI_Comm comm, int nedges, const int* edges, int tag,
                       int* src, int maxsrc)
{
  int nsrc = 0;
  unsigned char buffer_recv = 0, send_buffer = 0;
  MPI_Request recv_request;
  MPI_Irecv(&buffer_recv, 1, MPI_BYTE, MPI_ANY_SOURCE, tag, comm, &recv_request);
  MPI_Request* send_requests = malloc((nedges > 0 ? nedges : 1) * sizeof(MPI_Request));
  for (int e = 0; e < nedges; ++e)
    MPI_Issend(&send_buffer, 1, MPI_BYTE, edges[e], tag, comm, &send_requests[e]);

  MPI_Request barrier_request;
  int comm_complete = 0, barrier_active = 0;
  while (!comm_complete)
  {
    int flag_recv = 0;
    MPI_Status status;
    poison(&status);
    MPI_Test(&recv_request, &flag_recv, &status);
    while (flag_recv)
    {
      CHECK(nsrc < maxsrc);
      src[nsrc++] = status.MPI_SOURCE;
      MPI_Irecv(&buffer_recv, 1, MPI_BYTE, MPI_ANY_SOURCE, tag, comm, &recv_request);
      poison(&status);
      MPI_Test(&recv_request, &flag_recv, &status);
    }
    if (barrier_active)
    {
      int flag = 0;
      MPI_Test(&barrier_request, &flag, MPI_STATUS_IGNORE);
      if (flag)
        comm_complete = 1;
    }
    else
    {
      int flag = 0;
      MPI_Testall(nedges, send_requests, &flag, MPI_STATUSES_IGNORE);
      if (flag)
      {
        MPI_Ibarrier(comm, &barrier_request);
        barrier_active = 1;
      }
    }
  }

  MPI_Cancel(&recv_request);
  MPI_Status cancel_status;
  poison(&cancel_status);
  MPI_Wait(&recv_request, &cancel_status);
  int cancelled = 0;
  MPI_Test_cancelled(&cancel_status, &cancelled);
  if (!cancelled)
  {
    CHECK(nsrc < maxsrc);
    src[nsrc++] = cancel_status.MPI_SOURCE;
  }
  free(send_requests);
  return nsrc;
}

static void test_nbx_finds_exactly_self(void)
{
  /* Repeat, so stale requests from an earlier round would show up. */
  for (int round = 0; round < 5; ++round)
  {
    const int dest[] = {0};
    int src[4];
    int nsrc = nbx_sources(MPI_COMM_WORLD, 1, dest, 1000 + round % 2, src, 4);
    CHECK(nsrc == 1);
    CHECK(src[0] == 0);

    nsrc = nbx_sources(MPI_COMM_WORLD, 0, NULL, 1000 + round % 2, src, 4);
    CHECK(nsrc == 0);
  }
}

static void test_dist_graph_degrees(void)
{
  const int zeros[] = {0, 0};
  MPI_Comm g;
  int in = -1, out = -1, weighted = -1;

  /* Adjacent constructor: degrees are taken as given. */
  MPI_Dist_graph_create_adjacent(MPI_COMM_WORLD, 2, zeros, MPI_UNWEIGHTED, 1, zeros,
                                 MPI_UNWEIGHTED, MPI_INFO_NULL, 0, &g);
  MPI_Dist_graph_neighbors_count(g, &in, &out, &weighted);
  CHECK(in == 2);
  CHECK(out == 1);
  int srcs[2] = {-1, -1}, dsts[2] = {-1, -1};
  MPI_Dist_graph_neighbors(g, 2, srcs, MPI_UNWEIGHTED, 2, dsts, MPI_UNWEIGHTED);
  CHECK(srcs[0] == 0 && srcs[1] == 0);
  CHECK(dsts[0] == 0 && dsts[1] == -1);

  /* Duplicates keep both degrees. */
  MPI_Comm gdup;
  MPI_Comm_dup(g, &gdup);
  MPI_Dist_graph_neighbors_count(gdup, &in, &out, &weighted);
  CHECK(in == 2);
  CHECK(out == 1);
  MPI_Comm_free(&gdup);
  MPI_Comm_free(&g);

  /* General constructor: on one process every edge is 0 -> 0, so both degrees
   * equal the total number of edges, summed over all listed sources. */
  const int degrees[] = {1, 2};
  MPI_Dist_graph_create(MPI_COMM_WORLD, 2, zeros, degrees, (const int[]){0, 0, 0},
                        MPI_UNWEIGHTED, MPI_INFO_NULL, 0, &g);
  MPI_Dist_graph_neighbors_count(g, &in, &out, &weighted);
  CHECK(in == 3);
  CHECK(out == 3);
  MPI_Comm_free(&g);
}

static void test_neighbor_alltoallv_unequal_degrees(void)
{
  /* indegree 2, outdegree 1: only one block can be exchanged, and the send-side
   * arrays have exactly one element (heap-allocated, so AddressSanitizer catches
   * any read past them). */
  const int zeros[] = {0, 0};
  MPI_Comm g;
  MPI_Dist_graph_create_adjacent(MPI_COMM_WORLD, 2, zeros, MPI_UNWEIGHTED, 1, zeros,
                                 MPI_UNWEIGHTED, MPI_INFO_NULL, 0, &g);
  int* sendcounts = malloc(sizeof(int));
  int* sdispls = malloc(sizeof(int));
  sendcounts[0] = 2;
  sdispls[0] = 0;
  const int recvcounts[] = {2, 3};
  const int rdispls[] = {0, 2};
  const int sendbuf[] = {11, 12};
  int recvbuf[5] = {-1, -1, -1, -1, -1};
  MPI_Neighbor_alltoallv(sendbuf, sendcounts, sdispls, MPI_INT, recvbuf, recvcounts,
                         rdispls, MPI_INT, g);
  CHECK(recvbuf[0] == 11 && recvbuf[1] == 12);
  CHECK(recvbuf[2] == -1 && recvbuf[3] == -1 && recvbuf[4] == -1);
  free(sendcounts);
  free(sdispls);
  MPI_Comm_free(&g);
}

static void test_neighbor_alltoallv_copies_min_of_send_and_recv(void)
{
  const int zeros[] = {0};
  MPI_Comm g;
  MPI_Dist_graph_create_adjacent(MPI_COMM_WORLD, 1, zeros, MPI_UNWEIGHTED, 1, zeros,
                                 MPI_UNWEIGHTED, MPI_INFO_NULL, 0, &g);
  const int sendcounts[] = {3}, sdispls[] = {0};
  const int recvcounts[] = {2}, rdispls[] = {1};
  const int sendbuf[] = {1, 2, 3};
  int recvbuf[4] = {-1, -1, -1, -1};
  MPI_Neighbor_alltoallv(sendbuf, sendcounts, sdispls, MPI_INT, recvbuf, recvcounts,
                         rdispls, MPI_INT, g);
  CHECK(recvbuf[0] == -1 && recvbuf[1] == 1 && recvbuf[2] == 2 && recvbuf[3] == -1);
  MPI_Comm_free(&g);
}

static void test_neighbor_alltoall_and_allgather(void)
{
  const int zeros[] = {0, 0};
  MPI_Comm g;
  MPI_Dist_graph_create_adjacent(MPI_COMM_WORLD, 2, zeros, MPI_UNWEIGHTED, 2, zeros,
                                 MPI_UNWEIGHTED, MPI_INFO_NULL, 0, &g);
  const int sendbuf[] = {1, 2, 3, 4};
  int recvbuf[4] = {0};
  MPI_Neighbor_alltoall(sendbuf, 2, MPI_INT, recvbuf, 2, MPI_INT, g);
  CHECK(recvbuf[0] == 1 && recvbuf[1] == 2 && recvbuf[2] == 3 && recvbuf[3] == 4);

  const int one[] = {7, 8};
  int gathered[4] = {0};
  MPI_Neighbor_allgather(one, 2, MPI_INT, gathered, 2, MPI_INT, g);
  CHECK(gathered[0] == 7 && gathered[1] == 8 && gathered[2] == 7 && gathered[3] == 8);
  MPI_Comm_free(&g);
}

int main(int argc, char** argv)
{
  MPI_Init(&argc, &argv);
  test_cancel_unmatched_recv();
  test_cancel_via_test();
  test_cancel_matched_is_noop();
  test_empty_status();
  test_recycled_requests_report_status();
  test_status_fields_independent();
  test_nbx_finds_exactly_self();
  test_dist_graph_degrees();
  test_neighbor_alltoallv_unequal_degrees();
  test_neighbor_alltoallv_copies_min_of_send_and_recv();
  test_neighbor_alltoall_and_allgather();
  MPI_Finalize();
  printf("All neighbourhood and cancellation tests passed.\n");
  return 0;
}
