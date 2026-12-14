/* Tests one-sided communication (MPI-5.0 Chapter 12) and local reductions (Section 6.9.7)
 * with one process: the attributes of windows of every flavor, put and get through
 * datatypes with gaps, every predefined accumulate operation, get-accumulate, fetch-and-op,
 * compare-and-swap, the request-based operations, dynamic windows, MPI_Win_shared_query,
 * and MPI_Reduce_local with predefined and user operations.
 *
 * Every check holds for any MPI run with one process, except those run with the argument
 * "stub", which check the stub's answers to erroneous calls. */
#include <mpi.h>
#include <complex.h>
#include <stddef.h>
#include <string.h>

#include "check.h"

static int error_class(int err)
{
  int cls = MPI_SUCCESS;
  MPI_Error_class(err, &cls);
  return cls;
}

static void *win_attr(MPI_Win win, int keyval)
{
  void *value = NULL;
  int flag = 0;
  CHECK_MPI(MPI_Win_get_attr(win, keyval, &value, &flag));
  CHECK(flag);
  return value;
}

/* The predefined attributes of a window (Section 12.2.6). */
static void check_attrs(MPI_Win win, void *base, MPI_Aint size, int disp_unit, int flavor)
{
  CHECK(win_attr(win, MPI_WIN_BASE) == base);
  CHECK(*(MPI_Aint *)win_attr(win, MPI_WIN_SIZE) == size);
  CHECK(*(int *)win_attr(win, MPI_WIN_DISP_UNIT) == disp_unit);
  CHECK(*(int *)win_attr(win, MPI_WIN_CREATE_FLAVOR) == flavor);
  int model = *(int *)win_attr(win, MPI_WIN_MODEL);
  CHECK(model == MPI_WIN_UNIFIED || model == MPI_WIN_SEPARATE);
  MPI_Group group;
  int gsize = 0;
  CHECK_MPI(MPI_Win_get_group(win, &group));
  CHECK_MPI(MPI_Group_size(group, &gsize));
  CHECK(gsize == 1);
  CHECK_MPI(MPI_Group_free(&group));
}

static void test_flavors(void)
{
  int mem[8];
  MPI_Win win;
  CHECK_MPI(MPI_Win_create(mem, sizeof(mem), sizeof(int), MPI_INFO_NULL, MPI_COMM_WORLD, &win));
  check_attrs(win, mem, sizeof(mem), sizeof(int), MPI_WIN_FLAVOR_CREATE);
  CHECK_MPI(MPI_Win_free(&win));
  CHECK(win == MPI_WIN_NULL);

  double *base = NULL;
  CHECK_MPI(MPI_Win_allocate(4 * sizeof(double), sizeof(double), MPI_INFO_NULL, MPI_COMM_WORLD, &base, &win));
  CHECK(base != NULL);
  base[3] = 1.5; /* the memory is usable */
  check_attrs(win, base, 4 * sizeof(double), sizeof(double), MPI_WIN_FLAVOR_ALLOCATE);
  CHECK_MPI(MPI_Win_free(&win));

  CHECK_MPI(MPI_Win_allocate_shared(16, 1, MPI_INFO_NULL, MPI_COMM_WORLD, &base, &win));
  check_attrs(win, base, 16, 1, MPI_WIN_FLAVOR_SHARED);
  MPI_Aint qsize = -1;
  int qunit = -1;
  void *qbase = NULL;
  CHECK_MPI(MPI_Win_shared_query(win, 0, &qsize, &qunit, &qbase));
  CHECK(qsize == 16 && qunit == 1 && qbase == base);
  CHECK_MPI(MPI_Win_shared_query(win, MPI_PROC_NULL, &qsize, &qunit, &qbase));
  CHECK(qsize == 16 && qbase == base);
  CHECK_MPI(MPI_Win_free(&win));

  /* The large-count variants create the same flavors. */
  CHECK_MPI(MPI_Win_allocate_shared_c(8, 2, MPI_INFO_NULL, MPI_COMM_WORLD, &base, &win));
  check_attrs(win, base, 8, 2, MPI_WIN_FLAVOR_SHARED);
  MPI_Aint csize = -1;
  CHECK_MPI(MPI_Win_shared_query_c(win, 0, &csize, &qsize, &qbase));
  CHECK(csize == 8 && qsize == 2 && qbase == base);
  CHECK_MPI(MPI_Win_free(&win));

  CHECK_MPI(MPI_Win_create_dynamic(MPI_INFO_NULL, MPI_COMM_WORLD, &win));
  check_attrs(win, NULL, 0, 1, MPI_WIN_FLAVOR_DYNAMIC);
  CHECK_MPI(MPI_Win_free(&win));
}

/* Put and get through a window with a displacement unit, and through datatypes with
 * gaps on either side. */
static void test_put_get(void)
{
  int mem[8] = {0};
  MPI_Win win;
  CHECK_MPI(MPI_Win_create(mem, sizeof(mem), sizeof(int), MPI_INFO_NULL, MPI_COMM_WORLD, &win));
  CHECK_MPI(MPI_Win_fence(0, win));
  int src[3] = {1, 2, 3};
  CHECK_MPI(MPI_Put(src, 3, MPI_INT, 0, 2, 3, MPI_INT, win));
  CHECK_MPI(MPI_Win_fence(0, win));
  CHECK(mem[1] == 0 && mem[2] == 1 && mem[3] == 2 && mem[4] == 3 && mem[5] == 0);

  /* Every other int of the window, starting at displacement 1. */
  MPI_Datatype strided;
  CHECK_MPI(MPI_Type_vector(3, 1, 2, MPI_INT, &strided));
  CHECK_MPI(MPI_Type_commit(&strided));
  memset(mem, 0, sizeof(mem));
  CHECK_MPI(MPI_Win_fence(0, win));
  CHECK_MPI(MPI_Put(src, 3, MPI_INT, 0, 1, 1, strided, win));
  CHECK_MPI(MPI_Win_fence(0, win));
  CHECK(mem[0] == 0 && mem[1] == 1 && mem[2] == 0 && mem[3] == 2 && mem[4] == 0 && mem[5] == 3);

  int dst[6] = {-1, -1, -1, -1, -1, -1};
  CHECK_MPI(MPI_Win_fence(0, win));
  CHECK_MPI(MPI_Get(dst, 1, strided, 0, 1, 1, strided, win));
  CHECK_MPI(MPI_Win_fence(0, win));
  CHECK(dst[0] == 1 && dst[1] == -1 && dst[2] == 2 && dst[3] == -1 && dst[4] == 3);

  /* MPI_PROC_NULL does nothing. */
  CHECK_MPI(MPI_Win_fence(0, win));
  CHECK_MPI(MPI_Put(src, 3, MPI_INT, MPI_PROC_NULL, 0, 3, MPI_INT, win));
  CHECK_MPI(MPI_Win_fence(0, win));
  CHECK(mem[0] == 0);
  CHECK_MPI(MPI_Type_free(&strided));
  CHECK_MPI(MPI_Win_free(&win));
}

/* Accumulate one int with op onto target, and return the new target value. */
static int accumulate_int(MPI_Win win, int *mem, int target, int origin, MPI_Op op)
{
  mem[0] = target;
  CHECK_MPI(MPI_Win_fence(0, win));
  CHECK_MPI(MPI_Accumulate(&origin, 1, MPI_INT, 0, 0, 1, MPI_INT, op, win));
  CHECK_MPI(MPI_Win_fence(0, win));
  return mem[0];
}

static void test_accumulate(void)
{
  int mem[8] = {0};
  MPI_Win win;
  CHECK_MPI(MPI_Win_create(mem, sizeof(mem), sizeof(int), MPI_INFO_NULL, MPI_COMM_WORLD, &win));
  CHECK(accumulate_int(win, mem, 5, 3, MPI_SUM) == 8);
  CHECK(accumulate_int(win, mem, 5, 3, MPI_PROD) == 15);
  CHECK(accumulate_int(win, mem, 5, 3, MPI_MAX) == 5);
  CHECK(accumulate_int(win, mem, 5, 3, MPI_MIN) == 3);
  CHECK(accumulate_int(win, mem, -5, 3, MPI_MAX) == 3);
  CHECK(accumulate_int(win, mem, 6, 3, MPI_BAND) == 2);
  CHECK(accumulate_int(win, mem, 6, 3, MPI_BOR) == 7);
  CHECK(accumulate_int(win, mem, 6, 3, MPI_BXOR) == 5);
  CHECK(accumulate_int(win, mem, 6, 0, MPI_LAND) == 0);
  CHECK(accumulate_int(win, mem, 6, 3, MPI_LAND) == 1);
  CHECK(accumulate_int(win, mem, 0, 3, MPI_LOR) == 1);
  CHECK(accumulate_int(win, mem, 6, 3, MPI_LXOR) == 0);
  CHECK(accumulate_int(win, mem, 6, 3, MPI_REPLACE) == 3);
  CHECK(accumulate_int(win, mem, 6, 3, MPI_NO_OP) == 6);

  /* A datatype with gaps at the target: the gaps keep their values. */
  MPI_Datatype strided;
  CHECK_MPI(MPI_Type_vector(3, 1, 2, MPI_INT, &strided));
  CHECK_MPI(MPI_Type_commit(&strided));
  for (int i = 0; i < 8; i++) mem[i] = 10 * i;
  int add[3] = {1, 2, 3};
  CHECK_MPI(MPI_Win_fence(0, win));
  CHECK_MPI(MPI_Accumulate(add, 3, MPI_INT, 0, 1, 1, strided, MPI_SUM, win));
  CHECK_MPI(MPI_Win_fence(0, win));
  CHECK(mem[0] == 0 && mem[1] == 11 && mem[2] == 20 && mem[3] == 32 && mem[4] == 40 && mem[5] == 53);
  CHECK_MPI(MPI_Type_free(&strided));
  CHECK_MPI(MPI_Win_free(&win));

  /* Reals, complex numbers, bytes and unsigned integers. */
  double d[2] = {1.5, -2.0};
  double _Complex z = 1.0 + 2.0 * I, w = 3.0 - 1.0 * I;
  unsigned char bytes[2] = {0x0f, 0xf0};
  unsigned short us = 65535;
  struct mixed { double d[2]; double _Complex z; unsigned char b[2]; unsigned short us; } m;
  m.d[0] = 2.0; m.d[1] = 4.0; m.z = w; m.b[0] = 0x3c; m.b[1] = 0x3c; m.us = 2;
  CHECK_MPI(MPI_Win_create(&m, sizeof(m), 1, MPI_INFO_NULL, MPI_COMM_WORLD, &win));
  CHECK_MPI(MPI_Win_fence(0, win));
  CHECK_MPI(MPI_Accumulate(d, 2, MPI_DOUBLE, 0, 0, 2, MPI_DOUBLE, MPI_MAX, win));
  CHECK_MPI(MPI_Accumulate(&z, 1, MPI_C_DOUBLE_COMPLEX, 0, offsetof(struct mixed, z), 1, MPI_C_DOUBLE_COMPLEX, MPI_PROD, win));
  CHECK_MPI(MPI_Accumulate(bytes, 2, MPI_BYTE, 0, offsetof(struct mixed, b), 2, MPI_BYTE, MPI_BAND, win));
  CHECK_MPI(MPI_Accumulate(&us, 1, MPI_UNSIGNED_SHORT, 0, offsetof(struct mixed, us), 1, MPI_UNSIGNED_SHORT, MPI_SUM, win));
  CHECK_MPI(MPI_Win_fence(0, win));
  CHECK(m.d[0] == 2.0 && m.d[1] == 4.0);
  CHECK(creal(m.z) == 5.0 && cimag(m.z) == 5.0);
  CHECK(m.b[0] == 0x0c && m.b[1] == 0x30);
  CHECK(m.us == 1); /* unsigned sums wrap */
  CHECK_MPI(MPI_Win_free(&win));
}

/* MINLOC and MAXLOC take the smaller index on a tie (Section 6.9.4). */
static void test_minloc(void)
{
  struct { double v; int i; } t[3] = {{1.0, 5}, {2.0, 5}, {3.0, 5}}, o[3] = {{0.5, 9}, {2.0, 1}, {4.0, 9}};
  MPI_Win win;
  CHECK_MPI(MPI_Win_create(t, sizeof(t), 1, MPI_INFO_NULL, MPI_COMM_WORLD, &win));
  CHECK_MPI(MPI_Win_fence(0, win));
  CHECK_MPI(MPI_Accumulate(o, 3, MPI_DOUBLE_INT, 0, 0, 3, MPI_DOUBLE_INT, MPI_MINLOC, win));
  CHECK_MPI(MPI_Win_fence(0, win));
  CHECK(t[0].v == 0.5 && t[0].i == 9);
  CHECK(t[1].v == 2.0 && t[1].i == 1);
  CHECK(t[2].v == 3.0 && t[2].i == 5);
  CHECK_MPI(MPI_Win_fence(0, win));
  CHECK_MPI(MPI_Accumulate(o, 3, MPI_DOUBLE_INT, 0, 0, 3, MPI_DOUBLE_INT, MPI_MAXLOC, win));
  CHECK_MPI(MPI_Win_fence(0, win));
  CHECK(t[0].v == 0.5 && t[0].i == 9);
  CHECK(t[1].v == 2.0 && t[1].i == 1);
  CHECK(t[2].v == 4.0 && t[2].i == 9);
  CHECK_MPI(MPI_Win_free(&win));
}

/* Get-accumulate, fetch-and-op and compare-and-swap return the old target data. */
static void test_fetch(void)
{
  long mem[4] = {10, 20, 30, 40};
  MPI_Win win;
  CHECK_MPI(MPI_Win_create(mem, sizeof(mem), sizeof(long), MPI_INFO_NULL, MPI_COMM_WORLD, &win));
  CHECK_MPI(MPI_Win_lock(MPI_LOCK_EXCLUSIVE, 0, 0, win));
  long add[2] = {1, 2}, old[2] = {0, 0};
  CHECK_MPI(MPI_Get_accumulate(add, 2, MPI_LONG, old, 2, MPI_LONG, 0, 1, 2, MPI_LONG, MPI_SUM, win));
  CHECK_MPI(MPI_Win_flush(0, win));
  CHECK(old[0] == 20 && old[1] == 30 && mem[1] == 21 && mem[2] == 32);
  CHECK_MPI(MPI_Get_accumulate(NULL, 0, MPI_LONG, old, 2, MPI_LONG, 0, 2, 2, MPI_LONG, MPI_NO_OP, win));
  CHECK_MPI(MPI_Win_flush(0, win));
  CHECK(old[0] == 32 && old[1] == 40 && mem[2] == 32);

  long one = 1, prev = 0;
  CHECK_MPI(MPI_Fetch_and_op(&one, &prev, MPI_LONG, 0, 3, MPI_SUM, win));
  CHECK_MPI(MPI_Win_flush(0, win));
  CHECK(prev == 40 && mem[3] == 41);

  long compare = 10, swap = 99;
  CHECK_MPI(MPI_Compare_and_swap(&swap, &compare, &prev, MPI_LONG, 0, 0, win));
  CHECK_MPI(MPI_Win_flush(0, win));
  CHECK(prev == 10 && mem[0] == 99);
  CHECK_MPI(MPI_Compare_and_swap(&one, &compare, &prev, MPI_LONG, 0, 0, win));
  CHECK_MPI(MPI_Win_flush(0, win));
  CHECK(prev == 99 && mem[0] == 99);
  CHECK_MPI(MPI_Win_unlock(0, win));
  CHECK_MPI(MPI_Win_free(&win));
}

/* The request-based operations belong to a passive-target epoch (Section 12.3.5). */
static void test_requests(void)
{
  float mem[4] = {0};
  MPI_Win win;
  CHECK_MPI(MPI_Win_create(mem, sizeof(mem), sizeof(float), MPI_INFO_NULL, MPI_COMM_WORLD, &win));
  CHECK_MPI(MPI_Win_lock_all(0, win));
  float src[2] = {1.5f, 2.5f}, dst[2] = {0, 0}, old = 0;
  MPI_Request req[4];
  CHECK_MPI(MPI_Rput(src, 2, MPI_FLOAT, 0, 0, 2, MPI_FLOAT, win, &req[0]));
  CHECK(req[0] != MPI_REQUEST_NULL);
  CHECK_MPI(MPI_Wait(&req[0], MPI_STATUS_IGNORE));
  CHECK(req[0] == MPI_REQUEST_NULL && mem[0] == 1.5f && mem[1] == 2.5f);
  CHECK_MPI(MPI_Raccumulate(src, 2, MPI_FLOAT, 0, 0, 2, MPI_FLOAT, MPI_SUM, win, &req[1]));
  CHECK_MPI(MPI_Wait(&req[1], MPI_STATUS_IGNORE));
  CHECK_MPI(MPI_Rget(dst, 2, MPI_FLOAT, 0, 0, 2, MPI_FLOAT, win, &req[2]));
  CHECK_MPI(MPI_Wait(&req[2], MPI_STATUS_IGNORE));
  CHECK(dst[0] == 3.0f && dst[1] == 5.0f);
  CHECK_MPI(MPI_Rget_accumulate(src, 1, MPI_FLOAT, &old, 1, MPI_FLOAT, 0, 1, 1, MPI_FLOAT, MPI_REPLACE, win, &req[3]));
  CHECK_MPI(MPI_Wait(&req[3], MPI_STATUS_IGNORE));
  CHECK(old == 5.0f && mem[1] == 1.5f);
  CHECK_MPI(MPI_Win_unlock_all(win));
  CHECK_MPI(MPI_Win_free(&win));
}

/* A dynamic window: target displacements are addresses in attached memory. */
static void test_dynamic(void)
{
  MPI_Win win;
  CHECK_MPI(MPI_Win_create_dynamic(MPI_INFO_NULL, MPI_COMM_WORLD, &win));
  int region[4] = {0};
  CHECK_MPI(MPI_Win_attach(win, region, sizeof(region)));
  MPI_Aint disp;
  CHECK_MPI(MPI_Get_address(&region[2], &disp));
  int v = 7;
  CHECK_MPI(MPI_Win_lock(MPI_LOCK_SHARED, 0, 0, win));
  CHECK_MPI(MPI_Put(&v, 1, MPI_INT, 0, disp, 1, MPI_INT, win));
  CHECK_MPI(MPI_Win_unlock(0, win));
  CHECK(region[2] == 7);
  CHECK_MPI(MPI_Win_detach(win, region));
  CHECK_MPI(MPI_Win_free(&win));
}

/* The other synchronization calls complete at once with one process. */
static void test_synchronization(void)
{
  int mem = 0;
  MPI_Win win;
  MPI_Group group;
  CHECK_MPI(MPI_Win_create(&mem, sizeof(mem), 1, MPI_INFO_NULL, MPI_COMM_WORLD, &win));
  CHECK_MPI(MPI_Win_get_group(win, &group));
  CHECK_MPI(MPI_Win_post(group, 0, win));
  CHECK_MPI(MPI_Win_start(group, 0, win));
  CHECK_MPI(MPI_Win_complete(win));
  int flag = 0;
  CHECK_MPI(MPI_Win_test(win, &flag));
  CHECK(flag);
  CHECK_MPI(MPI_Group_free(&group));
  CHECK_MPI(MPI_Win_lock(MPI_LOCK_EXCLUSIVE, 0, 0, win));
  CHECK_MPI(MPI_Win_flush_local(0, win));
  CHECK_MPI(MPI_Win_flush_all(win));
  CHECK_MPI(MPI_Win_flush_local_all(win));
  CHECK_MPI(MPI_Win_sync(win));
  CHECK_MPI(MPI_Win_unlock(0, win));
  CHECK_MPI(MPI_Win_free(&win));
}

static int user_calls;
static void int_sum(void *in, void *inout, int *len, MPI_Datatype *type)
{
  user_calls++;
  CHECK(*type == MPI_INT);
  for (int i = 0; i < *len; i++) ((int *)inout)[i] += ((int *)in)[i];
}
static void int_max_c(void *in, void *inout, MPI_Count *len, MPI_Datatype *type)
{
  user_calls++;
  CHECK(*type == MPI_INT);
  for (MPI_Count i = 0; i < *len; i++)
    if (((int *)in)[i] > ((int *)inout)[i]) ((int *)inout)[i] = ((int *)in)[i];
}

/* MPI_Reduce_local with predefined and user operations (Section 6.9.7). */
static void test_reduce_local(void)
{
  int in[3] = {1, 5, -2}, io[3] = {4, 2, -3};
  CHECK_MPI(MPI_Reduce_local(in, io, 3, MPI_INT, MPI_SUM));
  CHECK(io[0] == 5 && io[1] == 7 && io[2] == -5);
  CHECK_MPI(MPI_Reduce_local_c(in, io, 3, MPI_INT, MPI_MIN));
  CHECK(io[0] == 1 && io[1] == 5 && io[2] == -5);
  int pin[2] = {3, 7}, pio[2] = {3, 2};
  CHECK_MPI(MPI_Reduce_local(pin, pio, 1, MPI_2INT, MPI_MAXLOC));
  CHECK(pio[0] == 3 && pio[1] == 2);

  MPI_Op sum, max;
  int commute = -1;
  CHECK_MPI(MPI_Op_create(int_sum, 0, &sum));
  CHECK_MPI(MPI_Op_create_c(int_max_c, 1, &max));
  CHECK_MPI(MPI_Op_commutative(sum, &commute));
  CHECK(commute == 0);
  CHECK_MPI(MPI_Op_commutative(max, &commute));
  CHECK(commute == 1);
  CHECK_MPI(MPI_Op_commutative(MPI_SUM, &commute));
  CHECK(commute == 1);
  user_calls = 0;
  int a[2] = {1, 2}, b[2] = {10, 1};
  CHECK_MPI(MPI_Reduce_local(a, b, 2, MPI_INT, sum));
  CHECK(user_calls == 1 && b[0] == 11 && b[1] == 3);
  CHECK_MPI(MPI_Reduce_local(a, b, 2, MPI_INT, max));
  CHECK(user_calls == 2 && b[0] == 11 && b[1] == 3);
  CHECK_MPI(MPI_Op_free(&sum));
  CHECK_MPI(MPI_Op_free(&max));
  CHECK(sum == MPI_OP_NULL && max == MPI_OP_NULL);
}

/* Behaviour that the standard leaves open: the stub's answers to erroneous calls. An
 * erroneous accumulate changes nothing. */
static void test_stub(void)
{
  int mem[4] = {1, 2, 3, 4}, v[4] = {9, 9, 9, 9};
  float f = 1.0f;
  MPI_Win win;
  CHECK_MPI(MPI_Win_create(mem, sizeof(mem), sizeof(int), MPI_INFO_NULL, MPI_COMM_WORLD, &win));
  CHECK(error_class(MPI_Put(v, 2, MPI_INT, 0, 3, 2, MPI_INT, win)) == MPI_ERR_RMA_RANGE);
  CHECK(error_class(MPI_Get(v, 1, MPI_INT, 0, -1, 1, MPI_INT, win)) == MPI_ERR_RMA_RANGE);
  CHECK(error_class(MPI_Put(v, 1, MPI_INT, 1, 0, 1, MPI_INT, win)) == MPI_ERR_RANK);
  CHECK(error_class(MPI_Put(v, 2, MPI_INT, 0, 0, 1, MPI_INT, win)) == MPI_ERR_COUNT);
  CHECK(error_class(MPI_Accumulate(v, 1, MPI_INT, 0, 0, 2, MPI_INT, MPI_SUM, win)) == MPI_ERR_COUNT);
  CHECK(error_class(MPI_Accumulate(&f, 1, MPI_FLOAT, 0, 0, 1, MPI_INT, MPI_SUM, win)) == MPI_ERR_TYPE);
  CHECK(error_class(MPI_Accumulate(v, 1, MPI_INT, 0, 0, 1, MPI_INT, MPI_MINLOC, win)) == MPI_ERR_OP);
  CHECK(error_class(MPI_Accumulate(v, 1, MPI_INT, 0, 0, 1, MPI_INT, MPI_OP_NULL, win)) == MPI_ERR_OP);
  MPI_Op user;
  CHECK_MPI(MPI_Op_create(int_sum, 1, &user));
  CHECK(error_class(MPI_Accumulate(v, 1, MPI_INT, 0, 0, 1, MPI_INT, user, win)) == MPI_ERR_OP);
  MPI_Op freed = user;
  CHECK_MPI(MPI_Op_free(&user));
  CHECK(user == MPI_OP_NULL);
  CHECK(error_class(MPI_Op_free(&freed)) == MPI_ERR_OP);
  CHECK(mem[0] == 1 && mem[1] == 2 && mem[2] == 3 && mem[3] == 4);

  MPI_Datatype pair;
  CHECK_MPI(MPI_Type_contiguous(2, MPI_INT, &pair));
  CHECK_MPI(MPI_Type_commit(&pair));
  int cmp[2] = {1, 2}, res[2];
  CHECK(error_class(MPI_Compare_and_swap(v, cmp, res, pair, 0, 0, win)) == MPI_ERR_TYPE);
  CHECK_MPI(MPI_Type_free(&pair));
  int ia = 0;
  CHECK(error_class(MPI_Win_attach(win, &ia, sizeof(ia))) == MPI_ERR_RMA_FLAVOR);
  MPI_Win freed_win = win;
  CHECK_MPI(MPI_Win_free(&win));
  CHECK(error_class(MPI_Put(v, 1, MPI_INT, 0, 0, 1, MPI_INT, freed_win)) == MPI_ERR_WIN);
  CHECK(error_class(MPI_Win_fence(0, freed_win)) == MPI_ERR_WIN);

  /* Memory not attached to a dynamic window is out of range. */
  CHECK_MPI(MPI_Win_create_dynamic(MPI_INFO_NULL, MPI_COMM_WORLD, &win));
  MPI_Aint disp;
  CHECK_MPI(MPI_Get_address(&mem[0], &disp));
  CHECK(error_class(MPI_Put(v, 1, MPI_INT, 0, disp, 1, MPI_INT, win)) == MPI_ERR_RMA_RANGE);
  CHECK(error_class(MPI_Win_detach(win, mem)) == MPI_ERR_RMA_ATTACH);
  CHECK_MPI(MPI_Win_attach(win, mem, sizeof(mem)));
  CHECK_MPI(MPI_Put(v, 1, MPI_INT, 0, disp, 1, MPI_INT, win));
  CHECK(mem[0] == 9);
  CHECK_MPI(MPI_Win_detach(win, mem));
  CHECK(error_class(MPI_Put(v, 1, MPI_INT, 0, disp, 1, MPI_INT, win)) == MPI_ERR_RMA_RANGE);
  CHECK_MPI(MPI_Win_free(&win));

  /* MPI_REPLACE and MPI_NO_OP are not reductions; the stub has no 16-byte reals or integers. */
  int in = 1, io = 2;
  CHECK(error_class(MPI_Reduce_local(&in, &io, 1, MPI_INT, MPI_REPLACE)) == MPI_ERR_OP);
  CHECK(error_class(MPI_Reduce_local(&in, &io, 1, MPI_INT, MPI_NO_OP)) == MPI_ERR_OP);
  double _Complex za = 1.0, zb = 2.0;
  CHECK(error_class(MPI_Reduce_local(&za, &zb, 1, MPI_C_DOUBLE_COMPLEX, MPI_MAX)) == MPI_ERR_OP);
  char q[2][16] = {{0}};
  CHECK(error_class(MPI_Reduce_local(q[0], q[1], 1, MPI_REAL16, MPI_SUM)) == MPI_ERR_TYPE);
  CHECK(error_class(MPI_Reduce_local(q[0], q[1], 1, MPI_INTEGER16, MPI_SUM)) == MPI_ERR_TYPE);
  CHECK(io == 2);
}

int main(int argc, char **argv)
{
  int stub = argc > 1 && strcmp(argv[1], "stub") == 0;
  CHECK_MPI(MPI_Init(&argc, &argv));
  CHECK_MPI(MPI_Comm_set_errhandler(MPI_COMM_WORLD, MPI_ERRORS_RETURN));
  test_flavors();
  test_put_get();
  test_accumulate();
  test_minloc();
  test_fetch();
  test_requests();
  test_dynamic();
  test_synchronization();
  test_reduce_local();
  if (stub) test_stub();
  CHECK_MPI(MPI_Finalize());
  printf("test_rma: all checks passed\n");
  return 0;
}
