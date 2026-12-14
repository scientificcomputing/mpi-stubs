/* Tests file I/O (MPI-5.0 Chapter 14) with one process.
 *
 * The test checks the file properties, the default view, reads and writes through the
 * individual and the shared file pointer and at explicit offsets, views with an etype and
 * with filetypes that leave gaps, seeking, nonblocking and split collective accesses, reads
 * past the end of the file, MPI_MODE_APPEND, MPI_MODE_DELETE_ON_CLOSE, the size functions
 * and MPI_Register_datarep.
 *
 * Every check holds for any MPI run with one process, except those run with the argument
 * "stub", which check the stub's error classes and its answers to erroneous calls. The two
 * modes may run at the same time, so each uses its own files. */
#include <mpi.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "check.h"

static int error_class(int err)
{
  int cls = MPI_SUCCESS;
  MPI_Error_class(err, &cls);
  return cls;
}

static char path[256], path2[256];

static MPI_File open_file(int amode)
{
  MPI_File fh;
  CHECK_MPI(MPI_File_open(MPI_COMM_SELF, path, amode, MPI_INFO_NULL, &fh));
  return fh;
}

/* The bytes of the file, read through the default view. */
static MPI_Offset file_bytes(MPI_File fh, char *bytes, int max)
{
  MPI_Offset size = 0;
  CHECK_MPI(MPI_File_get_size(fh, &size));
  CHECK(size <= max);
  MPI_Status status;
  CHECK_MPI(MPI_File_read_at(fh, 0, bytes, (int)size, MPI_BYTE, &status));
  return size;
}

static void test_properties(void)
{
  MPI_File fh = open_file(MPI_MODE_CREATE | MPI_MODE_RDWR);
  int amode = 0, flag = -1;
  CHECK_MPI(MPI_File_get_amode(fh, &amode));
  CHECK(amode == (MPI_MODE_CREATE | MPI_MODE_RDWR));
  CHECK_MPI(MPI_File_get_atomicity(fh, &flag));
  CHECK(flag == 0);
  CHECK_MPI(MPI_File_set_atomicity(fh, 1));
  CHECK_MPI(MPI_File_get_atomicity(fh, &flag));
  CHECK(flag == 1);

  /* The default view: displacement 0, MPI_BYTE, "native". */
  MPI_Offset disp = -1;
  MPI_Datatype etype, filetype;
  char datarep[MPI_MAX_DATAREP_STRING];
  CHECK_MPI(MPI_File_get_view(fh, &disp, &etype, &filetype, datarep));
  CHECK(disp == 0 && etype == MPI_BYTE && filetype == MPI_BYTE && strcmp(datarep, "native") == 0);
  CHECK_MPI(MPI_File_get_byte_offset(fh, 7, &disp));
  CHECK(disp == 7);
  MPI_Aint extent = 0;
  CHECK_MPI(MPI_File_get_type_extent(fh, MPI_DOUBLE, &extent));
  CHECK(extent == sizeof(double));

  /* Preallocation never shrinks the file; MPI_File_set_size does. */
  MPI_Offset size = -1;
  CHECK_MPI(MPI_File_get_size(fh, &size));
  CHECK(size == 0);
  CHECK_MPI(MPI_File_preallocate(fh, 100));
  CHECK_MPI(MPI_File_preallocate(fh, 10));
  CHECK_MPI(MPI_File_get_size(fh, &size));
  CHECK(size == 100);
  CHECK_MPI(MPI_File_set_size(fh, 10));
  CHECK_MPI(MPI_File_get_size(fh, &size));
  CHECK(size == 10);
  CHECK_MPI(MPI_File_sync(fh));

  MPI_Info info;
  CHECK_MPI(MPI_File_get_info(fh, &info));
  CHECK_MPI(MPI_File_set_info(fh, info));
  CHECK_MPI(MPI_Info_free(&info));
  MPI_Group group;
  CHECK_MPI(MPI_File_get_group(fh, &group));
  int gsize = -1;
  CHECK_MPI(MPI_Group_size(group, &gsize));
  CHECK(gsize == 1);
  CHECK_MPI(MPI_Group_free(&group));
  CHECK_MPI(MPI_File_close(&fh));
  CHECK(fh == MPI_FILE_NULL);
  CHECK_MPI(MPI_File_delete(path, MPI_INFO_NULL));
}

/* The individual file pointer moves past the data accessed, and seeking moves it. */
static void test_pointers(void)
{
  MPI_File fh = open_file(MPI_MODE_CREATE | MPI_MODE_RDWR | MPI_MODE_DELETE_ON_CLOSE);
  int v[4] = {1, 2, 3, 4}, w[4] = {0, 0, 0, 0}, count = -1;
  MPI_Status status;
  MPI_Offset pos = -1;
  /* With etype MPI_INT, positions and offsets count ints after the displacement. */
  CHECK_MPI(MPI_File_set_view(fh, 4, MPI_INT, MPI_INT, "native", MPI_INFO_NULL));
  CHECK_MPI(MPI_File_write(fh, v, 3, MPI_INT, &status));
  CHECK_MPI(MPI_Get_count(&status, MPI_INT, &count));
  CHECK(count == 3);
  CHECK_MPI(MPI_File_get_position(fh, &pos));
  CHECK(pos == 3);
  CHECK_MPI(MPI_File_write_at(fh, 5, &v[3], 1, MPI_INT, &status));
  CHECK_MPI(MPI_File_get_position(fh, &pos));
  CHECK(pos == 3);
  MPI_Offset byte = -1;
  CHECK_MPI(MPI_File_get_byte_offset(fh, 5, &byte));
  CHECK(byte == 4 + 5 * (MPI_Offset)sizeof(int));
  MPI_Offset size = -1;
  CHECK_MPI(MPI_File_get_size(fh, &size));
  CHECK(size == 4 + 6 * (MPI_Offset)sizeof(int));

  CHECK_MPI(MPI_File_seek(fh, 1, MPI_SEEK_SET));
  CHECK_MPI(MPI_File_read(fh, w, 2, MPI_INT, &status));
  CHECK(w[0] == 2 && w[1] == 3);
  CHECK_MPI(MPI_File_seek(fh, -3, MPI_SEEK_CUR));
  CHECK_MPI(MPI_File_get_position(fh, &pos));
  CHECK(pos == 0);
  CHECK_MPI(MPI_File_seek(fh, -1, MPI_SEEK_END));
  CHECK_MPI(MPI_File_get_position(fh, &pos));
  CHECK(pos == 5);
  CHECK_MPI(MPI_File_read(fh, w, 1, MPI_INT, &status));
  CHECK(w[0] == 4);

  /* A read past the end of the file returns what is there. */
  CHECK_MPI(MPI_File_read_at(fh, 4, w, 4, MPI_INT, &status));
  CHECK_MPI(MPI_Get_count(&status, MPI_INT, &count));
  CHECK(count == 2 && w[1] == 4);

  /* The shared file pointer is separate from the individual one. */
  CHECK_MPI(MPI_File_seek_shared(fh, 0, MPI_SEEK_SET));
  CHECK_MPI(MPI_File_read_shared(fh, w, 1, MPI_INT, &status));
  CHECK_MPI(MPI_File_read_ordered(fh, &w[1], 1, MPI_INT, &status));
  CHECK(w[0] == 1 && w[1] == 2);
  CHECK_MPI(MPI_File_get_position_shared(fh, &pos));
  CHECK(pos == 2);
  CHECK_MPI(MPI_File_write_shared(fh, &v[3], 1, MPI_INT, &status));
  CHECK_MPI(MPI_File_write_ordered(fh, &v[3], 1, MPI_INT, &status));
  CHECK_MPI(MPI_File_get_position_shared(fh, &pos));
  CHECK(pos == 4);
  CHECK_MPI(MPI_File_read_at(fh, 2, w, 2, MPI_INT, &status));
  CHECK(w[0] == 4 && w[1] == 4);
  CHECK_MPI(MPI_File_get_position(fh, &pos));
  CHECK(pos == 6);

  /* A new view moves both file pointers back to its start. */
  CHECK_MPI(MPI_File_set_view(fh, 0, MPI_BYTE, MPI_BYTE, "native", MPI_INFO_NULL));
  CHECK_MPI(MPI_File_get_position(fh, &pos));
  CHECK(pos == 0);
  CHECK_MPI(MPI_File_get_position_shared(fh, &pos));
  CHECK(pos == 0);
  CHECK_MPI(MPI_File_close(&fh));
  /* MPI_MODE_DELETE_ON_CLOSE removed the file. */
  CHECK(access(path, F_OK) != 0);
}

/* A filetype with gaps: the data go to the bytes its type map covers, copy after copy. */
static void test_views(void)
{
  MPI_File fh = open_file(MPI_MODE_CREATE | MPI_MODE_RDWR | MPI_MODE_DELETE_ON_CLOSE);
  /* Two ints of every three. */
  MPI_Datatype filetype;
  CHECK_MPI(MPI_Type_vector(1, 2, 3, MPI_INT, &filetype));
  CHECK_MPI(MPI_Type_create_resized(filetype, 0, 3 * sizeof(int), &filetype));
  CHECK_MPI(MPI_Type_commit(&filetype));
  int zero[9] = {0}, v[6] = {1, 2, 3, 4, 5, 6}, w[6] = {0};
  MPI_Status status;
  CHECK_MPI(MPI_File_write_at(fh, 0, zero, 9, MPI_INT, &status));
  CHECK_MPI(MPI_File_set_view(fh, 0, MPI_INT, filetype, "native", MPI_INFO_NULL));
  CHECK_MPI(MPI_Type_free(&filetype));
  CHECK_MPI(MPI_File_write(fh, v, 5, MPI_INT, &status));
  MPI_Offset pos = -1, byte = -1;
  CHECK_MPI(MPI_File_get_position(fh, &pos));
  CHECK(pos == 5);
  CHECK_MPI(MPI_File_get_byte_offset(fh, 5, &byte));
  CHECK(byte == 7 * (MPI_Offset)sizeof(int));
  /* The end of the file, 9 ints, holds 6 ints of the view; 7 ints end inside a copy of
   * the filetype and hold 5. */
  CHECK_MPI(MPI_File_seek(fh, 0, MPI_SEEK_END));
  CHECK_MPI(MPI_File_get_position(fh, &pos));
  CHECK(pos == 6);
  CHECK_MPI(MPI_File_set_size(fh, 7 * sizeof(int)));
  CHECK_MPI(MPI_File_seek(fh, 0, MPI_SEEK_END));
  CHECK_MPI(MPI_File_get_position(fh, &pos));
  CHECK(pos == 5);
  CHECK_MPI(MPI_File_set_size(fh, 9 * sizeof(int)));
  CHECK_MPI(MPI_File_read_at(fh, 0, w, 6, MPI_INT, &status));
  CHECK(w[0] == 1 && w[3] == 4 && w[4] == 5 && w[5] == 0);

  /* The view returns a new handle for a derived filetype. */
  MPI_Offset disp = -1;
  MPI_Datatype etype, ftype;
  char datarep[MPI_MAX_DATAREP_STRING];
  CHECK_MPI(MPI_File_get_view(fh, &disp, &etype, &ftype, datarep));
  MPI_Aint lb, extent;
  CHECK_MPI(MPI_Type_get_extent(ftype, &lb, &extent));
  CHECK(etype == MPI_INT && extent == 3 * sizeof(int));
  CHECK_MPI(MPI_Type_free(&ftype));

  char bytes[64];
  CHECK_MPI(MPI_File_set_view(fh, 0, MPI_BYTE, MPI_BYTE, "native", MPI_INFO_NULL));
  CHECK(file_bytes(fh, bytes, sizeof(bytes)) == 9 * sizeof(int));
  int *raw = (int *)bytes;
  CHECK(raw[0] == 1 && raw[1] == 2 && raw[2] == 0 && raw[3] == 3 && raw[4] == 4 && raw[5] == 0 && raw[6] == 5 && raw[7] == 0);

  /* A struct filetype with a displacement: the data of a type with gaps in memory go to
   * the gaps of the file. */
  int blens[2] = {1, 1};
  MPI_Aint disps[2] = {sizeof(int), 3 * sizeof(int)};
  MPI_Datatype types[2] = {MPI_INT, MPI_INT}, st;
  CHECK_MPI(MPI_Type_create_struct(2, blens, disps, types, &st));
  CHECK_MPI(MPI_Type_create_resized(st, 0, 4 * sizeof(int), &st));
  CHECK_MPI(MPI_Type_commit(&st));
  CHECK_MPI(MPI_File_set_view(fh, 2 * sizeof(int), MPI_INT, st, "native", MPI_INFO_NULL));
  MPI_Datatype memtype;
  CHECK_MPI(MPI_Type_vector(3, 1, 2, MPI_INT, &memtype));
  CHECK_MPI(MPI_Type_commit(&memtype));
  int src[6] = {7, -1, 8, -1, 9, -1};
  CHECK_MPI(MPI_File_write_at(fh, 0, src, 1, memtype, &status));
  int dst[6] = {0, -1, 0, -1, 0, -1};
  CHECK_MPI(MPI_File_read_at(fh, 0, dst, 1, memtype, &status));
  CHECK(dst[0] == 7 && dst[1] == -1 && dst[2] == 8 && dst[4] == 9);
  CHECK_MPI(MPI_File_set_view(fh, 0, MPI_BYTE, MPI_BYTE, "native", MPI_INFO_NULL));
  file_bytes(fh, bytes, sizeof(bytes));
  /* The view starts at int 2; its copies cover ints 3 and 5, then 7 and 9. The ints
   * between keep the data written before. */
  CHECK(raw[3] == 7 && raw[5] == 8 && raw[7] == 9);
  CHECK(raw[2] == 0 && raw[4] == 4 && raw[6] == 5);
  CHECK_MPI(MPI_Type_free(&st));
  CHECK_MPI(MPI_Type_free(&memtype));

  /* A filetype whose one int lies 4 bytes into each copy, with copies 4 bytes apart: the
   * view is contiguous but starts 4 bytes after the displacement. */
  int one = 1;
  MPI_Aint four = sizeof(int);
  MPI_Datatype shifted;
  CHECK_MPI(MPI_Type_create_hindexed(1, &one, &four, MPI_INT, &shifted));
  CHECK_MPI(MPI_Type_create_resized(shifted, sizeof(int), sizeof(int), &shifted));
  CHECK_MPI(MPI_Type_commit(&shifted));
  CHECK_MPI(MPI_File_set_size(fh, 5 * sizeof(int)));
  CHECK_MPI(MPI_File_set_view(fh, 0, MPI_INT, shifted, "native", MPI_INFO_NULL));
  CHECK_MPI(MPI_Type_free(&shifted));
  CHECK_MPI(MPI_File_get_byte_offset(fh, 0, &byte));
  CHECK(byte == sizeof(int));
  CHECK_MPI(MPI_File_seek(fh, 0, MPI_SEEK_END));
  CHECK_MPI(MPI_File_get_position(fh, &pos));
  CHECK(pos == 4);
  CHECK_MPI(MPI_File_read_at(fh, 0, w, 2, MPI_INT, &status));
  /* View ints 0 and 1 are file ints 1 and 2. */
  CHECK(w[0] == raw[1] && w[1] == raw[2] && w[0] == 2);
  CHECK_MPI(MPI_File_close(&fh));
}

/* Nonblocking accesses complete with a status, and split collectives return theirs at the
 * end call. */
static void test_nonblocking(void)
{
  MPI_File fh = open_file(MPI_MODE_CREATE | MPI_MODE_RDWR | MPI_MODE_DELETE_ON_CLOSE);
  double v[3] = {1.5, 2.5, 3.5}, w[3] = {0, 0, 0};
  MPI_Request reqs[2];
  MPI_Status statuses[2];
  int count = -1;
  CHECK_MPI(MPI_File_set_view(fh, 0, MPI_DOUBLE, MPI_DOUBLE, "native", MPI_INFO_NULL));
  CHECK_MPI(MPI_File_iwrite(fh, v, 3, MPI_DOUBLE, &reqs[0]));
  CHECK_MPI(MPI_File_iwrite_at(fh, 3, v, 1, MPI_DOUBLE, &reqs[1]));
  CHECK_MPI(MPI_Waitall(2, reqs, statuses));
  CHECK_MPI(MPI_Get_count(&statuses[0], MPI_DOUBLE, &count));
  CHECK(count == 3);
  CHECK_MPI(MPI_File_iread_at(fh, 1, w, 3, MPI_DOUBLE, &reqs[0]));
  CHECK_MPI(MPI_Wait(&reqs[0], &statuses[0]));
  CHECK_MPI(MPI_Get_count(&statuses[0], MPI_DOUBLE, &count));
  CHECK(count == 3 && w[0] == 2.5 && w[2] == 1.5);
  CHECK_MPI(MPI_File_seek_shared(fh, 0, MPI_SEEK_SET));
  CHECK_MPI(MPI_File_iread_shared(fh, w, 2, MPI_DOUBLE, &reqs[0]));
  CHECK_MPI(MPI_Wait(&reqs[0], MPI_STATUS_IGNORE));
  CHECK(w[0] == 1.5 && w[1] == 2.5);
  CHECK_MPI(MPI_File_iread_all(fh, w, 1, MPI_DOUBLE, &reqs[0]));
  CHECK_MPI(MPI_Wait(&reqs[0], MPI_STATUS_IGNORE));

  /* Split collectives. */
  MPI_Status status;
  CHECK_MPI(MPI_File_seek(fh, 0, MPI_SEEK_SET));
  CHECK_MPI(MPI_File_write_all_begin(fh, w, 2, MPI_DOUBLE));
  CHECK_MPI(MPI_File_write_all_end(fh, w, &status));
  CHECK_MPI(MPI_Get_count(&status, MPI_DOUBLE, &count));
  CHECK(count == 2);
  double r[2] = {0, 0};
  CHECK_MPI(MPI_File_read_at_all_begin(fh, 0, r, 2, MPI_DOUBLE));
  CHECK_MPI(MPI_File_read_at_all_end(fh, r, &status));
  CHECK(r[0] == w[0] && r[1] == w[1]);
  CHECK_MPI(MPI_File_seek_shared(fh, 1, MPI_SEEK_SET));
  CHECK_MPI(MPI_File_read_ordered_begin(fh, r, 1, MPI_DOUBLE));
  CHECK_MPI(MPI_File_read_ordered_end(fh, r, &status));
  CHECK(r[0] == w[1]);
  CHECK_MPI(MPI_File_close(&fh));
}

/* MPI_MODE_APPEND starts both file pointers at the end, but an explicit offset still
 * counts from the start. */
static void test_append(void)
{
  MPI_File fh = open_file(MPI_MODE_CREATE | MPI_MODE_WRONLY);
  char abc[3] = {'a', 'b', 'c'};
  MPI_Status status;
  CHECK_MPI(MPI_File_write(fh, abc, 3, MPI_CHAR, &status));
  CHECK_MPI(MPI_File_close(&fh));
  fh = open_file(MPI_MODE_RDWR | MPI_MODE_APPEND);
  MPI_Offset pos = -1;
  CHECK_MPI(MPI_File_get_position(fh, &pos));
  CHECK(pos == 3);
  CHECK_MPI(MPI_File_get_position_shared(fh, &pos));
  CHECK(pos == 3);
  CHECK_MPI(MPI_File_write(fh, "d", 1, MPI_CHAR, &status));
  CHECK_MPI(MPI_File_write_at(fh, 0, "A", 1, MPI_CHAR, &status));
  char bytes[8];
  CHECK(file_bytes(fh, bytes, sizeof(bytes)) == 4);
  CHECK(memcmp(bytes, "Abcd", 4) == 0);
  CHECK_MPI(MPI_File_close(&fh));
  CHECK_MPI(MPI_File_delete(path, MPI_INFO_NULL));
}

/* A registered data representation without conversion functions accesses the data
 * natively; a name can be registered once. */
static int extent_fn(MPI_Datatype datatype, MPI_Aint *extent, void *extra)
{
  MPI_Aint lb;
  return MPI_Type_get_extent(datatype, &lb, extent);
}

static void test_datarep(void)
{
  char name[64];
  snprintf(name, sizeof(name), "%s-datarep", path);
  CHECK_MPI(MPI_Register_datarep(name, MPI_CONVERSION_FN_NULL, MPI_CONVERSION_FN_NULL, extent_fn, NULL));
  CHECK(error_class(MPI_Register_datarep(name, MPI_CONVERSION_FN_NULL, MPI_CONVERSION_FN_NULL, extent_fn, NULL)) == MPI_ERR_DUP_DATAREP);
  MPI_File fh = open_file(MPI_MODE_CREATE | MPI_MODE_RDWR | MPI_MODE_DELETE_ON_CLOSE);
  CHECK_MPI(MPI_File_set_view(fh, 0, MPI_INT, MPI_INT, name, MPI_INFO_NULL));
  int v = 42, w = 0;
  MPI_Status status;
  CHECK_MPI(MPI_File_write_at(fh, 0, &v, 1, MPI_INT, &status));
  CHECK_MPI(MPI_File_read_at(fh, 0, &w, 1, MPI_INT, &status));
  CHECK(w == 42);
  char datarep[MPI_MAX_DATAREP_STRING];
  MPI_Offset disp;
  MPI_Datatype etype, ftype;
  CHECK_MPI(MPI_File_get_view(fh, &disp, &etype, &ftype, datarep));
  CHECK(strcmp(datarep, name) == 0);
  CHECK_MPI(MPI_File_close(&fh));
}

/* Opening fails for a missing file without MPI_MODE_CREATE and for an existing file with
 * MPI_MODE_EXCL; a read-only file cannot be written and a write-only file cannot be read. */
static void test_errors(int stub)
{
  MPI_File fh;
  int err = MPI_File_open(MPI_COMM_SELF, path2, MPI_MODE_RDONLY, MPI_INFO_NULL, &fh);
  CHECK(err != MPI_SUCCESS);
  if (stub)
    CHECK(error_class(err) == MPI_ERR_NO_SUCH_FILE);
  fh = open_file(MPI_MODE_CREATE | MPI_MODE_WRONLY);
  int v = 1;
  MPI_Status status;
  err = MPI_File_read_at(fh, 0, &v, 1, MPI_INT, &status);
  CHECK(err != MPI_SUCCESS);
  if (stub)
    CHECK(error_class(err) == MPI_ERR_ACCESS);
  CHECK_MPI(MPI_File_close(&fh));
  err = MPI_File_open(MPI_COMM_SELF, path, MPI_MODE_CREATE | MPI_MODE_EXCL | MPI_MODE_WRONLY, MPI_INFO_NULL, &fh);
  CHECK(err != MPI_SUCCESS);
  if (stub)
    CHECK(error_class(err) == MPI_ERR_FILE_EXISTS);
  fh = open_file(MPI_MODE_RDONLY | MPI_MODE_DELETE_ON_CLOSE);
  err = MPI_File_write_at(fh, 0, &v, 1, MPI_INT, &status);
  CHECK(err != MPI_SUCCESS);
  if (stub)
    CHECK(error_class(err) == MPI_ERR_READ_ONLY);
  CHECK_MPI(MPI_File_close(&fh));
  err = MPI_File_delete(path, MPI_INFO_NULL);
  CHECK(err != MPI_SUCCESS);
  if (stub)
    CHECK(error_class(err) == MPI_ERR_NO_SUCH_FILE);
}

static void test_stub(void)
{
  MPI_File fh;
  /* Invalid access modes. */
  CHECK(error_class(MPI_File_open(MPI_COMM_SELF, path, MPI_MODE_RDONLY | MPI_MODE_CREATE, MPI_INFO_NULL, &fh)) == MPI_ERR_AMODE);
  CHECK(error_class(MPI_File_open(MPI_COMM_SELF, path, MPI_MODE_RDWR | MPI_MODE_WRONLY, MPI_INFO_NULL, &fh)) == MPI_ERR_AMODE);
  CHECK(error_class(MPI_File_open(MPI_COMM_SELF, path, MPI_MODE_CREATE, MPI_INFO_NULL, &fh)) == MPI_ERR_AMODE);
  CHECK(error_class(MPI_File_open(MPI_COMM_SELF, path, MPI_MODE_RDWR | MPI_MODE_SEQUENTIAL, MPI_INFO_NULL, &fh)) == MPI_ERR_AMODE);
  CHECK(error_class(MPI_File_open(MPI_COMM_NULL, path, MPI_MODE_RDWR, MPI_INFO_NULL, &fh)) == MPI_ERR_COMM);

  fh = open_file(MPI_MODE_CREATE | MPI_MODE_RDWR | MPI_MODE_DELETE_ON_CLOSE);
  /* Views: the filetype must consist of etypes, with nondecreasing displacements. */
  MPI_Datatype three, backwards;
  CHECK_MPI(MPI_Type_contiguous(3, MPI_BYTE, &three));
  CHECK_MPI(MPI_Type_commit(&three));
  CHECK(error_class(MPI_File_set_view(fh, 0, MPI_INT, three, "native", MPI_INFO_NULL)) == MPI_ERR_TYPE);
  int blens[2] = {1, 1}, disps[2] = {4, 0};
  CHECK_MPI(MPI_Type_indexed(2, blens, disps, MPI_INT, &backwards));
  CHECK_MPI(MPI_Type_commit(&backwards));
  CHECK(error_class(MPI_File_set_view(fh, 0, MPI_INT, backwards, "native", MPI_INFO_NULL)) == MPI_ERR_TYPE);
  CHECK(error_class(MPI_File_set_view(fh, -2, MPI_INT, MPI_INT, "native", MPI_INFO_NULL)) == MPI_ERR_ARG);
  CHECK(error_class(MPI_File_set_view(fh, MPI_DISPLACEMENT_CURRENT, MPI_INT, MPI_INT, "native", MPI_INFO_NULL)) == MPI_ERR_ARG);
  CHECK(error_class(MPI_File_set_view(fh, 0, MPI_DATATYPE_NULL, MPI_INT, "native", MPI_INFO_NULL)) == MPI_ERR_TYPE);
  /* The stub stores data natively only. */
  CHECK(error_class(MPI_File_set_view(fh, 0, MPI_INT, MPI_INT, "external32", MPI_INFO_NULL)) == MPI_ERR_UNSUPPORTED_DATAREP);
  CHECK(error_class(MPI_File_set_view(fh, 0, MPI_INT, MPI_INT, "no-such-datarep", MPI_INFO_NULL)) == MPI_ERR_UNSUPPORTED_DATAREP);
  CHECK_MPI(MPI_File_set_view(fh, 0, MPI_INT, MPI_INT, "internal", MPI_INFO_NULL));
  CHECK_MPI(MPI_Type_free(&three));
  CHECK_MPI(MPI_Type_free(&backwards));

  /* Seeking before the start, an unknown whence, negative offsets and sizes. */
  CHECK(error_class(MPI_File_seek(fh, -1, MPI_SEEK_SET)) == MPI_ERR_ARG);
  CHECK(error_class(MPI_File_seek(fh, 0, 12345)) == MPI_ERR_ARG);
  CHECK(error_class(MPI_File_seek_shared(fh, -1, MPI_SEEK_CUR)) == MPI_ERR_ARG);
  int v[2] = {0, 0};
  MPI_Status status;
  CHECK(error_class(MPI_File_read_at(fh, -1, v, 1, MPI_INT, &status)) == MPI_ERR_ARG);
  CHECK(error_class(MPI_File_read_at(fh, 0, v, -1, MPI_INT, &status)) == MPI_ERR_COUNT);
  CHECK(error_class(MPI_File_write(fh, v, 1, MPI_DATATYPE_NULL, &status)) == MPI_ERR_TYPE);
  CHECK(error_class(MPI_File_set_size(fh, -1)) == MPI_ERR_ARG);
  CHECK(error_class(MPI_File_preallocate(fh, -1)) == MPI_ERR_ARG);
  MPI_Offset byte;
  CHECK(error_class(MPI_File_get_byte_offset(fh, -1, &byte)) == MPI_ERR_ARG);
  MPI_Request req;
  /* Without a request, a nonblocking read fails before it reads: the pointer stays. */
  CHECK_MPI(MPI_File_write_at(fh, 0, v, 2, MPI_INT, &status));
  CHECK_MPI(MPI_File_seek(fh, 0, MPI_SEEK_SET));
  CHECK(error_class(MPI_File_iread(fh, v, 1, MPI_INT, NULL)) == MPI_ERR_ARG);
  MPI_Offset before = -1;
  CHECK_MPI(MPI_File_get_position(fh, &before));
  CHECK(before == 0);
  CHECK(error_class(MPI_File_iwrite_at(fh, -1, v, 1, MPI_INT, &req)) == MPI_ERR_ARG);

  /* One split collective at a time; the end call must match the begin call. */
  CHECK(error_class(MPI_File_read_all_end(fh, v, &status)) == MPI_ERR_OTHER);
  CHECK_MPI(MPI_File_write_all_begin(fh, v, 2, MPI_INT));
  CHECK(error_class(MPI_File_write_at_all_begin(fh, 0, v, 2, MPI_INT)) == MPI_ERR_OTHER);
  CHECK(error_class(MPI_File_write_at_all_end(fh, v, &status)) == MPI_ERR_OTHER);
  CHECK(error_class(MPI_File_write_all_end(fh, &v[1], &status)) == MPI_ERR_OTHER);
  CHECK_MPI(MPI_File_write_all_end(fh, v, &status));
  CHECK(error_class(MPI_File_write_all_end(fh, v, &status)) == MPI_ERR_OTHER);

  /* A closed file is not a file any more. */
  MPI_File closed = fh;
  CHECK_MPI(MPI_File_close(&fh));
  int amode;
  CHECK(error_class(MPI_File_get_amode(closed, &amode)) == MPI_ERR_FILE);
  CHECK(error_class(MPI_File_read(closed, v, 1, MPI_INT, &status)) == MPI_ERR_FILE);
  CHECK(error_class(MPI_File_close(&closed)) == MPI_ERR_FILE);

  /* With MPI_MODE_SEQUENTIAL, only the shared file pointer exists, and
   * MPI_DISPLACEMENT_CURRENT is its position. */
  fh = open_file(MPI_MODE_CREATE | MPI_MODE_WRONLY | MPI_MODE_SEQUENTIAL | MPI_MODE_DELETE_ON_CLOSE);
  CHECK(error_class(MPI_File_write_at(fh, 0, v, 1, MPI_INT, &status)) == MPI_ERR_UNSUPPORTED_OPERATION);
  CHECK(error_class(MPI_File_write(fh, v, 1, MPI_INT, &status)) == MPI_ERR_UNSUPPORTED_OPERATION);
  CHECK(error_class(MPI_File_seek(fh, 0, MPI_SEEK_SET)) == MPI_ERR_UNSUPPORTED_OPERATION);
  MPI_Offset pos;
  CHECK(error_class(MPI_File_get_position(fh, &pos)) == MPI_ERR_UNSUPPORTED_OPERATION);
  CHECK_MPI(MPI_File_write_shared(fh, v, 2, MPI_INT, &status));
  CHECK_MPI(MPI_File_set_view(fh, MPI_DISPLACEMENT_CURRENT, MPI_INT, MPI_INT, "native", MPI_INFO_NULL));
  MPI_Offset disp;
  MPI_Datatype etype, ftype;
  char datarep[MPI_MAX_DATAREP_STRING];
  CHECK_MPI(MPI_File_get_view(fh, &disp, &etype, &ftype, datarep));
  CHECK(disp == 2 * sizeof(int));
  CHECK_MPI(MPI_File_close(&fh));

  /* A data representation with conversion functions is not supported. */
  char name[64];
  snprintf(name, sizeof(name), "%s-converting", path);
  CHECK_MPI(MPI_Register_datarep(name, (MPI_Datarep_conversion_function *)extent_fn, MPI_CONVERSION_FN_NULL, extent_fn, NULL));
  CHECK(error_class(MPI_Register_datarep("native", MPI_CONVERSION_FN_NULL, MPI_CONVERSION_FN_NULL, extent_fn, NULL)) == MPI_ERR_DUP_DATAREP);
  fh = open_file(MPI_MODE_CREATE | MPI_MODE_RDWR | MPI_MODE_DELETE_ON_CLOSE);
  CHECK(error_class(MPI_File_set_view(fh, 0, MPI_INT, MPI_INT, name, MPI_INFO_NULL)) == MPI_ERR_UNSUPPORTED_DATAREP);
  CHECK_MPI(MPI_File_close(&fh));
}

int main(int argc, char **argv)
{
  int stub = argc > 1 && strcmp(argv[1], "stub") == 0;
  snprintf(path, sizeof(path), "test_file_io_%s.dat", stub ? "stub" : "portable");
  snprintf(path2, sizeof(path2), "test_file_io_%s.missing", stub ? "stub" : "portable");
  /* A failed earlier run may have left its files behind. */
  remove(path);
  remove(path2);
  CHECK_MPI(MPI_Init(&argc, &argv));
  CHECK_MPI(MPI_File_set_errhandler(MPI_FILE_NULL, MPI_ERRORS_RETURN));
  test_properties();
  test_pointers();
  test_views();
  test_nonblocking();
  test_append();
  test_datarep();
  test_errors(stub);
  if (stub)
    test_stub();
  CHECK_MPI(MPI_Finalize());
  printf("test_file_io: all checks passed\n");
  return 0;
}
