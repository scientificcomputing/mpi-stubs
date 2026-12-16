/* Properties of the MPI-5 ABI that a program relies on (MPI-5.0 Chapter 21):
 *
 * 1. MPI_Abi_get_version and MPI_Get_version report the versions of mpi.h.
 * 2. MPI_Status is eight ints, with MPI_SOURCE, MPI_TAG and MPI_ERROR first.
 * 3. Every predefined handle in mpi.h has a value below 1024, and every handle the library creates
 *    has a value of 1024 or more, so the two kinds cannot be confused.
 * 4. MPI_<Handle>_toint and MPI_<Handle>_fromint round-trip predefined, null and created handles,
 *    and a created handle still works after the round trip.
 *
 * test_abi_handles.h lists every predefined handle of mpi.h; CMake generates it from the header,
 * so a new constant is tested without changing this file. With the argument "stub", the test
 * also checks that the stub's MPI_<Handle>_toint returns the value of a predefined constant
 * itself, which another MPI need not do.
 */
#include <mpi.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "check.h"

_Static_assert(sizeof(MPI_Status) == 8 * sizeof(int), "MPI_Status is eight ints");
_Static_assert(offsetof(MPI_Status, MPI_SOURCE) == 0, "MPI_SOURCE comes first");
_Static_assert(offsetof(MPI_Status, MPI_TAG) == sizeof(int), "MPI_TAG comes second");
_Static_assert(offsetof(MPI_Status, MPI_ERROR) == 2 * sizeof(int), "MPI_ERROR comes third");

/* The conversion functions of a handle's type; MPI_Datatype's are MPI_Type_toint and _fromint. */
#define TOINT(h) _Generic((h),                                                                  \
    MPI_Comm: MPI_Comm_toint, MPI_Datatype: MPI_Type_toint, MPI_Errhandler: MPI_Errhandler_toint, \
    MPI_File: MPI_File_toint, MPI_Group: MPI_Group_toint, MPI_Info: MPI_Info_toint,             \
    MPI_Message: MPI_Message_toint, MPI_Op: MPI_Op_toint, MPI_Request: MPI_Request_toint,       \
    MPI_Session: MPI_Session_toint, MPI_Win: MPI_Win_toint)(h)
#define FROMINT(h, i) _Generic((h),                                                             \
    MPI_Comm: MPI_Comm_fromint, MPI_Datatype: MPI_Type_fromint,                                 \
    MPI_Errhandler: MPI_Errhandler_fromint, MPI_File: MPI_File_fromint,                         \
    MPI_Group: MPI_Group_fromint, MPI_Info: MPI_Info_fromint, MPI_Message: MPI_Message_fromint, \
    MPI_Op: MPI_Op_fromint, MPI_Request: MPI_Request_fromint, MPI_Session: MPI_Session_fromint, \
    MPI_Win: MPI_Win_fromint)(i)
#define VALUE(h) ((uintptr_t)(h))

static void check_versions(void)
{
  int major = -1, minor = -1;
  CHECK_MPI(MPI_Abi_get_version(&major, &minor));
  CHECK(major == MPI_ABI_VERSION && minor == MPI_ABI_SUBVERSION);
  CHECK_MPI(MPI_Get_version(&major, &minor));
  CHECK(major == MPI_VERSION && minor == MPI_SUBVERSION);
}

static void check_status(void)
{
  MPI_Status status;
  memset(&status, 0, sizeof status);
  int *words = (int *)&status;
  status.MPI_SOURCE = 11;
  status.MPI_TAG = 12;
  status.MPI_ERROR = 13;
  CHECK(words[0] == 11 && words[1] == 12 && words[2] == 13);
}

/* Each predefined handle: below 1024, and round-tripped by its conversion functions. With stub,
 * also: its integer is the value of the constant. Failures name the constant. */
static void check_predefined_handle(const char *name, uintptr_t value, int round_trips, int as_int,
                                    int stub)
{
  int ok = 1;
  if (value >= 1024) {
    fprintf(stderr, "%s: value %#lx is not below 1024\n", name, (unsigned long)value);
    ok = 0;
  }
  if (!round_trips) {
    fprintf(stderr, "%s: fromint(toint(%s)) is not %s\n", name, name, name);
    ok = 0;
  }
  if (stub && as_int != (int)value) {
    fprintf(stderr, "%s: toint gives %d, not %d\n", name, as_int, (int)value);
    ok = 0;
  }
  CHECK(ok);
}

static int check_predefined(int stub)
{
  int count = 0;
#define ABI_HANDLE(name)                                                                     \
  check_predefined_handle(#name, VALUE(name), FROMINT(name, TOINT(name)) == (name), TOINT(name), \
                          stub);                                                             \
  count++;
#include "test_abi_handles.h"
#undef ABI_HANDLE
  return count;
}

/* A created handle: 1024 or more, round-tripped, and still usable afterwards. */
#define CHECK_CREATED(h)                         \
  do {                                           \
    CHECK(VALUE(h) >= 1024);                     \
    CHECK(FROMINT(h, TOINT(h)) == (h));          \
  } while (0)

static void reduce_nothing(void *in, void *inout, int *len, MPI_Datatype *type)
{
  (void)in; (void)inout; (void)len; (void)type;
}

static void ignore_error(MPI_Comm *comm, int *code, ...)
{
  (void)comm; (void)code;
}

static void check_created(void)
{
  MPI_Comm comm;
  CHECK_MPI(MPI_Comm_dup(MPI_COMM_WORLD, &comm));
  CHECK_CREATED(comm);
  int size = 0;
  CHECK_MPI(MPI_Comm_size(MPI_Comm_fromint(MPI_Comm_toint(comm)), &size));
  CHECK(size == 1);

  MPI_Group group;
  CHECK_MPI(MPI_Comm_group(comm, &group));
  CHECK_CREATED(group);

  MPI_Datatype type;
  CHECK_MPI(MPI_Type_contiguous(3, MPI_INT, &type));
  CHECK_CREATED(type);
  CHECK_MPI(MPI_Type_size(MPI_Type_fromint(MPI_Type_toint(type)), &size));
  CHECK(size == 3 * (int)sizeof(int));

  MPI_Op op;
  CHECK_MPI(MPI_Op_create(reduce_nothing, 1, &op));
  CHECK_CREATED(op);

  MPI_Info info;
  CHECK_MPI(MPI_Info_create(&info));
  CHECK_CREATED(info);
  CHECK_MPI(MPI_Info_set(MPI_Info_fromint(MPI_Info_toint(info)), "key", "value"));
  int nkeys = 0;
  CHECK_MPI(MPI_Info_get_nkeys(info, &nkeys));
  CHECK(nkeys == 1);

  MPI_Errhandler errhandler;
  CHECK_MPI(MPI_Comm_create_errhandler(ignore_error, &errhandler));
  CHECK_CREATED(errhandler);

  /* A pending receive and a persistent request, then the matching send completes the first
   * through the round-tripped handle. */
  int in = 0, out = 42, in2 = 0;
  MPI_Request request, persistent;
  CHECK_MPI(MPI_Irecv(&in, 1, MPI_INT, 0, 5, comm, &request));
  CHECK_CREATED(request);
  CHECK_MPI(MPI_Recv_init(&in2, 1, MPI_INT, 0, 6, comm, &persistent));
  CHECK_CREATED(persistent);
  CHECK_MPI(MPI_Send(&out, 1, MPI_INT, 0, 5, comm));
  MPI_Request back = MPI_Request_fromint(MPI_Request_toint(request));
  CHECK_MPI(MPI_Wait(&back, MPI_STATUS_IGNORE));
  CHECK(in == 42 && back == MPI_REQUEST_NULL);
  CHECK_MPI(MPI_Request_free(&persistent));

  MPI_Request grequest;
  CHECK_MPI(MPI_Grequest_start(NULL, NULL, NULL, NULL, &grequest));
  CHECK_CREATED(grequest);
  CHECK_MPI(MPI_Grequest_complete(grequest));
  CHECK_MPI(MPI_Wait(&grequest, MPI_STATUS_IGNORE));

  /* A matched message from MPI_Mprobe. */
  CHECK_MPI(MPI_Send(&out, 1, MPI_INT, 0, 7, comm));
  MPI_Message message;
  CHECK_MPI(MPI_Mprobe(0, 7, comm, &message, MPI_STATUS_IGNORE));
  CHECK_CREATED(message);
  message = MPI_Message_fromint(MPI_Message_toint(message));
  CHECK_MPI(MPI_Mrecv(&in, 1, MPI_INT, &message, MPI_STATUS_IGNORE));
  CHECK(message == MPI_MESSAGE_NULL);

  int word = 0;
  MPI_Win win;
  CHECK_MPI(MPI_Win_create(&word, sizeof word, 1, MPI_INFO_NULL, comm, &win));
  CHECK_CREATED(win);

  char path[64];
  snprintf(path, sizeof path, "test_abi_%ld.dat", (long)VALUE(comm));
  MPI_File file;
  CHECK_MPI(MPI_File_open(MPI_COMM_SELF, path,
                          MPI_MODE_CREATE | MPI_MODE_RDWR | MPI_MODE_DELETE_ON_CLOSE,
                          MPI_INFO_NULL, &file));
  CHECK_CREATED(file);

  MPI_Session session;
  CHECK_MPI(MPI_Session_init(MPI_INFO_NULL, MPI_ERRORS_RETURN, &session));
  CHECK_CREATED(session);

  CHECK_MPI(MPI_Session_finalize(&session));
  CHECK_MPI(MPI_File_close(&file));
  CHECK_MPI(MPI_Win_free(&win));
  CHECK_MPI(MPI_Errhandler_free(&errhandler));
  CHECK_MPI(MPI_Info_free(&info));
  CHECK_MPI(MPI_Op_free(&op));
  CHECK_MPI(MPI_Type_free(&type));
  CHECK_MPI(MPI_Group_free(&group));
  CHECK_MPI(MPI_Comm_free(&comm));
}

int main(int argc, char **argv)
{
  int stub = argc > 1 && strcmp(argv[1], "stub") == 0;
  CHECK_MPI(MPI_Init(&argc, &argv));
  check_versions();
  check_status();
  int count = check_predefined(stub);
  CHECK(count > 100);
  check_created();
  CHECK_MPI(MPI_Finalize());
  printf("test_abi: all checks passed, %d predefined handles\n", count);
  return 0;
}
