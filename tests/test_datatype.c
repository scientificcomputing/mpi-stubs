/* Tests datatypes (MPI-5.0 Chapter 5): the sizes of the predefined datatypes, the type maps
 * and the decoding of derived datatypes, packing, the "external32" representation, and
 * communication with datatypes whose data have gaps.
 *
 * The expected sizes come from the C compiler, so the test holds on any target. Every
 * check holds for any MPI run with one process, except those run with the argument "stub",
 * which check behaviour that the standard leaves open. */
#include <mpi.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include "check.h"

static int error_class(int err)
{
  int cls = MPI_SUCCESS;
  MPI_Error_class(err, &cls);
  return cls;
}

static MPI_Count size_of(MPI_Datatype type)
{
  MPI_Count size = -1;
  CHECK_MPI(MPI_Type_size_c(type, &size));
  return size;
}

/* Check the lower bound and extent, and the true lower bound and true extent, of type. */
static void check_bounds(MPI_Datatype type, MPI_Aint lb, MPI_Aint extent, MPI_Aint true_lb, MPI_Aint true_extent)
{
  MPI_Aint l = -1, e = -1;
  CHECK_MPI(MPI_Type_get_extent(type, &l, &e));
  CHECK(l == lb && e == extent);
  CHECK_MPI(MPI_Type_get_true_extent(type, &l, &e));
  CHECK(l == true_lb && e == true_extent);
}

/* Check the combiner and the number of arguments that MPI_Type_get_envelope reports. */
static void check_envelope(MPI_Datatype type, int combiner, int ni, int na, int nd)
{
  int i = -1, a = -1, d = -1, c = -1;
  CHECK_MPI(MPI_Type_get_envelope(type, &i, &a, &d, &c));
  CHECK(c == combiner && i == ni && a == na && d == nd);
}

/* The size of every predefined C datatype is the size of its C type (Section 3.2.2). A
 * pair type holds a value and an int, with the extent of the C struct of both. */
static void test_predefined_sizes(void)
{
  struct { MPI_Datatype type; size_t size; } c_types[] = {
    { MPI_CHAR, sizeof(char) }, { MPI_SIGNED_CHAR, sizeof(signed char) },
    { MPI_UNSIGNED_CHAR, sizeof(unsigned char) }, { MPI_WCHAR, sizeof(wchar_t) },
    { MPI_SHORT, sizeof(short) }, { MPI_UNSIGNED_SHORT, sizeof(unsigned short) },
    { MPI_INT, sizeof(int) }, { MPI_UNSIGNED, sizeof(unsigned) },
    { MPI_LONG, sizeof(long) }, { MPI_UNSIGNED_LONG, sizeof(unsigned long) },
    { MPI_LONG_LONG, sizeof(long long) }, { MPI_UNSIGNED_LONG_LONG, sizeof(unsigned long long) },
    { MPI_FLOAT, sizeof(float) }, { MPI_DOUBLE, sizeof(double) },
    { MPI_LONG_DOUBLE, sizeof(long double) }, { MPI_C_BOOL, sizeof(_Bool) },
    { MPI_INT8_T, 1 }, { MPI_INT16_T, 2 }, { MPI_INT32_T, 4 }, { MPI_INT64_T, 8 },
    { MPI_UINT8_T, 1 }, { MPI_UINT16_T, 2 }, { MPI_UINT32_T, 4 }, { MPI_UINT64_T, 8 },
    { MPI_C_FLOAT_COMPLEX, 2 * sizeof(float) }, { MPI_C_DOUBLE_COMPLEX, 2 * sizeof(double) },
    { MPI_C_LONG_DOUBLE_COMPLEX, 2 * sizeof(long double) },
    { MPI_AINT, sizeof(MPI_Aint) }, { MPI_OFFSET, sizeof(MPI_Offset) }, { MPI_COUNT, sizeof(MPI_Count) },
    { MPI_BYTE, 1 }, { MPI_PACKED, 1 },
  };
  for (size_t i = 0; i < sizeof(c_types) / sizeof(c_types[0]); i++) {
    CHECK(size_of(c_types[i].type) == (MPI_Count)c_types[i].size);
    check_bounds(c_types[i].type, 0, (MPI_Aint)c_types[i].size, 0, (MPI_Aint)c_types[i].size);
    check_envelope(c_types[i].type, MPI_COMBINER_NAMED, 0, 0, 0);
  }

  struct double_int { double v; int i; };
  CHECK(size_of(MPI_DOUBLE_INT) == sizeof(double) + sizeof(int));
  check_bounds(MPI_DOUBLE_INT, 0, sizeof(struct double_int), 0, offsetof(struct double_int, i) + sizeof(int));
  struct short_int { short v; int i; };
  CHECK(size_of(MPI_SHORT_INT) == sizeof(short) + sizeof(int));
  check_bounds(MPI_SHORT_INT, 0, sizeof(struct short_int), 0, offsetof(struct short_int, i) + sizeof(int));
  CHECK(size_of(MPI_2INT) == 2 * sizeof(int));
  check_envelope(MPI_2INT, MPI_COMBINER_NAMED, 0, 0, 0);

  MPI_Datatype pair = MPI_DATATYPE_NULL;
  CHECK_MPI(MPI_Type_get_value_index(MPI_DOUBLE, MPI_INT, &pair));
  CHECK(pair == MPI_DOUBLE_INT);
}

/* The type map, the envelope and the contents of each constructor (Sections 5.1.2 to
 * 5.1.7 and 5.1.13). */
static void test_constructors(void)
{
  const MPI_Aint n = sizeof(int), d = sizeof(double);
  MPI_Datatype t;
  int ints[16];
  MPI_Aint addrs[4];
  MPI_Datatype types[4];

  /* 3 blocks of 2 ints, 4 ints apart: ints 0, 1, 4, 5, 8, 9. */
  CHECK_MPI(MPI_Type_vector(3, 2, 4, MPI_INT, &t));
  CHECK(size_of(t) == 6 * n);
  check_bounds(t, 0, 10 * n, 0, 10 * n);
  check_envelope(t, MPI_COMBINER_VECTOR, 3, 0, 1);
  CHECK_MPI(MPI_Type_get_contents(t, 3, 0, 1, ints, addrs, types));
  CHECK(ints[0] == 3 && ints[1] == 2 && ints[2] == 4 && types[0] == MPI_INT);
  CHECK_MPI(MPI_Type_free(&t));
  CHECK(t == MPI_DATATYPE_NULL);

  /* The stride of an hvector is in bytes, and is an address argument. */
  CHECK_MPI(MPI_Type_create_hvector(2, 1, 2 * d, MPI_DOUBLE, &t));
  check_bounds(t, 0, 3 * d, 0, 3 * d);
  check_envelope(t, MPI_COMBINER_HVECTOR, 2, 1, 1);
  CHECK_MPI(MPI_Type_get_contents(t, 2, 1, 1, ints, addrs, types));
  CHECK(ints[0] == 2 && ints[1] == 1 && addrs[0] == 2 * d);
  CHECK_MPI(MPI_Type_free(&t));

  /* Ints 3, 4 and 0: the type map keeps the order of the blocks. */
  int blens[2] = {2, 1}, displs[2] = {3, 0};
  CHECK_MPI(MPI_Type_indexed(2, blens, displs, MPI_INT, &t));
  CHECK(size_of(t) == 3 * n);
  check_bounds(t, 0, 5 * n, 0, 5 * n);
  check_envelope(t, MPI_COMBINER_INDEXED, 5, 0, 1);
  CHECK_MPI(MPI_Type_get_contents(t, 5, 0, 1, ints, addrs, types));
  CHECK(ints[0] == 2 && ints[1] == 2 && ints[2] == 1 && ints[3] == 3 && ints[4] == 0);
  CHECK_MPI(MPI_Type_free(&t));

  MPI_Aint hdispls[2] = {n, 4 * n};
  CHECK_MPI(MPI_Type_create_hindexed_block(2, 2, hdispls, MPI_INT, &t));
  check_bounds(t, n, 5 * n, n, 5 * n);
  check_envelope(t, MPI_COMBINER_HINDEXED_BLOCK, 2, 2, 1);
  CHECK_MPI(MPI_Type_free(&t));

  /* A struct of a double and a char: the extent is rounded up to the alignment of double,
   * as for the C struct (Section 5.1.6). */
  struct double_char { double v; char c; };
  int sblens[2] = {1, 1};
  MPI_Aint sdispls[2] = {0, offsetof(struct double_char, c)};
  MPI_Datatype stypes[2] = {MPI_DOUBLE, MPI_CHAR};
  CHECK_MPI(MPI_Type_create_struct(2, sblens, sdispls, stypes, &t));
  CHECK(size_of(t) == d + 1);
  check_bounds(t, 0, sizeof(struct double_char), 0, offsetof(struct double_char, c) + 1);
  check_envelope(t, MPI_COMBINER_STRUCT, 3, 2, 2);
  CHECK_MPI(MPI_Type_get_contents(t, 3, 2, 2, ints, addrs, types));
  CHECK(ints[0] == 2 && addrs[1] == sdispls[1] && types[0] == MPI_DOUBLE && types[1] == MPI_CHAR);
  CHECK_MPI(MPI_Type_free(&t));

  /* Resizing changes the bounds but not the true bounds. */
  CHECK_MPI(MPI_Type_create_resized(MPI_INT, -n, 4 * n, &t));
  check_bounds(t, -n, 4 * n, 0, n);
  check_envelope(t, MPI_COMBINER_RESIZED, 0, 2, 1);
  CHECK_MPI(MPI_Type_free(&t));

  /* Rows 1 and 2, columns 2 to 4, of a 4 x 5 array in C order: ints 7 to 9 and 12 to 14.
   * The bounds are those of the whole array. */
  int sizes[2] = {4, 5}, subsizes[2] = {2, 3}, starts[2] = {1, 2};
  CHECK_MPI(MPI_Type_create_subarray(2, sizes, subsizes, starts, MPI_ORDER_C, MPI_INT, &t));
  CHECK(size_of(t) == 6 * n);
  check_bounds(t, 0, 20 * n, 7 * n, 8 * n);
  check_envelope(t, MPI_COMBINER_SUBARRAY, 8, 0, 1);
  CHECK_MPI(MPI_Type_get_contents(t, 8, 0, 1, ints, addrs, types));
  CHECK(ints[0] == 2 && ints[1] == 4 && ints[3] == 2 && ints[6] == 2 && ints[7] == MPI_ORDER_C);
  CHECK_MPI(MPI_Type_free(&t));

  /* 10 ints in blocks of 3 over 4 processes: process 1 holds ints 3 to 5. */
  int gsize = 10, distrib = MPI_DISTRIBUTE_BLOCK, darg = MPI_DISTRIBUTE_DFLT_DARG, psize = 4;
  CHECK_MPI(MPI_Type_create_darray(4, 1, 1, &gsize, &distrib, &darg, &psize, MPI_ORDER_C, MPI_INT, &t));
  CHECK(size_of(t) == 3 * n);
  check_bounds(t, 0, 10 * n, 3 * n, 3 * n);
  check_envelope(t, MPI_COMBINER_DARRAY, 8, 0, 1);
  CHECK_MPI(MPI_Type_free(&t));

  /* 40 ints, cyclic over 2 processes. With the default block size of 1, process 0 holds the
   * 20 even ints. With a block size of 19 it holds ints 0 to 18 and 38 to 39. The ABI of
   * MPI-5.0 gave MPI_DISTRIBUTE_DFLT_DARG the value 19, so a block size of 19 was taken for
   * the default; the erratum of mpi-forum/mpi-issues#1128 makes it -5. */
  gsize = 40, distrib = MPI_DISTRIBUTE_CYCLIC, psize = 2;
  CHECK_MPI(MPI_Type_create_darray(2, 0, 1, &gsize, &distrib, &darg, &psize, MPI_ORDER_C, MPI_INT, &t));
  CHECK(size_of(t) == 20 * n);
  CHECK_MPI(MPI_Type_get_contents(t, 8, 0, 1, ints, addrs, types));
  CHECK(ints[5] == MPI_DISTRIBUTE_DFLT_DARG);
  CHECK_MPI(MPI_Type_free(&t));
  darg = 19;
  CHECK_MPI(MPI_Type_create_darray(2, 0, 1, &gsize, &distrib, &darg, &psize, MPI_ORDER_C, MPI_INT, &t));
  CHECK(size_of(t) == 21 * n);
  check_bounds(t, 0, 40 * n, 0, 40 * n);
  CHECK_MPI(MPI_Type_get_contents(t, 8, 0, 1, ints, addrs, types));
  CHECK(ints[5] == 19);
  CHECK_MPI(MPI_Type_free(&t));
}

/* A datatype made by a large-count constructor has large-count contents, which only the
 * _c variants of MPI_Type_get_envelope and MPI_Type_get_contents return (Section 5.1.13).
 * Its size need not fit an int. */
static void test_large_counts(void)
{
  MPI_Datatype t;
  MPI_Count ni, na, nc, nd, counts[1];
  int combiner, size;
  CHECK_MPI(MPI_Type_contiguous_c((MPI_Count)INT_MAX + 10, MPI_BYTE, &t));
  CHECK(size_of(t) == (MPI_Count)INT_MAX + 10);
  CHECK_MPI(MPI_Type_size(t, &size));
  CHECK(size == MPI_UNDEFINED);
  CHECK_MPI(MPI_Type_get_envelope_c(t, &ni, &na, &nc, &nd, &combiner));
  CHECK(combiner == MPI_COMBINER_CONTIGUOUS && ni == 0 && na == 0 && nc == 1 && nd == 1);
  MPI_Datatype old = MPI_DATATYPE_NULL;
  CHECK_MPI(MPI_Type_get_contents_c(t, 0, 0, 1, 1, NULL, NULL, counts, &old));
  CHECK(counts[0] == (MPI_Count)INT_MAX + 10 && old == MPI_BYTE);
  int i, a, d;
  CHECK(error_class(MPI_Type_get_envelope(t, &i, &a, &d, &combiner)) == MPI_ERR_TYPE);
  CHECK_MPI(MPI_Type_free(&t));
}

/* A duplicate decodes to MPI_COMBINER_DUP. MPI_Type_get_contents returns the datatypes of
 * the constructor; a derived one must be freed. Freeing a datatype that another datatype
 * uses leaves the other one working (Section 5.1.9). */
static void test_dup_and_free(void)
{
  MPI_Datatype vec, dup, cont, inner;
  CHECK_MPI(MPI_Type_dup(MPI_INT, &dup));
  check_envelope(dup, MPI_COMBINER_DUP, 0, 0, 1);
  CHECK(size_of(dup) == sizeof(int));
  CHECK_MPI(MPI_Type_free(&dup));

  CHECK_MPI(MPI_Type_vector(2, 1, 2, MPI_INT, &vec));
  CHECK_MPI(MPI_Type_contiguous(2, vec, &cont));
  CHECK_MPI(MPI_Type_free(&vec));
  CHECK_MPI(MPI_Type_commit(&cont));
  int ints[1];
  CHECK_MPI(MPI_Type_get_contents(cont, 1, 0, 1, ints, NULL, &inner));
  CHECK(ints[0] == 2);
  check_envelope(inner, MPI_COMBINER_VECTOR, 3, 0, 1);
  CHECK_MPI(MPI_Type_free(&inner));

  /* cont is ints 0, 2, 3 and 5: each vector has extent 3 ints. */
  int in[6] = {10, 11, 12, 13, 14, 15}, out[4] = {0, 0, 0, 0}, pos = 0;
  CHECK_MPI(MPI_Pack(in, 1, cont, out, (int)sizeof(out), &pos, MPI_COMM_SELF));
  CHECK(pos == 4 * (int)sizeof(int));
  CHECK(out[0] == 10 && out[1] == 12 && out[2] == 13 && out[3] == 15);
  CHECK_MPI(MPI_Type_free(&cont));

  MPI_Datatype null = MPI_DATATYPE_NULL, predefined = MPI_INT;
  CHECK(error_class(MPI_Type_free(&predefined)) == MPI_ERR_TYPE);
  CHECK(error_class(MPI_Type_free(&null)) == MPI_ERR_TYPE);
  CHECK(error_class(MPI_Type_commit(&null)) == MPI_ERR_TYPE);
  CHECK(error_class(MPI_Type_dup(MPI_DATATYPE_NULL, &dup)) == MPI_ERR_TYPE);
}

/* Pack and unpack follow the type map, and fail if the buffer is too small. */
static void test_pack(void)
{
  MPI_Datatype vec;
  int in[6] = {0, 1, 2, 3, 4, 5}, packed[3], out[6] = {-1, -1, -1, -1, -1, -1}, pos = 0, size = 0;
  CHECK_MPI(MPI_Type_vector(3, 1, 2, MPI_INT, &vec));
  CHECK_MPI(MPI_Type_commit(&vec));
  CHECK_MPI(MPI_Pack_size(1, vec, MPI_COMM_SELF, &size));
  CHECK(size >= 3 * (int)sizeof(int));
  CHECK_MPI(MPI_Pack(in, 1, vec, packed, (int)sizeof(packed), &pos, MPI_COMM_SELF));
  CHECK(pos == 3 * (int)sizeof(int) && packed[0] == 0 && packed[1] == 2 && packed[2] == 4);
  pos = 0;
  CHECK_MPI(MPI_Unpack(packed, (int)sizeof(packed), &pos, out, 1, vec, MPI_COMM_SELF));
  CHECK(out[0] == 0 && out[1] == -1 && out[2] == 2 && out[3] == -1 && out[4] == 4 && out[5] == -1);
  pos = 0;
  CHECK(error_class(MPI_Pack(in, 1, vec, packed, 2 * (int)sizeof(int), &pos, MPI_COMM_SELF)) == MPI_ERR_TRUNCATE);
  CHECK_MPI(MPI_Type_free(&vec));
}

/* "external32" is big-endian, with fixed sizes: a long takes 4 bytes and a long double is
 * an IEEE binary128 (Section 14.5.2). */
static void test_external32(void)
{
  unsigned char buf[16];
  MPI_Aint pos = 0, size = 0;
  int one = 1;
  CHECK_MPI(MPI_Pack_external("external32", &one, 1, MPI_INT, buf, sizeof(buf), &pos));
  CHECK(pos == 4 && buf[0] == 0 && buf[1] == 0 && buf[2] == 0 && buf[3] == 1);

  long minus_two = -2, back = 0;
  CHECK_MPI(MPI_Pack_external_size("external32", 1, MPI_LONG, &size));
  CHECK(size == 4);
  pos = 0;
  CHECK_MPI(MPI_Pack_external("external32", &minus_two, 1, MPI_LONG, buf, sizeof(buf), &pos));
  CHECK(pos == 4 && buf[0] == 0xff && buf[3] == 0xfe);
  pos = 0;
  CHECK_MPI(MPI_Unpack_external("external32", buf, 4, &pos, &back, 1, MPI_LONG));
  CHECK(back == -2);

  double x = 1.0;
  pos = 0;
  CHECK_MPI(MPI_Pack_external("external32", &x, 1, MPI_DOUBLE, buf, sizeof(buf), &pos));
  CHECK(pos == 8 && buf[0] == 0x3f && buf[1] == 0xf0 && buf[7] == 0);

  long double y = 1.5L, z = 0;
  pos = 0;
  CHECK_MPI(MPI_Pack_external("external32", &y, 1, MPI_LONG_DOUBLE, buf, sizeof(buf), &pos));
  CHECK(pos == 16 && buf[0] == 0x3f && buf[1] == 0xff && buf[2] == 0x80 && buf[3] == 0 && buf[15] == 0);
  pos = 0;
  CHECK_MPI(MPI_Unpack_external("external32", buf, 16, &pos, &z, 1, MPI_LONG_DOUBLE));
  CHECK(z == 1.5L);
}

/* A message carries the data of the send datatype, without its gaps, into the receive
 * datatype. A receive keeps working if its datatype is freed while it is pending. */
static void test_communication(void)
{
  MPI_Datatype vec, two;
  MPI_Request req;
  MPI_Status status;
  int in[6] = {0, 1, 2, 3, 4, 5}, out[3] = {0, 0, 0}, spread[6] = {-1, -1, -1, -1, -1, -1};
  CHECK_MPI(MPI_Type_vector(3, 1, 2, MPI_INT, &vec));
  CHECK_MPI(MPI_Type_commit(&vec));

  CHECK_MPI(MPI_Sendrecv(in, 1, vec, 0, 1, out, 3, MPI_INT, 0, 1, MPI_COMM_SELF, &status));
  CHECK(out[0] == 0 && out[1] == 2 && out[2] == 4);

  CHECK_MPI(MPI_Irecv(spread, 1, vec, 0, 2, MPI_COMM_SELF, &req));
  CHECK_MPI(MPI_Type_free(&vec));
  CHECK_MPI(MPI_Send(in, 3, MPI_INT, 0, 2, MPI_COMM_SELF));
  CHECK_MPI(MPI_Wait(&req, &status));
  CHECK(spread[0] == 0 && spread[1] == -1 && spread[2] == 1 && spread[3] == -1 && spread[4] == 2);

  /* 3 ints received with a datatype of 2 ints: 1.5 datatypes, 3 basic elements. */
  int count = 0;
  CHECK_MPI(MPI_Type_contiguous(2, MPI_INT, &two));
  CHECK_MPI(MPI_Type_commit(&two));
  CHECK_MPI(MPI_Sendrecv(in, 3, MPI_INT, 0, 3, out, 2, two, 0, 3, MPI_COMM_SELF, &status));
  CHECK_MPI(MPI_Get_count(&status, two, &count));
  CHECK(count == MPI_UNDEFINED);
  CHECK_MPI(MPI_Get_elements(&status, two, &count));
  CHECK(count == 3);
  CHECK_MPI(MPI_Status_set_elements(&status, two, 5));
  CHECK_MPI(MPI_Get_elements(&status, two, &count));
  CHECK(count == 5);
  CHECK_MPI(MPI_Type_free(&two));
  CHECK(error_class(MPI_Get_count(&status, MPI_DATATYPE_NULL, &count)) == MPI_ERR_TYPE);
}

/* Collectives carry the data of their datatypes, without the gaps. With one process, a
 * reduction returns the contribution of that process. MPI_DOUBLE_INT has a gap after the
 * int on most targets, so its size is less than its extent. */
static void test_collectives(void)
{
  struct double_int { double v; int i; } pin[2] = {{1.0, 7}, {2.0, 9}}, pout[2] = {{0.0, -1}, {0.0, -1}};
  CHECK_MPI(MPI_Allreduce(pin, pout, 2, MPI_DOUBLE_INT, MPI_MAXLOC, MPI_COMM_SELF));
  CHECK(pout[0].v == 1.0 && pout[0].i == 7 && pout[1].v == 2.0 && pout[1].i == 9);

  MPI_Datatype vec;
  int in[6] = {0, 1, 2, 3, 4, 5}, out[3] = {-1, -1, -1}, spread[6] = {-1, -1, -1, -1, -1, -1};
  CHECK_MPI(MPI_Type_vector(3, 1, 2, MPI_INT, &vec));
  CHECK_MPI(MPI_Type_commit(&vec));
  CHECK_MPI(MPI_Gather(in, 1, vec, out, 3, MPI_INT, 0, MPI_COMM_SELF));
  CHECK(out[0] == 0 && out[1] == 2 && out[2] == 4);
  CHECK_MPI(MPI_Alltoall(out, 3, MPI_INT, spread, 1, vec, MPI_COMM_SELF));
  CHECK(spread[0] == 0 && spread[1] == -1 && spread[2] == 2 && spread[3] == -1 && spread[4] == 4 && spread[5] == -1);
  CHECK_MPI(MPI_Type_free(&vec));
}

/* A file holds the data of the datatype in type-map order, without the gaps. The two
 * modes of the test may run at the same time, so each writes its own file. */
static void test_file(const char *path)
{
  MPI_Datatype vec;
  MPI_File fh;
  MPI_Status status;
  int in[6] = {0, 1, 2, 3, 4, 5}, out[3] = {-1, -1, -1}, spread[6] = {-1, -1, -1, -1, -1, -1}, count = 0;
  CHECK_MPI(MPI_Type_vector(3, 1, 2, MPI_INT, &vec));
  CHECK_MPI(MPI_Type_commit(&vec));
  CHECK_MPI(MPI_File_open(MPI_COMM_SELF, path, MPI_MODE_CREATE | MPI_MODE_RDWR, MPI_INFO_NULL, &fh));
  CHECK_MPI(MPI_File_set_errhandler(fh, MPI_ERRORS_RETURN));
  CHECK_MPI(MPI_File_write_at(fh, 0, in, 1, vec, &status));
  CHECK_MPI(MPI_File_read_at(fh, 0, out, 3, MPI_INT, &status));
  CHECK_MPI(MPI_Get_count(&status, MPI_INT, &count));
  CHECK(count == 3 && out[0] == 0 && out[1] == 2 && out[2] == 4);
  CHECK_MPI(MPI_File_read_at(fh, 0, spread, 1, vec, &status));
  CHECK(spread[0] == 0 && spread[1] == -1 && spread[2] == 2 && spread[3] == -1 && spread[4] == 4);
  CHECK_MPI(MPI_File_close(&fh));
  CHECK_MPI(MPI_File_delete(path, MPI_INFO_NULL));
  CHECK_MPI(MPI_Type_free(&vec));
}

/* A persistent receive, and a persistent neighbourhood collective with one datatype per
 * neighbour, keep working if their datatypes are freed before they start. */
static void test_persistent(void)
{
  MPI_Datatype vec, other;
  MPI_Request req;
  MPI_Status status;
  int in[3] = {0, 1, 2}, spread[6] = {-1, -1, -1, -1, -1, -1};
  CHECK_MPI(MPI_Type_vector(3, 1, 2, MPI_INT, &vec));
  CHECK_MPI(MPI_Type_commit(&vec));
  CHECK_MPI(MPI_Recv_init(spread, 1, vec, 0, 5, MPI_COMM_SELF, &req));
  CHECK_MPI(MPI_Type_free(&vec));
  CHECK_MPI(MPI_Type_contiguous(4, MPI_CHAR, &other));
  CHECK_MPI(MPI_Start(&req));
  CHECK_MPI(MPI_Send(in, 3, MPI_INT, 0, 5, MPI_COMM_SELF));
  CHECK_MPI(MPI_Wait(&req, &status));
  CHECK(spread[0] == 0 && spread[1] == -1 && spread[2] == 1 && spread[3] == -1 && spread[4] == 2);
  CHECK_MPI(MPI_Request_free(&req));
  CHECK_MPI(MPI_Type_free(&other));

  /* A graph in which the process is its own only neighbour. */
  MPI_Comm graph;
  int self = 0, weight = 1, scount = 1, rcount = 3, out[3] = {-1, -1, -1}, wide[6] = {0, 1, 2, 3, 4, 5};
  MPI_Aint zero = 0;
  MPI_Datatype rtype = MPI_INT;
  CHECK_MPI(MPI_Dist_graph_create_adjacent(MPI_COMM_SELF, 1, &self, &weight, 1, &self, &weight, MPI_INFO_NULL, 0, &graph));
  CHECK_MPI(MPI_Comm_set_errhandler(graph, MPI_ERRORS_RETURN));
  CHECK_MPI(MPI_Type_vector(3, 1, 2, MPI_INT, &vec));
  CHECK_MPI(MPI_Type_commit(&vec));
  /* The caller keeps the arrays until the request is freed; vec is freed through a copy. */
  MPI_Datatype stypes[1] = {vec};
  CHECK_MPI(MPI_Neighbor_alltoallw_init(wide, &scount, &zero, stypes, out, &rcount, &zero, &rtype, graph, MPI_INFO_NULL, &req));
  CHECK_MPI(MPI_Type_free(&vec));
  CHECK_MPI(MPI_Type_contiguous(4, MPI_CHAR, &other));
  CHECK_MPI(MPI_Start(&req));
  CHECK_MPI(MPI_Wait(&req, &status));
  CHECK(out[0] == 0 && out[1] == 2 && out[2] == 4);
  CHECK_MPI(MPI_Request_free(&req));
  CHECK_MPI(MPI_Type_free(&other));
  CHECK_MPI(MPI_Comm_free(&graph));
}

static int failing_copy(MPI_Datatype type, int keyval, void *extra_state, void *in, void *out, int *flag)
{
  (void)type; (void)keyval; (void)extra_state; (void)in; (void)out;
  *flag = 0;
  return MPI_ERR_OTHER;
}

/* Behaviour that the standard leaves open: the stub's answers to erroneous calls, and the
 * alignment of the 16-byte Fortran types, which follows gfortran. */
static void test_stub(void)
{
  /* Freeing a handle twice fails, even when another datatype still uses the datatype. */
  MPI_Datatype vec, copy, cont;
  CHECK_MPI(MPI_Type_vector(2, 1, 2, MPI_INT, &vec));
  copy = vec;
  CHECK_MPI(MPI_Type_contiguous(2, vec, &cont));
  CHECK_MPI(MPI_Type_free(&vec));
  CHECK(error_class(MPI_Type_free(&copy)) == MPI_ERR_TYPE);
  int in[6] = {10, 11, 12, 13, 14, 15}, out[4] = {0, 0, 0, 0}, pos = 0;
  CHECK_MPI(MPI_Pack(in, 1, cont, out, (int)sizeof(out), &pos, MPI_COMM_SELF));
  CHECK(out[0] == 10 && out[1] == 12 && out[2] == 13 && out[3] == 15);
  CHECK_MPI(MPI_Type_free(&cont));

  /* A persistent send or receive checks its datatype when it is created. */
  MPI_Request req = MPI_REQUEST_NULL;
  CHECK(error_class(MPI_Send_init(in, 1, MPI_DATATYPE_NULL, 0, 0, MPI_COMM_SELF, &req)) == MPI_ERR_TYPE);
  CHECK(error_class(MPI_Recv_init(out, 1, MPI_DATATYPE_NULL, 0, 0, MPI_COMM_SELF, &req)) == MPI_ERR_TYPE);

  /* A failed constructor returns MPI_DATATYPE_NULL, and a failed MPI_Type_dup leaves no
   * attribute behind. */
  int good, bad, flag = 1;
  void *value;
  MPI_Datatype base, dup = MPI_INT;
  CHECK_MPI(MPI_Type_create_keyval(MPI_TYPE_DUP_FN, MPI_TYPE_NULL_DELETE_FN, &good, NULL));
  CHECK_MPI(MPI_Type_create_keyval(failing_copy, MPI_TYPE_NULL_DELETE_FN, &bad, NULL));
  CHECK_MPI(MPI_Type_contiguous(2, MPI_INT, &base));
  CHECK_MPI(MPI_Type_set_attr(base, good, &flag));
  CHECK_MPI(MPI_Type_set_attr(base, bad, &flag));
  CHECK(error_class(MPI_Type_dup(base, &dup)) == MPI_ERR_OTHER);
  CHECK(dup == MPI_DATATYPE_NULL);
  dup = MPI_INT;
  CHECK(error_class(MPI_Type_contiguous(-1, MPI_INT, &dup)) == MPI_ERR_COUNT);
  CHECK(dup == MPI_DATATYPE_NULL);
  CHECK_MPI(MPI_Type_contiguous(3, MPI_INT, &cont));
  CHECK_MPI(MPI_Type_get_attr(cont, good, &value, &flag));
  CHECK(!flag);
  CHECK_MPI(MPI_Type_free(&cont));
  CHECK_MPI(MPI_Type_free(&base));
  CHECK_MPI(MPI_Type_free_keyval(&good));
  CHECK_MPI(MPI_Type_free_keyval(&bad));

  /* MPI_Type_create_f90_real and _complex need p or r. */
  MPI_Datatype f90;
  CHECK(error_class(MPI_Type_create_f90_real(MPI_UNDEFINED, MPI_UNDEFINED, &f90)) == MPI_ERR_ARG);
  CHECK(error_class(MPI_Type_create_f90_complex(MPI_UNDEFINED, MPI_UNDEFINED, &f90)) == MPI_ERR_ARG);
  CHECK(error_class(MPI_Type_create_f90_integer(MPI_UNDEFINED, &f90)) == MPI_ERR_ARG);

  /* A block distribution whose block size times the number of processes is less than the
   * number of elements is erroneous (Section 5.1.4): one process with a block of 19 ints
   * cannot hold 20 ints. With MPI_DISTRIBUTE_DFLT_DARG at 19, as in the ABI of MPI-5.0, the
   * block size of 19 was taken for the default and the call succeeded. */
  int gsize = 20, distrib = MPI_DISTRIBUTE_BLOCK, darg = 19, psize = 1;
  MPI_Datatype darray;
  CHECK(error_class(MPI_Type_create_darray(1, 0, 1, &gsize, &distrib, &darg, &psize, MPI_ORDER_C, MPI_INT, &darray)) == MPI_ERR_ARG);

  /* A struct of a REAL16 and a CHARACTER has the extent of the Fortran derived type: 17
   * bytes rounded up to the 16-byte alignment of REAL16. */
  int blens[2] = {1, 1};
  MPI_Aint displs[2] = {0, 16};
  MPI_Datatype types[2] = {MPI_REAL16, MPI_CHARACTER}, s;
  CHECK_MPI(MPI_Type_create_struct(2, blens, displs, types, &s));
  check_bounds(s, 0, 32, 0, 17);
  CHECK_MPI(MPI_Type_free(&s));
}

int main(int argc, char **argv)
{
  int stub = argc > 1 && strcmp(argv[1], "stub") == 0;
  CHECK_MPI(MPI_Init(&argc, &argv));
  CHECK_MPI(MPI_Comm_set_errhandler(MPI_COMM_WORLD, MPI_ERRORS_RETURN));
  CHECK_MPI(MPI_Comm_set_errhandler(MPI_COMM_SELF, MPI_ERRORS_RETURN));
  test_predefined_sizes();
  test_constructors();
  test_large_counts();
  test_dup_and_free();
  test_pack();
  test_external32();
  test_communication();
  test_collectives();
  test_file(stub ? "test_datatype_stub.tmp" : "test_datatype.tmp");
  test_persistent();
  if (stub) test_stub();
  CHECK_MPI(MPI_Finalize());
  printf("test_datatype: all checks passed\n");
  return 0;
}
