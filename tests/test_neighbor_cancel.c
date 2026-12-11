/* Tests for request cancellation, for the fields of MPI_Status, and for the degrees
 * and neighbourhood collectives of distributed-graph communicators.
 *
 * One test finds the source ranks of a communication graph with the nonblocking
 * consensus algorithm, NBX. The algorithm ends by cancelling its last receive, so
 * the test checks that the status of that receive reports the cancellation. Another
 * test runs MPI_Neighbor_alltoallv on a communicator whose in-degree exceeds its
 * out-degree. AddressSanitizer checks that the call reads no array past its end.
 *
 * The last tests check the stub's error codes: a neighbourhood collective on a
 * communicator without a topology, or with MPI_IN_PLACE, fails, also when started as a
 * persistent request; and once every communicator id is in use, creating a communicator
 * fails without touching the topology of a live one. */
#include <mpi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "check.h"

/* Fill a status with junk bytes, as in an uninitialised stack variable. */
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

  /* A later message with the same tag goes to the new receive, not to the
   * cancelled one. */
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
  CHECK(flag == 0); /* no message has been sent */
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
  MPI_Cancel(&rreq); /* the receive has matched, so the cancellation fails */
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

/* The stub reuses request slots after the request queue wraps around. A receive that
 * matches when it is posted must still set every status field, even when its slot held
 * a completed request before. */
static void test_recycled_requests_report_status(void)
{
  /* Each iteration takes two slots, so 32768 iterations wrap the 61440-slot
   * queue once. */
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

/* Setting the cancelled flag leaves the element count unchanged. */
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

/* Find the ranks that send to this process with the NBX algorithm. Each process
 * sends a synchronous message to every destination and receives messages until all
 * its sends complete. The process then joins a nonblocking barrier, keeps receiving
 * until the barrier completes, and cancels its last receive. If that cancellation
 * fails, the receive has matched, and its source joins the list. */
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
  /* Repeat the search, so that a stale request from an earlier round makes a
   * check fail. */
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

  /* The adjacent constructor stores the degrees that the caller passes. */
  MPI_Dist_graph_create_adjacent(MPI_COMM_WORLD, 2, zeros, MPI_UNWEIGHTED, 1, zeros,
                                 MPI_UNWEIGHTED, MPI_INFO_NULL, 0, &g);
  MPI_Dist_graph_neighbors_count(g, &in, &out, &weighted);
  CHECK(in == 2);
  CHECK(out == 1);
  int srcs[2] = {-1, -1}, dsts[2] = {-1, -1};
  MPI_Dist_graph_neighbors(g, 2, srcs, MPI_UNWEIGHTED, 2, dsts, MPI_UNWEIGHTED);
  CHECK(srcs[0] == 0 && srcs[1] == 0);
  CHECK(dsts[0] == 0 && dsts[1] == -1);

  /* A duplicate keeps both degrees. */
  MPI_Comm gdup;
  MPI_Comm_dup(g, &gdup);
  MPI_Dist_graph_neighbors_count(gdup, &in, &out, &weighted);
  CHECK(in == 2);
  CHECK(out == 1);
  MPI_Comm_free(&gdup);
  MPI_Comm_free(&g);

  /* On one process, every edge of the general constructor goes from rank 0 to
   * rank 0. Both degrees therefore equal the number of edges, summed over all
   * listed sources. */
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
  /* With in-degree 2 and out-degree 1, the collective exchanges one block. The send
   * arrays hold one element each. They live on the heap, so AddressSanitizer
   * reports any read past their end. */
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

/* Error codes of neighbourhood collectives. MPI requires a topology and forbids
 * MPI_IN_PLACE but does not require an implementation to detect either, so the exact
 * codes are the stub's. A persistent collective reports the error from MPI_Start. */
static void test_neighbor_errors(void)
{
  int send[2] = {1, 2}, recv[2] = {-1, -1};
  const int counts[2] = {1, 1}, displs[2] = {0, 1};

  /* MPI_COMM_WORLD has no topology. */
  CHECK(MPI_Neighbor_alltoall(send, 1, MPI_INT, recv, 1, MPI_INT, MPI_COMM_WORLD)
        == MPI_ERR_TOPOLOGY);
  CHECK(MPI_Neighbor_alltoallv(MPI_IN_PLACE, counts, displs, MPI_INT, recv, counts, displs,
                               MPI_INT, MPI_COMM_WORLD)
        == MPI_ERR_TOPOLOGY);
  MPI_Request req;
  CHECK(MPI_Neighbor_alltoallv_init(send, counts, displs, MPI_INT, recv, counts, displs, MPI_INT,
                                    MPI_COMM_WORLD, MPI_INFO_NULL, &req)
        == MPI_SUCCESS);
  CHECK(MPI_Start(&req) == MPI_ERR_TOPOLOGY);
  CHECK(MPI_Startall(1, &req) == MPI_ERR_TOPOLOGY);
  MPI_Request_free(&req);
  CHECK(recv[0] == -1 && recv[1] == -1);

  /* MPI_IN_PLACE on a communicator with a topology. */
  const int zeros[2] = {0, 0};
  MPI_Comm g;
  MPI_Dist_graph_create_adjacent(MPI_COMM_WORLD, 2, zeros, MPI_UNWEIGHTED, 2, zeros,
                                 MPI_UNWEIGHTED, MPI_INFO_NULL, 0, &g);
  CHECK(MPI_Neighbor_alltoallv(MPI_IN_PLACE, counts, displs, MPI_INT, recv, counts, displs,
                               MPI_INT, g)
        == MPI_ERR_BUFFER);
  MPI_Aint bdispls[2] = {0, (MPI_Aint)sizeof(int)};
  const MPI_Datatype types[2] = {MPI_INT, MPI_INT};
  CHECK(MPI_Neighbor_alltoallw(MPI_IN_PLACE, counts, bdispls, types, recv, counts, bdispls, types,
                               g)
        == MPI_ERR_BUFFER);
  CHECK(recv[0] == -1 && recv[1] == -1);

  /* The same buffer for sending and receiving still moves the data. */
  int both[2] = {5, 6};
  const int swapped[2] = {1, 0};
  CHECK(MPI_Neighbor_alltoallv(both, counts, swapped, MPI_INT, both, counts, displs, MPI_INT, g)
        == MPI_SUCCESS);
  CHECK(both[0] == 6);
  MPI_Comm_free(&g);
}

/* When every communicator id is in use, creating a communicator fails instead of reusing
 * the id, and so the topology, of a live communicator. */
static void test_comm_ids_exhausted(void)
{
  const int index[1] = {1}, edges[1] = {0};
  MPI_Comm graph;
  CHECK(MPI_Graph_create(MPI_COMM_WORLD, 1, index, edges, 0, &graph) == MPI_SUCCESS);

  enum { MAX_DUPS = 70000 };
  MPI_Comm* dups = malloc(MAX_DUPS * sizeof(MPI_Comm));
  CHECK(dups != NULL);
  int ndups = 0, err = MPI_SUCCESS;
  while (ndups < MAX_DUPS && (err = MPI_Comm_dup(MPI_COMM_WORLD, &dups[ndups])) == MPI_SUCCESS)
    ndups++;
  CHECK(err == MPI_ERR_INTERN);

  const int dims[1] = {1}, periods[1] = {1};
  MPI_Comm cart = MPI_COMM_NULL;
  CHECK(MPI_Cart_create(MPI_COMM_WORLD, 1, dims, periods, 0, &cart) == MPI_ERR_INTERN);
  MPI_Comm dup = MPI_COMM_NULL;
  CHECK(MPI_Comm_dup(graph, &dup) == MPI_ERR_INTERN);

  int status = -1, nnodes = -1, nedges = -1;
  CHECK(MPI_Topo_test(graph, &status) == MPI_SUCCESS && status == MPI_GRAPH);
  CHECK(MPI_Graphdims_get(graph, &nnodes, &nedges) == MPI_SUCCESS);
  CHECK(nnodes == 1 && nedges == 1);

  for (int i = 0; i < ndups; i++)
    MPI_Comm_free(&dups[i]);
  free(dups);
  MPI_Comm_free(&graph);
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
  test_neighbor_errors();
  test_comm_ids_exhausted();
  MPI_Finalize();
  printf("All neighbourhood and cancellation tests passed.\n");
  return 0;
}
