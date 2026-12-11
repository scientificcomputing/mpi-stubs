/* Tests Cartesian, graph and distributed-graph topologies on one process, and the
 * neighbourhood collectives on them.
 *
 * The topology queries must return what the communicator was created with, and the
 * neighbourhood collectives must move one block per neighbour. In a periodic Cartesian
 * dimension of length 1, the process is its own neighbour in both directions, and the
 * MPI standard (MPI-5.0, section 9.6.2) sends block 2d to the negative neighbour, which
 * receives it in block 2d+1. A non-periodic dimension has MPI_PROC_NULL neighbours, so
 * their receive blocks stay untouched. One test passes MPI_BOTTOM with absolute
 * addresses, which an optimizing compiler broke when the stub added them to a null
 * pointer.
 *
 * The persistent forms (MPI_Neighbor_*_init) must move the same data each time
 * MPI_Start runs, reading the buffers as they are at that moment.
 *
 * Because the test sets MPI_ERRORS_RETURN on MPI_COMM_WORLD and needs only one
 * process, it runs against any MPI. */
#include <limits.h>
#include <mpi.h>
#include <stdio.h>

#include "check.h"

static void test_dims_create(void)
{
  int d2[2] = {0, 0};
  CHECK(MPI_Dims_create(12, 2, d2) == MPI_SUCCESS);
  CHECK(d2[0] == 4 && d2[1] == 3);
  int d3[3] = {0, 0, 0};
  CHECK(MPI_Dims_create(16, 3, d3) == MPI_SUCCESS);
  CHECK(d3[0] == 4 && d3[1] == 2 && d3[2] == 2);
  int fixed[2] = {0, 3};
  CHECK(MPI_Dims_create(12, 2, fixed) == MPI_SUCCESS);
  CHECK(fixed[0] == 4 && fixed[1] == 3);
  int ones[3] = {0, 0, 0};
  CHECK(MPI_Dims_create(1, 3, ones) == MPI_SUCCESS);
  CHECK(ones[0] == 1 && ones[1] == 1 && ones[2] == 1);
  int bad[2] = {4, 0}; /* 6 nodes cannot have a dimension of length 4 */
  CHECK(MPI_Dims_create(6, 2, bad) != MPI_SUCCESS);

  /* The most balanced split, which giving each prime factor to the smallest dimension
   * misses: that rule gives 18 x 10 for 180 nodes. */
  int d180[2] = {0, 0};
  CHECK(MPI_Dims_create(180, 2, d180) == MPI_SUCCESS);
  CHECK(d180[0] == 15 && d180[1] == 12);
  int d72[3] = {0, 0, 0};
  CHECK(MPI_Dims_create(72, 3, d72) == MPI_SUCCESS);
  CHECK(d72[0] == 6 && d72[1] == 4 && d72[2] == 3);
  int prime[2] = {0, 0};
  CHECK(MPI_Dims_create(7919, 2, prime) == MPI_SUCCESS);
  CHECK(prime[0] == 7919 && prime[1] == 1);

  /* Fixed dimensions whose product overflows a 64-bit integer. */
  int huge[4] = {INT_MAX, INT_MAX, INT_MAX, 0};
  CHECK(MPI_Dims_create(6, 4, huge) != MPI_SUCCESS);
}

/* A delete callback runs while the communicator is still valid, topology included. */
static int seen_topology = -1, seen_ndims = -1;
static int record_topology(MPI_Comm comm, int keyval, void* value, void* extra)
{
  (void)keyval;
  (void)value;
  (void)extra;
  MPI_Topo_test(comm, &seen_topology);
  MPI_Cartdim_get(comm, &seen_ndims);
  return MPI_SUCCESS;
}

static void test_delete_callback_sees_topology(void)
{
  const int dims[3] = {1, 1, 1}, periods[3] = {0, 0, 0};
  MPI_Comm cart;
  CHECK(MPI_Cart_create(MPI_COMM_WORLD, 3, dims, periods, 0, &cart) == MPI_SUCCESS);
  int keyval = MPI_KEYVAL_INVALID;
  CHECK(MPI_Comm_create_keyval(MPI_COMM_NULL_COPY_FN, record_topology, &keyval, NULL)
        == MPI_SUCCESS);
  static int value = 1;
  CHECK(MPI_Comm_set_attr(cart, keyval, &value) == MPI_SUCCESS);
  CHECK(MPI_Comm_free(&cart) == MPI_SUCCESS);
  CHECK(cart == MPI_COMM_NULL);
  CHECK(seen_topology == MPI_CART && seen_ndims == 3);
  MPI_Comm_free_keyval(&keyval);
}

/* A 2-D grid: dimension 0 is periodic, dimension 1 is not. */
static void check_cart_2d(MPI_Comm cart)
{
  int status = MPI_UNDEFINED, ndims = -1;
  CHECK(MPI_Topo_test(cart, &status) == MPI_SUCCESS && status == MPI_CART);
  CHECK(MPI_Cartdim_get(cart, &ndims) == MPI_SUCCESS && ndims == 2);
  int dims[2] = {-1, -1}, periods[2] = {-1, -1}, coords[2] = {-1, -1};
  CHECK(MPI_Cart_get(cart, 2, dims, periods, coords) == MPI_SUCCESS);
  CHECK(dims[0] == 1 && dims[1] == 1);
  CHECK(periods[0] != 0 && periods[1] == 0);
  CHECK(coords[0] == 0 && coords[1] == 0);

  int rank = -1;
  CHECK(MPI_Cart_rank(cart, coords, &rank) == MPI_SUCCESS && rank == 0);
  coords[0] = coords[1] = -1;
  CHECK(MPI_Cart_coords(cart, 0, 2, coords) == MPI_SUCCESS);
  CHECK(coords[0] == 0 && coords[1] == 0);

  int src = -1, dst = -1;
  CHECK(MPI_Cart_shift(cart, 0, 1, &src, &dst) == MPI_SUCCESS);
  CHECK(src == 0 && dst == 0);
  CHECK(MPI_Cart_shift(cart, 1, 1, &src, &dst) == MPI_SUCCESS);
  CHECK(src == MPI_PROC_NULL && dst == MPI_PROC_NULL);
  CHECK(MPI_Cart_shift(cart, 1, 0, &src, &dst) == MPI_SUCCESS);
  CHECK(src == 0 && dst == 0);

  /* Blocks: dimension 0 negative, positive; dimension 1 negative, positive. */
  int send[4] = {10, 11, 12, 13}, recv[4] = {-1, -1, -1, -1};
  CHECK(MPI_Neighbor_alltoall(send, 1, MPI_INT, recv, 1, MPI_INT, cart) == MPI_SUCCESS);
  CHECK(recv[0] == 11 && recv[1] == 10);
  CHECK(recv[2] == -1 && recv[3] == -1);

  int one = 5, gathered[4] = {-1, -1, -1, -1};
  CHECK(MPI_Neighbor_allgather(&one, 1, MPI_INT, gathered, 1, MPI_INT, cart) == MPI_SUCCESS);
  CHECK(gathered[0] == 5 && gathered[1] == 5);
  CHECK(gathered[2] == -1 && gathered[3] == -1);
}

static void test_cart(void)
{
  const int dims[2] = {1, 1}, periods[2] = {1, 0};
  MPI_Comm cart;
  CHECK(MPI_Cart_create(MPI_COMM_WORLD, 2, dims, periods, 0, &cart) == MPI_SUCCESS);
  CHECK(cart != MPI_COMM_NULL);
  check_cart_2d(cart);

  /* A duplicate keeps the topology. */
  MPI_Comm dup;
  CHECK(MPI_Comm_dup(cart, &dup) == MPI_SUCCESS);
  check_cart_2d(dup);
  MPI_Comm_free(&dup);

  /* Keep dimension 1 only. */
  const int remain[2] = {0, 1};
  MPI_Comm sub;
  CHECK(MPI_Cart_sub(cart, remain, &sub) == MPI_SUCCESS);
  int ndims = -1, sdims[1] = {-1}, speriods[1] = {-1}, scoords[1] = {-1};
  CHECK(MPI_Cartdim_get(sub, &ndims) == MPI_SUCCESS && ndims == 1);
  CHECK(MPI_Cart_get(sub, 1, sdims, speriods, scoords) == MPI_SUCCESS);
  CHECK(sdims[0] == 1 && speriods[0] == 0 && scoords[0] == 0);
  MPI_Comm_free(&sub);
  MPI_Comm_free(&cart);

  /* A zero-dimensional grid has one process and no neighbours. */
  MPI_Comm zero;
  CHECK(MPI_Cart_create(MPI_COMM_WORLD, 0, NULL, NULL, 0, &zero) == MPI_SUCCESS);
  CHECK(zero != MPI_COMM_NULL);
  CHECK(MPI_Cartdim_get(zero, &ndims) == MPI_SUCCESS && ndims == 0);
  MPI_Comm_free(&zero);

  /* A grid with more processes than the communicator is an error. */
  const int two[1] = {2}, periodic[1] = {1};
  MPI_Comm big = MPI_COMM_NULL;
  CHECK(MPI_Cart_create(MPI_COMM_WORLD, 1, two, periodic, 0, &big) != MPI_SUCCESS);

  int newrank = -1;
  CHECK(MPI_Cart_map(MPI_COMM_WORLD, 2, dims, periods, &newrank) == MPI_SUCCESS);
  CHECK(newrank == 0);

  /* A communicator without a topology. */
  int status = -1;
  CHECK(MPI_Topo_test(MPI_COMM_WORLD, &status) == MPI_SUCCESS && status == MPI_UNDEFINED);
}

static void test_graph(void)
{
  /* One node with two edges to itself. */
  const int index[1] = {2}, edges[2] = {0, 0};
  MPI_Comm graph;
  CHECK(MPI_Graph_create(MPI_COMM_WORLD, 1, index, edges, 0, &graph) == MPI_SUCCESS);
  int status = -1, nnodes = -1, nedges = -1, nneighbors = -1;
  CHECK(MPI_Topo_test(graph, &status) == MPI_SUCCESS && status == MPI_GRAPH);
  CHECK(MPI_Graphdims_get(graph, &nnodes, &nedges) == MPI_SUCCESS);
  CHECK(nnodes == 1 && nedges == 2);
  int gindex[1] = {-1}, gedges[2] = {-1, -1};
  CHECK(MPI_Graph_get(graph, 1, 2, gindex, gedges) == MPI_SUCCESS);
  CHECK(gindex[0] == 2 && gedges[0] == 0 && gedges[1] == 0);
  CHECK(MPI_Graph_neighbors_count(graph, 0, &nneighbors) == MPI_SUCCESS && nneighbors == 2);
  int neighbors[2] = {-1, -1};
  CHECK(MPI_Graph_neighbors(graph, 0, 2, neighbors) == MPI_SUCCESS);
  CHECK(neighbors[0] == 0 && neighbors[1] == 0);

  /* Messages between the same pair of processes arrive in the order they were sent. */
  int send[2] = {1, 2}, recv[2] = {-1, -1};
  CHECK(MPI_Neighbor_alltoall(send, 1, MPI_INT, recv, 1, MPI_INT, graph) == MPI_SUCCESS);
  CHECK(recv[0] == 1 && recv[1] == 2);
  MPI_Comm_free(&graph);

  int newrank = -1;
  CHECK(MPI_Graph_map(MPI_COMM_WORLD, 1, index, edges, &newrank) == MPI_SUCCESS);
  CHECK(newrank == 0);
}

static void test_dist_graph(void)
{
  const int zeros[2] = {0, 0}, sw[2] = {3, 4}, dw[2] = {5, 6};
  MPI_Comm g;
  CHECK(MPI_Dist_graph_create_adjacent(MPI_COMM_WORLD, 2, zeros, sw, 2, zeros, dw, MPI_INFO_NULL,
                                       0, &g) == MPI_SUCCESS);
  int status = -1, in = -1, out = -1, weighted = -1;
  CHECK(MPI_Topo_test(g, &status) == MPI_SUCCESS && status == MPI_DIST_GRAPH);
  CHECK(MPI_Dist_graph_neighbors_count(g, &in, &out, &weighted) == MPI_SUCCESS);
  CHECK(in == 2 && out == 2 && weighted);
  int srcs[2] = {-1, -1}, srcw[2] = {-1, -1}, dsts[2] = {-1, -1}, dstw[2] = {-1, -1};
  CHECK(MPI_Dist_graph_neighbors(g, 2, srcs, srcw, 2, dsts, dstw) == MPI_SUCCESS);
  CHECK(srcs[0] == 0 && srcs[1] == 0 && srcw[0] == 3 && srcw[1] == 4);
  CHECK(dsts[0] == 0 && dsts[1] == 0 && dstw[0] == 5 && dstw[1] == 6);

  /* Send block 0 starts at element 1 and block 1 at element 0. */
  int send[2] = {20, 21}, recv[2] = {-1, -1};
  const int counts[2] = {1, 1}, sdispls[2] = {1, 0}, rdispls[2] = {0, 1};
  CHECK(MPI_Neighbor_alltoallv(send, counts, sdispls, MPI_INT, recv, counts, rdispls, MPI_INT, g)
        == MPI_SUCCESS);
  CHECK(recv[0] == 21 && recv[1] == 20);

  /* MPI_BOTTOM with absolute addresses. */
  recv[0] = recv[1] = -1;
  MPI_Aint saddr[2], raddr[2];
  MPI_Get_address(&send[0], &saddr[0]);
  MPI_Get_address(&send[1], &saddr[1]);
  MPI_Get_address(&recv[0], &raddr[0]);
  MPI_Get_address(&recv[1], &raddr[1]);
  const MPI_Datatype types[2] = {MPI_INT, MPI_INT};
  CHECK(MPI_Neighbor_alltoallw(MPI_BOTTOM, counts, saddr, types, MPI_BOTTOM, counts, raddr, types,
                               g) == MPI_SUCCESS);
  CHECK(recv[0] == 20 && recv[1] == 21);
  MPI_Comm_free(&g);

  /* The general constructor: one source, rank 0, with two edges and their weights. */
  const int source[1] = {0}, degree[1] = {2}, weights[2] = {7, 8};
  CHECK(MPI_Dist_graph_create(MPI_COMM_WORLD, 1, source, degree, zeros, weights, MPI_INFO_NULL, 0,
                              &g) == MPI_SUCCESS);
  CHECK(MPI_Dist_graph_neighbors_count(g, &in, &out, &weighted) == MPI_SUCCESS);
  CHECK(in == 2 && out == 2 && weighted);
  srcw[0] = srcw[1] = dstw[0] = dstw[1] = -1;
  CHECK(MPI_Dist_graph_neighbors(g, 2, srcs, srcw, 2, dsts, dstw) == MPI_SUCCESS);
  CHECK(srcs[0] == 0 && srcs[1] == 0 && dsts[0] == 0 && dsts[1] == 0);
  /* Both edges join rank 0 to itself, so each has the same weight as in-edge and as
   * out-edge, but MPI does not fix the order of the in-edges. */
  CHECK(srcw[0] + srcw[1] == 15 && dstw[0] + dstw[1] == 15);
  MPI_Comm_free(&g);

  CHECK(MPI_Dist_graph_create_adjacent(MPI_COMM_WORLD, 1, zeros, MPI_UNWEIGHTED, 1, zeros,
                                       MPI_UNWEIGHTED, MPI_INFO_NULL, 0, &g) == MPI_SUCCESS);
  CHECK(MPI_Dist_graph_neighbors_count(g, &in, &out, &weighted) == MPI_SUCCESS);
  CHECK(in == 1 && out == 1 && !weighted);
  MPI_Comm_free(&g);
}

/* Start a persistent request and wait for it. */
static void start_and_wait(MPI_Request* req)
{
  CHECK(MPI_Start(req) == MPI_SUCCESS);
  CHECK(MPI_Wait(req, MPI_STATUS_IGNORE) == MPI_SUCCESS);
  CHECK(*req != MPI_REQUEST_NULL); /* a persistent request stays allocated */
}

static void test_persistent_cart(void)
{
  const int dims[2] = {1, 1}, periods[2] = {1, 0};
  MPI_Comm cart;
  CHECK(MPI_Cart_create(MPI_COMM_WORLD, 2, dims, periods, 0, &cart) == MPI_SUCCESS);
  MPI_Info info = MPI_INFO_NULL;

  int send[4] = {10, 11, 12, 13}, recv[4] = {-1, -1, -1, -1};
  MPI_Request req;
  CHECK(MPI_Neighbor_alltoall_init(send, 1, MPI_INT, recv, 1, MPI_INT, cart, info, &req)
        == MPI_SUCCESS);
  CHECK(recv[0] == -1); /* the init call moves no data */
  start_and_wait(&req);
  CHECK(recv[0] == 11 && recv[1] == 10 && recv[2] == -1 && recv[3] == -1);
  /* A second start sends the current contents of the send buffer. */
  send[0] = 20;
  send[1] = 21;
  start_and_wait(&req);
  CHECK(recv[0] == 21 && recv[1] == 20 && recv[2] == -1 && recv[3] == -1);
  CHECK(MPI_Request_free(&req) == MPI_SUCCESS);
  CHECK(req == MPI_REQUEST_NULL);

  int one = 5, gathered[4] = {-1, -1, -1, -1};
  CHECK(MPI_Neighbor_allgather_init(&one, 1, MPI_INT, gathered, 1, MPI_INT, cart, info, &req)
        == MPI_SUCCESS);
  start_and_wait(&req);
  CHECK(gathered[0] == 5 && gathered[1] == 5 && gathered[2] == -1 && gathered[3] == -1);
  MPI_Request_free(&req);

  int gv[4] = {-1, -1, -1, -1};
  const int gcounts[4] = {1, 1, 1, 1}, gdispls[4] = {3, 2, 1, 0};
  CHECK(MPI_Neighbor_allgatherv_init(&one, 1, MPI_INT, gv, gcounts, gdispls, MPI_INT, cart, info,
                                     &req)
        == MPI_SUCCESS);
  start_and_wait(&req);
  /* Blocks 0 and 1 (the periodic dimension) land at elements 3 and 2. */
  CHECK(gv[3] == 5 && gv[2] == 5 && gv[1] == -1 && gv[0] == -1);
  MPI_Request_free(&req);
  MPI_Comm_free(&cart);
}

static void test_persistent_dist_graph(void)
{
  const int zeros[2] = {0, 0};
  MPI_Comm g;
  CHECK(MPI_Dist_graph_create_adjacent(MPI_COMM_WORLD, 2, zeros, MPI_UNWEIGHTED, 2, zeros,
                                       MPI_UNWEIGHTED, MPI_INFO_NULL, 0, &g) == MPI_SUCCESS);
  MPI_Info info = MPI_INFO_NULL;

  int send[2] = {20, 21}, recv[2] = {-1, -1};
  const int counts[2] = {1, 1}, sdispls[2] = {1, 0}, rdispls[2] = {0, 1};
  MPI_Request reqs[2];
  CHECK(MPI_Neighbor_alltoallv_init(send, counts, sdispls, MPI_INT, recv, counts, rdispls, MPI_INT,
                                    g, info, &reqs[0])
        == MPI_SUCCESS);

  int wrecv[2] = {-1, -1};
  MPI_Aint saddr[2], raddr[2];
  MPI_Get_address(&send[0], &saddr[0]);
  MPI_Get_address(&send[1], &saddr[1]);
  MPI_Get_address(&wrecv[0], &raddr[0]);
  MPI_Get_address(&wrecv[1], &raddr[1]);
  const MPI_Datatype types[2] = {MPI_INT, MPI_INT};
  CHECK(MPI_Neighbor_alltoallw_init(MPI_BOTTOM, counts, saddr, types, MPI_BOTTOM, counts, raddr,
                                    types, g, info, &reqs[1])
        == MPI_SUCCESS);

  CHECK(MPI_Startall(2, reqs) == MPI_SUCCESS);
  CHECK(MPI_Waitall(2, reqs, MPI_STATUSES_IGNORE) == MPI_SUCCESS);
  CHECK(recv[0] == 21 && recv[1] == 20);
  CHECK(wrecv[0] == 20 && wrecv[1] == 21);
  MPI_Request_free(&reqs[0]);
  MPI_Request_free(&reqs[1]);

  /* The large-count form. */
  const MPI_Count ccounts[2] = {1, 1};
  const MPI_Aint csdispls[2] = {1, 0}, crdispls[2] = {0, 1};
  recv[0] = recv[1] = -1;
  MPI_Request req;
  CHECK(MPI_Neighbor_alltoallv_init_c(send, ccounts, csdispls, MPI_INT, recv, ccounts, crdispls,
                                      MPI_INT, g, info, &req)
        == MPI_SUCCESS);
  start_and_wait(&req);
  CHECK(recv[0] == 21 && recv[1] == 20);
  MPI_Request_free(&req);
  MPI_Comm_free(&g);
}

int main(int argc, char** argv)
{
  MPI_Init(&argc, &argv);
  int size = 0;
  MPI_Comm_size(MPI_COMM_WORLD, &size);
  CHECK(size == 1);
  MPI_Comm_set_errhandler(MPI_COMM_WORLD, MPI_ERRORS_RETURN);

  test_dims_create();
  test_delete_callback_sees_topology();
  test_cart();
  test_graph();
  test_dist_graph();
  test_persistent_cart();
  test_persistent_dist_graph();

  MPI_Finalize();
  printf("topology tests passed\n");
  return 0;
}
