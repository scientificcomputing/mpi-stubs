/* Tests info objects, object names, and the functions that return or read info objects.
 *
 * Info objects must keep every (key, value) pair they are given (MPI-5.0 Chapter 10), and
 * names set on communicators, datatypes and windows must be returned by the matching
 * get_name function (MPI-5.0 Section 7.8). The test also covers the *_get_info functions,
 * MPI_Abi_get_info, MPI_Session_get_pset_info, and the guided communicator splits, which
 * read their info argument. Every check holds for any MPI run with one process. */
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

/* Return 1 if key is set in info to value. */
static int has_value(MPI_Info info, const char *key, const char *value)
{
  char buf[MPI_MAX_INFO_VAL + 1];
  int buflen = (int)sizeof(buf), flag = 0;
  CHECK_MPI(MPI_Info_get_string(info, key, &buflen, buf, &flag));
  return flag && strcmp(buf, value) == 0;
}

static void test_info_set_get_delete(void)
{
  MPI_Info info;
  CHECK_MPI(MPI_Info_create(&info));
  CHECK(info != MPI_INFO_NULL);
  int nkeys = -1;
  CHECK_MPI(MPI_Info_get_nkeys(info, &nkeys));
  CHECK(nkeys == 0);

  CHECK_MPI(MPI_Info_set(info, "alpha", "1"));
  CHECK_MPI(MPI_Info_set(info, "beta", "two"));
  CHECK_MPI(MPI_Info_set(info, "alpha", "one")); /* replaces the value */
  CHECK_MPI(MPI_Info_get_nkeys(info, &nkeys));
  CHECK(nkeys == 2);
  CHECK(has_value(info, "alpha", "one"));
  CHECK(has_value(info, "beta", "two"));

  /* The keys 0 .. nkeys-1 are the two keys, in some order. */
  char key0[MPI_MAX_INFO_KEY], key1[MPI_MAX_INFO_KEY];
  CHECK_MPI(MPI_Info_get_nthkey(info, 0, key0));
  CHECK_MPI(MPI_Info_get_nthkey(info, 1, key1));
  CHECK((strcmp(key0, "alpha") == 0 && strcmp(key1, "beta") == 0) ||
        (strcmp(key0, "beta") == 0 && strcmp(key1, "alpha") == 0));

  CHECK_MPI(MPI_Info_delete(info, "alpha"));
  CHECK_MPI(MPI_Info_get_nkeys(info, &nkeys));
  CHECK(nkeys == 1);
  char value[8] = "unset";
  int buflen = (int)sizeof(value), flag = 1;
  CHECK_MPI(MPI_Info_get_string(info, "alpha", &buflen, value, &flag));
  CHECK(!flag);
  CHECK(strcmp(value, "unset") == 0); /* not touched */

  /* Deleting a key that is not set is an error of class MPI_ERR_INFO_NOKEY. */
  CHECK(error_class(MPI_Info_delete(info, "alpha")) == MPI_ERR_INFO_NOKEY);

  CHECK_MPI(MPI_Info_free(&info));
  CHECK(info == MPI_INFO_NULL);
}

static void test_info_get_string_buflen(void)
{
  MPI_Info info;
  CHECK_MPI(MPI_Info_create(&info));
  CHECK_MPI(MPI_Info_set(info, "key", "value"));

  /* With buflen 0, the call returns the size needed, including the null terminator. */
  int buflen = 0, flag = 0;
  CHECK_MPI(MPI_Info_get_string(info, "key", &buflen, NULL, &flag));
  CHECK(flag);
  CHECK(buflen == 6);

  /* A buffer that is too small gets a truncated, null-terminated value. */
  char small[4];
  buflen = (int)sizeof(small);
  CHECK_MPI(MPI_Info_get_string(info, "key", &buflen, small, &flag));
  CHECK(flag);
  CHECK(strcmp(small, "val") == 0);
  CHECK(buflen == 6);

  /* The deprecated MPI_Info_get and MPI_Info_get_valuelen count no null terminator. */
  int valuelen = -1;
  CHECK_MPI(MPI_Info_get_valuelen(info, "key", &valuelen, &flag));
  CHECK(flag);
  CHECK(valuelen == 5);
  valuelen = 42;
  CHECK_MPI(MPI_Info_get_valuelen(info, "other", &valuelen, &flag));
  CHECK(!flag);
  CHECK(valuelen == 42); /* not touched */
  char got[4];
  CHECK_MPI(MPI_Info_get(info, "key", 3, got, &flag));
  CHECK(flag);
  CHECK(strcmp(got, "val") == 0);

  CHECK_MPI(MPI_Info_free(&info));
}

static void test_info_limits(void)
{
  MPI_Info info;
  CHECK_MPI(MPI_Info_create(&info));

  /* Keys hold at most MPI_MAX_INFO_KEY - 1 characters, values MPI_MAX_INFO_VAL. */
  static char key[MPI_MAX_INFO_KEY + 1], value[MPI_MAX_INFO_VAL + 2];
  memset(key, 'k', MPI_MAX_INFO_KEY - 1);
  key[MPI_MAX_INFO_KEY - 1] = '\0';
  CHECK_MPI(MPI_Info_set(info, key, "v"));
  key[MPI_MAX_INFO_KEY - 1] = 'k';
  key[MPI_MAX_INFO_KEY] = '\0';
  CHECK(error_class(MPI_Info_set(info, key, "v")) == MPI_ERR_INFO_KEY);

  memset(value, 'v', MPI_MAX_INFO_VAL);
  value[MPI_MAX_INFO_VAL] = '\0';
  CHECK_MPI(MPI_Info_set(info, "long", value));
  value[MPI_MAX_INFO_VAL] = 'v';
  value[MPI_MAX_INFO_VAL + 1] = '\0';
  CHECK(error_class(MPI_Info_set(info, "toolong", value)) == MPI_ERR_INFO_VALUE);

  /* An index outside 0 .. nkeys-1 is an error. */
  char nth[MPI_MAX_INFO_KEY];
  CHECK(MPI_Info_get_nthkey(info, 2, nth) != MPI_SUCCESS);

  CHECK_MPI(MPI_Info_free(&info));
}

static void test_info_dup(void)
{
  MPI_Info info, dup;
  CHECK_MPI(MPI_Info_create(&info));
  CHECK_MPI(MPI_Info_set(info, "a", "1"));
  CHECK_MPI(MPI_Info_dup(info, &dup));
  CHECK(dup != info);
  CHECK(has_value(dup, "a", "1"));

  /* The copy is independent of the original. */
  CHECK_MPI(MPI_Info_set(dup, "b", "2"));
  int nkeys = -1;
  CHECK_MPI(MPI_Info_get_nkeys(info, &nkeys));
  CHECK(nkeys == 1);
  CHECK_MPI(MPI_Info_free(&info));
  CHECK(has_value(dup, "a", "1"));
  CHECK_MPI(MPI_Info_free(&dup));

  /* MPI_INFO_ENV can be read and duplicated; which keys it holds is up to the library. */
  CHECK_MPI(MPI_Info_get_nkeys(MPI_INFO_ENV, &nkeys));
  CHECK(nkeys >= 0);
  CHECK_MPI(MPI_Info_dup(MPI_INFO_ENV, &dup));
  int dup_nkeys = -1;
  CHECK_MPI(MPI_Info_get_nkeys(dup, &dup_nkeys));
  CHECK(dup_nkeys == nkeys);
  CHECK_MPI(MPI_Info_free(&dup));
}

static void test_info_null(void)
{
  int nkeys = 0;
  CHECK(error_class(MPI_Info_get_nkeys(MPI_INFO_NULL, &nkeys)) == MPI_ERR_INFO);
  CHECK(error_class(MPI_Info_set(MPI_INFO_NULL, "k", "v")) == MPI_ERR_INFO);
  MPI_Info null = MPI_INFO_NULL;
  CHECK(error_class(MPI_Info_free(&null)) == MPI_ERR_INFO);
}

/* Each *_get_info function returns a new info object that the caller frees. */
static void test_get_info(void)
{
  MPI_Info info = MPI_INFO_NULL;
  CHECK_MPI(MPI_Comm_get_info(MPI_COMM_WORLD, &info));
  CHECK(info != MPI_INFO_NULL);
  CHECK_MPI(MPI_Info_free(&info));

  char buf[8];
  MPI_Win win;
  CHECK_MPI(MPI_Win_create(buf, sizeof(buf), 1, MPI_INFO_NULL, MPI_COMM_SELF, &win));
  CHECK_MPI(MPI_Win_get_info(win, &info));
  CHECK(info != MPI_INFO_NULL);
  CHECK_MPI(MPI_Info_free(&info));
  CHECK_MPI(MPI_Win_free(&win));

  MPI_Session session;
  CHECK_MPI(MPI_Session_init(MPI_INFO_NULL, MPI_ERRORS_RETURN, &session));
  CHECK_MPI(MPI_Session_get_info(session, &info));
  CHECK(info != MPI_INFO_NULL);
  CHECK_MPI(MPI_Info_free(&info));

  /* The two process sets every MPI provides each report their size in "mpi_size". */
  int world_size = 0;
  CHECK_MPI(MPI_Comm_size(MPI_COMM_WORLD, &world_size));
  char size[16];
  snprintf(size, sizeof(size), "%d", world_size);
  CHECK_MPI(MPI_Session_get_pset_info(session, "mpi://WORLD", &info));
  CHECK(has_value(info, "mpi_size", size));
  CHECK_MPI(MPI_Info_free(&info));
  CHECK_MPI(MPI_Session_get_pset_info(session, "mpi://SELF", &info));
  CHECK(has_value(info, "mpi_size", "1"));
  CHECK_MPI(MPI_Info_free(&info));
  CHECK_MPI(MPI_Session_finalize(&session));

#ifdef MPI_ABI_VERSION
  /* MPI-5.0 Section 20.3: the sizes of the integer types the ABI leaves to the platform. */
  CHECK_MPI(MPI_Abi_get_info(&info));
  snprintf(size, sizeof(size), "%d", (int)sizeof(MPI_Aint));
  CHECK(has_value(info, "mpi_aint_size", size));
  snprintf(size, sizeof(size), "%d", (int)sizeof(MPI_Count));
  CHECK(has_value(info, "mpi_count_size", size));
  snprintf(size, sizeof(size), "%d", (int)sizeof(MPI_Offset));
  CHECK(has_value(info, "mpi_offset_size", size));
  CHECK_MPI(MPI_Info_free(&info));
#endif
}

static void test_split_type(void)
{
  MPI_Comm comm = MPI_COMM_NULL;
  MPI_Info info;
  CHECK_MPI(MPI_Info_create(&info));

  /* A guided split without a recognized "mpi_hw_resource_type" gives MPI_COMM_NULL. */
  CHECK_MPI(MPI_Comm_split_type(MPI_COMM_SELF, MPI_COMM_TYPE_HW_GUIDED, 0, MPI_INFO_NULL, &comm));
  CHECK(comm == MPI_COMM_NULL);
  CHECK_MPI(MPI_Info_set(info, "mpi_hw_resource_type", "no-such-resource"));
  CHECK_MPI(MPI_Comm_split_type(MPI_COMM_SELF, MPI_COMM_TYPE_HW_GUIDED, 0, info, &comm));
  CHECK(comm == MPI_COMM_NULL);

  /* The reserved value "mpi_shared_memory" splits as MPI_COMM_TYPE_SHARED does. */
  CHECK_MPI(MPI_Info_set(info, "mpi_hw_resource_type", "mpi_shared_memory"));
  CHECK_MPI(MPI_Comm_split_type(MPI_COMM_SELF, MPI_COMM_TYPE_HW_GUIDED, 0, info, &comm));
  CHECK(comm != MPI_COMM_NULL);
  int size = 0;
  CHECK_MPI(MPI_Comm_size(comm, &size));
  CHECK(size == 1);
  CHECK_MPI(MPI_Comm_free(&comm));
  CHECK(has_value(info, "mpi_hw_resource_type", "mpi_shared_memory"));

  /* An unguided split must give a strict subset, and one process has none. */
  CHECK_MPI(MPI_Comm_split_type(MPI_COMM_SELF, MPI_COMM_TYPE_HW_UNGUIDED, 0, info, &comm));
  CHECK(comm == MPI_COMM_NULL);

  CHECK_MPI(MPI_Info_free(&info));
}

static void check_comm_name(MPI_Comm comm, const char *expected)
{
  char name[MPI_MAX_OBJECT_NAME];
  int len = -1;
  CHECK_MPI(MPI_Comm_get_name(comm, name, &len));
  CHECK(strcmp(name, expected) == 0);
  CHECK(len == (int)strlen(expected));
}

static void test_names(void)
{
  /* The predefined communicators and datatypes are named after their handles. */
  check_comm_name(MPI_COMM_WORLD, "MPI_COMM_WORLD");
  check_comm_name(MPI_COMM_SELF, "MPI_COMM_SELF");
  char name[MPI_MAX_OBJECT_NAME];
  int len = 0;
  CHECK_MPI(MPI_Type_get_name(MPI_INT, name, &len));
  CHECK(strcmp(name, "MPI_INT") == 0);
  CHECK_MPI(MPI_Type_get_name(MPI_WCHAR, name, &len));
  CHECK(strcmp(name, "MPI_WCHAR") == 0);

  /* A new object has an empty name until one is set. Trailing spaces are dropped. */
  MPI_Comm comm;
  CHECK_MPI(MPI_Comm_dup(MPI_COMM_SELF, &comm));
  check_comm_name(comm, "");
  CHECK_MPI(MPI_Comm_set_name(comm, "solver  "));
  check_comm_name(comm, "solver");
  CHECK_MPI(MPI_Comm_free(&comm));

  /* A name longer than MPI_MAX_OBJECT_NAME - 1 characters is truncated. */
  char longname[MPI_MAX_OBJECT_NAME + 10];
  memset(longname, 'n', sizeof(longname) - 1);
  longname[sizeof(longname) - 1] = '\0';
  CHECK_MPI(MPI_Comm_set_name(MPI_COMM_WORLD, longname));
  CHECK_MPI(MPI_Comm_get_name(MPI_COMM_WORLD, name, &len));
  CHECK(len == MPI_MAX_OBJECT_NAME - 1);
  CHECK(strncmp(name, longname, MPI_MAX_OBJECT_NAME - 1) == 0);
  CHECK_MPI(MPI_Comm_set_name(MPI_COMM_WORLD, "MPI_COMM_WORLD"));

  MPI_Datatype type;
  CHECK_MPI(MPI_Type_contiguous(2, MPI_INT, &type));
  CHECK_MPI(MPI_Type_get_name(type, name, &len));
  CHECK(len == 0);
  CHECK_MPI(MPI_Type_set_name(type, "pair"));
  CHECK_MPI(MPI_Type_get_name(type, name, &len));
  CHECK(strcmp(name, "pair") == 0);
  CHECK_MPI(MPI_Type_free(&type));

  char buf[8];
  MPI_Win win;
  CHECK_MPI(MPI_Win_create(buf, sizeof(buf), 1, MPI_INFO_NULL, MPI_COMM_SELF, &win));
  CHECK_MPI(MPI_Win_get_name(win, name, &len));
  CHECK(len == 0);
  CHECK_MPI(MPI_Win_set_name(win, "halo"));
  CHECK_MPI(MPI_Win_get_name(win, name, &len));
  CHECK(strcmp(name, "halo") == 0);
  CHECK_MPI(MPI_Win_free(&win));
}

/* A name belongs to its object: a communicator created after another is freed does not
 * inherit the old name, even if the library reuses the handle. The stub hands out its
 * 61440 communicator ids in turn, so the loop runs long enough to reuse every one. */
static void test_name_not_inherited(void)
{
  for (int i = 0; i < 70000; i++) {
    MPI_Comm comm;
    CHECK_MPI(MPI_Comm_dup(MPI_COMM_SELF, &comm));
    check_comm_name(comm, "");
    CHECK_MPI(MPI_Comm_set_name(comm, "old"));
    CHECK_MPI(MPI_Comm_free(&comm));
  }
}

int main(int argc, char **argv)
{
  CHECK_MPI(MPI_Init(&argc, &argv));
  CHECK_MPI(MPI_Comm_set_errhandler(MPI_COMM_WORLD, MPI_ERRORS_RETURN));
  CHECK_MPI(MPI_Comm_set_errhandler(MPI_COMM_SELF, MPI_ERRORS_RETURN));
  test_info_set_get_delete();
  test_info_get_string_buflen();
  test_info_limits();
  test_info_dup();
  test_info_null();
  test_get_info();
  test_split_type();
  test_names();
  test_name_not_inherited();
  CHECK_MPI(MPI_Finalize());
  printf("info and name tests passed\n");
  return 0;
}
