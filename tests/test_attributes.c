/* Tests attribute caching on communicators, datatypes and windows (MPI-5.0 Section 7.7).
 *
 * Attributes must be stored per object and per keyval, the copy callbacks must decide which
 * attributes a duplicate receives, and the delete callbacks must run when an attribute is
 * replaced or deleted, or its object is freed. A keyval is valid only for the kind of
 * object it was created for, and stays usable after it is freed while an attribute still
 * uses it. Every check holds for any MPI run with one process. */
#include <mpi.h>
#include <stdint.h>
#include <stdio.h>

#include "check.h"

static int error_class(int err)
{
  int cls = MPI_SUCCESS;
  MPI_Error_class(err, &cls);
  return cls;
}

/* The callbacks record each call here. A delete callback records the attribute value; a
 * copy callback records the value it copied. */
#define MAX_EVENTS 16
static struct {
  char what; /* 'c' for copy, 'd' for delete */
  intptr_t value;
} events[MAX_EVENTS];
static int nevents = 0;

static void record(char what, void *value)
{
  CHECK(nevents < MAX_EVENTS);
  events[nevents].what = what;
  events[nevents].value = (intptr_t)value;
  nevents++;
}

/* extra_state points to an int: the error code that the callback returns. A copy callback
 * that succeeds gives the duplicate the value plus 100. */
static int comm_copy(MPI_Comm comm, int keyval, void *extra_state, void *in, void *out,
                     int *flag)
{
  (void)comm; (void)keyval;
  record('c', in);
  *(void **)out = (void *)((intptr_t)in + 100);
  *flag = 1;
  return *(int *)extra_state;
}

static int comm_delete(MPI_Comm comm, int keyval, void *value, void *extra_state)
{
  (void)comm; (void)keyval;
  record('d', value);
  return *(int *)extra_state;
}

static int type_copy(MPI_Datatype type, int keyval, void *extra_state, void *in, void *out,
                     int *flag)
{
  (void)type; (void)keyval;
  record('c', in);
  *(void **)out = (void *)((intptr_t)in + 100);
  *flag = 1;
  return *(int *)extra_state;
}

static int type_delete(MPI_Datatype type, int keyval, void *value, void *extra_state)
{
  (void)type; (void)keyval;
  record('d', value);
  return *(int *)extra_state;
}

static int win_delete(MPI_Win win, int keyval, void *value, void *extra_state)
{
  (void)win; (void)keyval;
  record('d', value);
  return *(int *)extra_state;
}

static int ok = MPI_SUCCESS;

/* Return the attribute value, or -1 if no attribute is set. */
static intptr_t comm_attr(MPI_Comm comm, int keyval)
{
  void *value = NULL;
  int flag = 0;
  CHECK_MPI(MPI_Comm_get_attr(comm, keyval, &value, &flag));
  return flag ? (intptr_t)value : -1;
}

static intptr_t type_attr(MPI_Datatype type, int keyval)
{
  void *value = NULL;
  int flag = 0;
  CHECK_MPI(MPI_Type_get_attr(type, keyval, &value, &flag));
  return flag ? (intptr_t)value : -1;
}

static intptr_t win_attr(MPI_Win win, int keyval)
{
  void *value = NULL;
  int flag = 0;
  CHECK_MPI(MPI_Win_get_attr(win, keyval, &value, &flag));
  return flag ? (intptr_t)value : -1;
}

static MPI_Win create_win(void)
{
  static char base[8];
  MPI_Win win;
  CHECK_MPI(MPI_Win_create(base, sizeof(base), 1, MPI_INFO_NULL, MPI_COMM_SELF, &win));
  CHECK_MPI(MPI_Win_set_errhandler(win, MPI_ERRORS_RETURN));
  return win;
}

/* Set, replace, read and delete one attribute on each kind of object. */
static void test_set_get_delete(void)
{
  MPI_Comm comm;
  MPI_Datatype type;
  CHECK_MPI(MPI_Comm_dup(MPI_COMM_SELF, &comm));
  CHECK_MPI(MPI_Type_dup(MPI_INT, &type));
  MPI_Win win = create_win();

  int ck, tk, wk;
  CHECK_MPI(MPI_Comm_create_keyval(MPI_COMM_NULL_COPY_FN, comm_delete, &ck, &ok));
  CHECK_MPI(MPI_Type_create_keyval(MPI_TYPE_NULL_COPY_FN, type_delete, &tk, &ok));
  CHECK_MPI(MPI_Win_create_keyval(MPI_WIN_NULL_COPY_FN, win_delete, &wk, &ok));
  CHECK(ck != MPI_KEYVAL_INVALID && tk != MPI_KEYVAL_INVALID && wk != MPI_KEYVAL_INVALID);

  CHECK(comm_attr(comm, ck) == -1);
  CHECK(type_attr(type, tk) == -1);
  CHECK(win_attr(win, wk) == -1);

  nevents = 0;
  CHECK_MPI(MPI_Comm_set_attr(comm, ck, (void *)1));
  CHECK_MPI(MPI_Type_set_attr(type, tk, (void *)2));
  CHECK_MPI(MPI_Win_set_attr(win, wk, (void *)3));
  CHECK(nevents == 0);
  CHECK(comm_attr(comm, ck) == 1);
  CHECK(type_attr(type, tk) == 2);
  CHECK(win_attr(win, wk) == 3);
  /* The attribute belongs to the object, not to the keyval. */
  CHECK(comm_attr(MPI_COMM_SELF, ck) == -1);
  CHECK(type_attr(MPI_INT, tk) == -1);

  /* Replacing a value first deletes the old one. */
  CHECK_MPI(MPI_Comm_set_attr(comm, ck, (void *)11));
  CHECK_MPI(MPI_Type_set_attr(type, tk, (void *)12));
  CHECK_MPI(MPI_Win_set_attr(win, wk, (void *)13));
  CHECK(nevents == 3);
  CHECK(events[0].what == 'd' && events[0].value == 1);
  CHECK(events[1].what == 'd' && events[1].value == 2);
  CHECK(events[2].what == 'd' && events[2].value == 3);
  CHECK(comm_attr(comm, ck) == 11);
  CHECK(type_attr(type, tk) == 12);
  CHECK(win_attr(win, wk) == 13);

  nevents = 0;
  CHECK_MPI(MPI_Comm_delete_attr(comm, ck));
  CHECK_MPI(MPI_Type_delete_attr(type, tk));
  CHECK_MPI(MPI_Win_delete_attr(win, wk));
  CHECK(nevents == 3);
  CHECK(events[0].value == 11 && events[1].value == 12 && events[2].value == 13);
  CHECK(comm_attr(comm, ck) == -1);
  CHECK(type_attr(type, tk) == -1);
  CHECK(win_attr(win, wk) == -1);

  /* Freeing an object without attributes runs no callback. */
  nevents = 0;
  CHECK_MPI(MPI_Comm_free(&comm));
  CHECK_MPI(MPI_Type_free(&type));
  CHECK_MPI(MPI_Win_free(&win));
  CHECK(nevents == 0);
  CHECK_MPI(MPI_Comm_free_keyval(&ck));
  CHECK_MPI(MPI_Type_free_keyval(&tk));
  CHECK_MPI(MPI_Win_free_keyval(&wk));
  CHECK(ck == MPI_KEYVAL_INVALID && tk == MPI_KEYVAL_INVALID && wk == MPI_KEYVAL_INVALID);
}

/* MPI_Comm_dup and MPI_Type_dup copy an attribute only when its copy callback says so. */
static void test_copy_on_dup(void)
{
  int none, value, call;
  CHECK_MPI(MPI_Comm_create_keyval(MPI_COMM_NULL_COPY_FN, MPI_COMM_NULL_DELETE_FN, &none, NULL));
  CHECK_MPI(MPI_Comm_create_keyval(MPI_COMM_DUP_FN, MPI_COMM_NULL_DELETE_FN, &value, NULL));
  CHECK_MPI(MPI_Comm_create_keyval(comm_copy, MPI_COMM_NULL_DELETE_FN, &call, &ok));
  MPI_Comm comm, dup;
  CHECK_MPI(MPI_Comm_dup(MPI_COMM_SELF, &comm));
  CHECK_MPI(MPI_Comm_set_attr(comm, none, (void *)1));
  CHECK_MPI(MPI_Comm_set_attr(comm, value, (void *)2));
  CHECK_MPI(MPI_Comm_set_attr(comm, call, (void *)3));
  nevents = 0;
  CHECK_MPI(MPI_Comm_dup(comm, &dup));
  CHECK(nevents == 1 && events[0].what == 'c' && events[0].value == 3);
  CHECK(comm_attr(dup, none) == -1);
  CHECK(comm_attr(dup, value) == 2);
  CHECK(comm_attr(dup, call) == 103);
  CHECK(comm_attr(comm, call) == 3);
  /* Communicators made by other functions start without attributes. */
  MPI_Comm split;
  CHECK_MPI(MPI_Comm_split(comm, 0, 0, &split));
  CHECK(comm_attr(split, value) == -1);
  CHECK_MPI(MPI_Comm_free(&split));
  /* MPI_Comm_idup copies like MPI_Comm_dup. Its request is active, even if the duplicate
   * is complete, until a wait or test completes it (Section 7.4.2). */
  MPI_Comm idup;
  MPI_Request req = MPI_REQUEST_NULL;
  CHECK_MPI(MPI_Comm_idup(comm, &idup, &req));
  CHECK(req != MPI_REQUEST_NULL);
  CHECK_MPI(MPI_Wait(&req, MPI_STATUS_IGNORE));
  CHECK(req == MPI_REQUEST_NULL);
  CHECK(comm_attr(idup, value) == 2 && comm_attr(idup, none) == -1);
  CHECK_MPI(MPI_Comm_free(&idup));
  CHECK_MPI(MPI_Comm_idup_with_info(comm, MPI_INFO_NULL, &idup, &req));
  CHECK(req != MPI_REQUEST_NULL);
  CHECK_MPI(MPI_Wait(&req, MPI_STATUS_IGNORE));
  CHECK(comm_attr(idup, value) == 2);
  CHECK_MPI(MPI_Comm_free(&idup));
  CHECK_MPI(MPI_Comm_free(&dup));
  CHECK_MPI(MPI_Comm_free(&comm));
  CHECK_MPI(MPI_Comm_free_keyval(&none));
  CHECK_MPI(MPI_Comm_free_keyval(&value));
  CHECK_MPI(MPI_Comm_free_keyval(&call));

  CHECK_MPI(MPI_Type_create_keyval(MPI_TYPE_NULL_COPY_FN, MPI_TYPE_NULL_DELETE_FN, &none, NULL));
  CHECK_MPI(MPI_Type_create_keyval(MPI_TYPE_DUP_FN, MPI_TYPE_NULL_DELETE_FN, &value, NULL));
  CHECK_MPI(MPI_Type_create_keyval(type_copy, MPI_TYPE_NULL_DELETE_FN, &call, &ok));
  MPI_Datatype type, tdup;
  CHECK_MPI(MPI_Type_dup(MPI_DOUBLE, &type));
  CHECK_MPI(MPI_Type_set_attr(type, none, (void *)1));
  CHECK_MPI(MPI_Type_set_attr(type, value, (void *)2));
  CHECK_MPI(MPI_Type_set_attr(type, call, (void *)3));
  nevents = 0;
  CHECK_MPI(MPI_Type_dup(type, &tdup));
  CHECK(nevents == 1 && events[0].what == 'c' && events[0].value == 3);
  CHECK(type_attr(tdup, none) == -1);
  CHECK(type_attr(tdup, value) == 2);
  CHECK(type_attr(tdup, call) == 103);
  CHECK_MPI(MPI_Type_free(&tdup));
  CHECK_MPI(MPI_Type_free(&type));
  CHECK_MPI(MPI_Type_free_keyval(&none));
  CHECK_MPI(MPI_Type_free_keyval(&value));
  CHECK_MPI(MPI_Type_free_keyval(&call));
}

/* Freeing an object runs the delete callback of every attribute it holds. */
static void test_free_deletes(void)
{
  int k1, k2;
  CHECK_MPI(MPI_Comm_create_keyval(MPI_COMM_NULL_COPY_FN, comm_delete, &k1, &ok));
  CHECK_MPI(MPI_Comm_create_keyval(MPI_COMM_NULL_COPY_FN, comm_delete, &k2, &ok));
  MPI_Comm comm;
  CHECK_MPI(MPI_Comm_dup(MPI_COMM_SELF, &comm));
  CHECK_MPI(MPI_Comm_set_attr(comm, k1, (void *)1));
  CHECK_MPI(MPI_Comm_set_attr(comm, k2, (void *)2));
  nevents = 0;
  CHECK_MPI(MPI_Comm_free(&comm));
  CHECK(comm == MPI_COMM_NULL);
  /* The order of the calls is not specified. */
  CHECK(nevents == 2 && events[0].value + events[1].value == 3);
  CHECK_MPI(MPI_Comm_free_keyval(&k1));
  CHECK_MPI(MPI_Comm_free_keyval(&k2));

  CHECK_MPI(MPI_Type_create_keyval(MPI_TYPE_NULL_COPY_FN, type_delete, &k1, &ok));
  MPI_Datatype type;
  CHECK_MPI(MPI_Type_contiguous(2, MPI_INT, &type));
  CHECK_MPI(MPI_Type_set_attr(type, k1, (void *)5));
  nevents = 0;
  CHECK_MPI(MPI_Type_free(&type));
  CHECK(nevents == 1 && events[0].value == 5);
  CHECK_MPI(MPI_Type_free_keyval(&k1));

  CHECK_MPI(MPI_Win_create_keyval(MPI_WIN_NULL_COPY_FN, win_delete, &k1, &ok));
  MPI_Win win = create_win();
  CHECK_MPI(MPI_Win_set_attr(win, k1, (void *)6));
  nevents = 0;
  CHECK_MPI(MPI_Win_free(&win));
  CHECK(nevents == 1 && events[0].value == 6);
  CHECK_MPI(MPI_Win_free_keyval(&k1));
}

/* A keyval freed while an attribute uses it stays valid for that attribute, and its
 * delete callback still runs. */
static void test_free_keyval_in_use(void)
{
  int key, copy;
  CHECK_MPI(MPI_Comm_create_keyval(MPI_COMM_NULL_COPY_FN, comm_delete, &key, &ok));
  copy = key;
  MPI_Comm comm;
  CHECK_MPI(MPI_Comm_dup(MPI_COMM_SELF, &comm));
  CHECK_MPI(MPI_Comm_set_attr(comm, key, (void *)7));
  CHECK_MPI(MPI_Comm_free_keyval(&key));
  CHECK(key == MPI_KEYVAL_INVALID);
  CHECK(comm_attr(comm, copy) == 7);
  nevents = 0;
  CHECK_MPI(MPI_Comm_free(&comm));
  CHECK(nevents == 1 && events[0].value == 7);

  /* Without attributes, the keyval is freed at once, so a new keyval may reuse it. A second
   * MPI_Comm_free_keyval of a copy is erroneous. */
  CHECK_MPI(MPI_Comm_create_keyval(MPI_COMM_NULL_COPY_FN, MPI_COMM_NULL_DELETE_FN, &key, NULL));
  copy = key;
  CHECK_MPI(MPI_Comm_free_keyval(&key));
  CHECK(MPI_Comm_free_keyval(&copy) != MPI_SUCCESS);
}

/* A keyval is valid only for the kind of object it was created for. */
static void test_invalid_keyvals(void)
{
  int ck, tk;
  CHECK_MPI(MPI_Comm_create_keyval(MPI_COMM_NULL_COPY_FN, MPI_COMM_NULL_DELETE_FN, &ck, NULL));
  CHECK_MPI(MPI_Type_create_keyval(MPI_TYPE_NULL_COPY_FN, MPI_TYPE_NULL_DELETE_FN, &tk, NULL));
  void *value;
  int flag;
  CHECK(error_class(MPI_Comm_set_attr(MPI_COMM_SELF, tk, NULL)) == MPI_ERR_KEYVAL);
  CHECK(error_class(MPI_Comm_get_attr(MPI_COMM_SELF, tk, &value, &flag)) == MPI_ERR_KEYVAL);
  CHECK(error_class(MPI_Comm_delete_attr(MPI_COMM_SELF, tk)) == MPI_ERR_KEYVAL);
  CHECK(error_class(MPI_Type_set_attr(MPI_INT, ck, NULL)) == MPI_ERR_KEYVAL);
  CHECK(error_class(MPI_Type_free_keyval(&ck)) == MPI_ERR_KEYVAL);
  CHECK(error_class(MPI_Comm_free_keyval(&tk)) == MPI_ERR_KEYVAL);

  CHECK(error_class(MPI_Comm_set_attr(MPI_COMM_SELF, MPI_KEYVAL_INVALID, NULL)) == MPI_ERR_KEYVAL);
  CHECK(error_class(MPI_Comm_get_attr(MPI_COMM_SELF, MPI_KEYVAL_INVALID, &value, &flag)) ==
        MPI_ERR_KEYVAL);
  CHECK(error_class(MPI_Type_get_attr(MPI_INT, MPI_KEYVAL_INVALID, &value, &flag)) ==
        MPI_ERR_KEYVAL);

  /* Predefined keyvals can be read but not set or freed. */
  CHECK(comm_attr(MPI_COMM_WORLD, MPI_TAG_UB) >= 0);
  CHECK(MPI_Comm_set_attr(MPI_COMM_WORLD, MPI_TAG_UB, NULL) != MPI_SUCCESS);
  int tag_ub = MPI_TAG_UB;
  CHECK(MPI_Comm_free_keyval(&tag_ub) != MPI_SUCCESS);

  CHECK_MPI(MPI_Comm_free_keyval(&ck));
  CHECK_MPI(MPI_Type_free_keyval(&tk));
}

/* An error from a callback is the error of the call that ran it. */
static void test_callback_errors(void)
{
  int status = MPI_ERR_OTHER;
  int key;
  CHECK_MPI(MPI_Comm_create_keyval(comm_copy, comm_delete, &key, &status));
  MPI_Comm comm, dup;
  CHECK_MPI(MPI_Comm_dup(MPI_COMM_SELF, &comm));
  CHECK_MPI(MPI_Comm_set_attr(comm, key, (void *)8));

  CHECK(error_class(MPI_Comm_dup(comm, &dup)) == MPI_ERR_OTHER);
  /* A failed delete leaves the attribute, and a failed free leaves the communicator. */
  CHECK(error_class(MPI_Comm_delete_attr(comm, key)) == MPI_ERR_OTHER);
  CHECK(comm_attr(comm, key) == 8);
  CHECK(error_class(MPI_Comm_set_attr(comm, key, (void *)9)) == MPI_ERR_OTHER);
  CHECK(comm_attr(comm, key) == 8);
  CHECK(error_class(MPI_Comm_free(&comm)) == MPI_ERR_OTHER);
  CHECK(comm != MPI_COMM_NULL);
  CHECK(comm_attr(comm, key) == 8);
  status = MPI_SUCCESS;
  CHECK_MPI(MPI_Comm_free(&comm));
  CHECK_MPI(MPI_Comm_free_keyval(&key));

  status = MPI_ERR_OTHER;
  CHECK_MPI(MPI_Type_create_keyval(type_copy, type_delete, &key, &status));
  MPI_Datatype type, tdup;
  CHECK_MPI(MPI_Type_dup(MPI_INT, &type));
  CHECK_MPI(MPI_Type_set_attr(type, key, (void *)8));
  CHECK(error_class(MPI_Type_dup(type, &tdup)) == MPI_ERR_OTHER);
  CHECK(error_class(MPI_Type_free(&type)) == MPI_ERR_OTHER);
  CHECK(type != MPI_DATATYPE_NULL);
  CHECK(type_attr(type, key) == 8);
  status = MPI_SUCCESS;
  CHECK_MPI(MPI_Type_free(&type));
  CHECK_MPI(MPI_Type_free_keyval(&key));
}

static void test_null_handles(void)
{
  int key;
  CHECK_MPI(MPI_Comm_create_keyval(MPI_COMM_NULL_COPY_FN, MPI_COMM_NULL_DELETE_FN, &key, NULL));
  void *value;
  int flag;
  CHECK(error_class(MPI_Comm_get_attr(MPI_COMM_NULL, key, &value, &flag)) == MPI_ERR_COMM);
  CHECK(error_class(MPI_Comm_set_attr(MPI_COMM_NULL, key, NULL)) == MPI_ERR_COMM);
  CHECK(error_class(MPI_Comm_delete_attr(MPI_COMM_NULL, key)) == MPI_ERR_COMM);
  CHECK_MPI(MPI_Comm_free_keyval(&key));

  CHECK_MPI(MPI_Type_create_keyval(MPI_TYPE_NULL_COPY_FN, MPI_TYPE_NULL_DELETE_FN, &key, NULL));
  CHECK(error_class(MPI_Type_get_attr(MPI_DATATYPE_NULL, key, &value, &flag)) == MPI_ERR_TYPE);
  CHECK(error_class(MPI_Type_set_attr(MPI_DATATYPE_NULL, key, NULL)) == MPI_ERR_TYPE);
  CHECK(error_class(MPI_Type_delete_attr(MPI_DATATYPE_NULL, key)) == MPI_ERR_TYPE);
  CHECK_MPI(MPI_Type_free_keyval(&key));

  CHECK_MPI(MPI_Win_create_keyval(MPI_WIN_NULL_COPY_FN, MPI_WIN_NULL_DELETE_FN, &key, NULL));
  CHECK(error_class(MPI_Win_get_attr(MPI_WIN_NULL, key, &value, &flag)) == MPI_ERR_WIN);
  CHECK(error_class(MPI_Win_set_attr(MPI_WIN_NULL, key, NULL)) == MPI_ERR_WIN);
  CHECK(error_class(MPI_Win_delete_attr(MPI_WIN_NULL, key)) == MPI_ERR_WIN);
  CHECK_MPI(MPI_Win_free_keyval(&key));
}

/* MPI_Finalize deletes the attributes of MPI_COMM_SELF, the most recently set first, before
 * MPI_Finalized returns true (MPI-5.0 Section 11.2.4). */
static int finalized_in_callback = -1;
static int self_delete(MPI_Comm comm, int keyval, void *value, void *extra_state)
{
  (void)comm; (void)keyval; (void)extra_state;
  record('d', value);
  MPI_Finalized(&finalized_in_callback);
  return MPI_SUCCESS;
}

static void set_self_attributes(void)
{
  int k1, k2;
  CHECK_MPI(MPI_Comm_create_keyval(MPI_COMM_NULL_COPY_FN, self_delete, &k1, NULL));
  CHECK_MPI(MPI_Comm_create_keyval(MPI_COMM_NULL_COPY_FN, self_delete, &k2, NULL));
  CHECK_MPI(MPI_Comm_set_attr(MPI_COMM_SELF, k2, (void *)1));
  CHECK_MPI(MPI_Comm_set_attr(MPI_COMM_SELF, k1, (void *)2));
  /* The attributes keep the keyvals alive until MPI_Finalize deletes them. */
  CHECK_MPI(MPI_Comm_free_keyval(&k1));
  CHECK_MPI(MPI_Comm_free_keyval(&k2));
  nevents = 0;
}

int main(int argc, char **argv)
{
  CHECK_MPI(MPI_Init(&argc, &argv));
  CHECK_MPI(MPI_Comm_set_errhandler(MPI_COMM_WORLD, MPI_ERRORS_RETURN));
  CHECK_MPI(MPI_Comm_set_errhandler(MPI_COMM_SELF, MPI_ERRORS_RETURN));
  test_set_get_delete();
  test_copy_on_dup();
  test_free_deletes();
  test_free_keyval_in_use();
  test_invalid_keyvals();
  test_callback_errors();
  test_null_handles();
  set_self_attributes();
  CHECK_MPI(MPI_Finalize());
  CHECK(nevents == 2 && events[0].value == 2 && events[1].value == 1);
  CHECK(finalized_in_callback == 0);
  printf("attribute tests passed\n");
  return 0;
}
