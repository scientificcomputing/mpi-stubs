/* Tests error handling (MPI-5.0 Chapter 9): the predefined error classes and their strings,
 * the error classes, codes and strings a user adds and removes, the attribute
 * MPI_LASTUSEDCODE, and error handlers on communicators, windows, files and sessions. It
 * also tests the process sets of a session, which name the groups a session can build
 * communicators from.
 *
 * Every check holds for any MPI run with one process, except those run with the argument
 * "stub", which check the stub's answers to erroneous calls. With the argument "fatal", the
 * test calls MPI_ERRORS_ARE_FATAL, which must end the process. With "fatal_user", it does so
 * with a user error class, whose value is a multiple of 256 in the stub; the exit status
 * must still not be 0. */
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

static int last_used_code(void)
{
  int *value = NULL, flag = 0;
  CHECK_MPI(MPI_Comm_get_attr(MPI_COMM_WORLD, MPI_LASTUSEDCODE, &value, &flag));
  CHECK(flag && value);
  return *value;
}

static const char *error_string(int code)
{
  static char s[MPI_MAX_ERROR_STRING];
  int len = -1;
  CHECK_MPI(MPI_Error_string(code, s, &len));
  CHECK(len == (int)strlen(s));
  return s;
}

/* Every predefined error class is its own class and has a string. */
static void test_predefined_classes(void)
{
  for (int c = MPI_SUCCESS; c <= MPI_ERR_ABI; c++) {
    int cls = -1;
    CHECK_MPI(MPI_Error_class(c, &cls));
    CHECK(cls == c);
    CHECK(strlen(error_string(c)) > 0);
  }
}

/* User error classes, codes and strings (Section 9.5.1). */
static void test_user_errors(void)
{
  CHECK(last_used_code() >= MPI_ERR_LASTCODE);
  int cls, code1, code2;
  CHECK_MPI(MPI_Add_error_class(&cls));
  CHECK(cls > MPI_ERR_LASTCODE);
  CHECK(last_used_code() >= cls);
  CHECK_MPI(MPI_Add_error_code(cls, &code1));
  CHECK_MPI(MPI_Add_error_code(cls, &code2));
  CHECK(code1 > MPI_ERR_LASTCODE && code2 > MPI_ERR_LASTCODE);
  CHECK(code1 != code2 && code1 != cls && code2 != cls);
  CHECK(error_class(cls) == cls);
  CHECK(error_class(code1) == cls && error_class(code2) == cls);

  /* A code without a string has the empty string. */
  CHECK(strcmp(error_string(code1), "") == 0);
  CHECK_MPI(MPI_Add_error_string(cls, "a user class"));
  CHECK_MPI(MPI_Add_error_string(code1, "a user code"));
  CHECK(strcmp(error_string(cls), "a user class") == 0);
  CHECK(strcmp(error_string(code1), "a user code") == 0);
  CHECK_MPI(MPI_Add_error_string(code1, "a new string"));
  CHECK(strcmp(error_string(code1), "a new string") == 0);

  /* A user code can be added to a predefined class. */
  int code3;
  CHECK_MPI(MPI_Add_error_code(MPI_ERR_ARG, &code3));
  CHECK(error_class(code3) == MPI_ERR_ARG);

  /* Removing goes in the reverse order: strings, then codes, then the class. */
  CHECK_MPI(MPI_Remove_error_string(code1));
  CHECK(strcmp(error_string(code1), "") == 0);
  CHECK_MPI(MPI_Remove_error_code(code1));
  CHECK_MPI(MPI_Remove_error_code(code2));
  CHECK_MPI(MPI_Remove_error_code(code3));
  CHECK_MPI(MPI_Remove_error_string(cls));
  CHECK_MPI(MPI_Remove_error_class(cls));
}

/* The function each user error handler calls records its arguments. */
static int num_calls;
static int last_code;
static MPI_Comm last_comm;
static MPI_Win last_win;
static MPI_File last_file;
static MPI_Session last_session;

static void comm_handler(MPI_Comm *comm, int *code, ...)
{
  num_calls++;
  last_comm = *comm;
  last_code = *code;
}
static void win_handler(MPI_Win *win, int *code, ...)
{
  num_calls++;
  last_win = *win;
  last_code = *code;
}
static void file_handler(MPI_File *file, int *code, ...)
{
  num_calls++;
  last_file = *file;
  last_code = *code;
}
static void session_handler(MPI_Session *session, int *code, ...)
{
  num_calls++;
  last_session = *session;
  last_code = *code;
}

static MPI_Errhandler comm_errhandler(MPI_Comm comm)
{
  MPI_Errhandler e = MPI_ERRHANDLER_NULL;
  CHECK_MPI(MPI_Comm_get_errhandler(comm, &e));
  /* Getting a handler gives a reference, which the caller frees (Section 9.3). */
  MPI_Errhandler copy = e;
  CHECK_MPI(MPI_Errhandler_free(&copy));
  CHECK(copy == MPI_ERRHANDLER_NULL);
  return e;
}

/* Error handlers on communicators (Section 9.3.1). */
static void test_comm_errhandlers(void)
{
  /* The predefined communicators start with MPI_ERRORS_ARE_FATAL. */
  CHECK(comm_errhandler(MPI_COMM_SELF) == MPI_ERRORS_ARE_FATAL);
  CHECK_MPI(MPI_Comm_set_errhandler(MPI_COMM_SELF, MPI_ERRORS_RETURN));
  CHECK(comm_errhandler(MPI_COMM_SELF) == MPI_ERRORS_RETURN);
  CHECK_MPI(MPI_Comm_call_errhandler(MPI_COMM_SELF, MPI_ERR_OTHER));

  MPI_Errhandler e;
  CHECK_MPI(MPI_Comm_create_errhandler(comm_handler, &e));
  CHECK(e != MPI_ERRHANDLER_NULL);
  MPI_Comm comm;
  CHECK_MPI(MPI_Comm_dup(MPI_COMM_WORLD, &comm));
  CHECK(comm_errhandler(comm) == MPI_ERRORS_RETURN);
  CHECK_MPI(MPI_Comm_set_errhandler(comm, e));
  CHECK(comm_errhandler(comm) == e);

  num_calls = 0;
  CHECK_MPI(MPI_Comm_call_errhandler(comm, MPI_ERR_OTHER));
  CHECK(num_calls == 1 && last_comm == comm && last_code == MPI_ERR_OTHER);

  /* A handler stays in use after MPI_Errhandler_free while an object has it. */
  MPI_Errhandler freed = e;
  CHECK_MPI(MPI_Errhandler_free(&freed));
  CHECK(freed == MPI_ERRHANDLER_NULL);
  CHECK_MPI(MPI_Comm_call_errhandler(comm, MPI_ERR_ARG));
  CHECK(num_calls == 2 && last_code == MPI_ERR_ARG);

  /* New communicators inherit the handler of the communicator they come from. */
  MPI_Comm dup, split, cart;
  MPI_Group group;
  CHECK_MPI(MPI_Comm_dup(comm, &dup));
  CHECK(comm_errhandler(dup) == e);
  CHECK_MPI(MPI_Comm_split(comm, 0, 0, &split));
  CHECK(comm_errhandler(split) == e);
  int dims[1] = {1}, periods[1] = {0};
  CHECK_MPI(MPI_Cart_create(comm, 1, dims, periods, 0, &cart));
  CHECK(comm_errhandler(cart) == e);
  CHECK_MPI(MPI_Comm_group(comm, &group));
  MPI_Comm created;
  CHECK_MPI(MPI_Comm_create(comm, group, &created));
  CHECK(comm_errhandler(created) == e);
  CHECK_MPI(MPI_Group_free(&group));

  /* Changing the handler of comm does not change those of the communicators made from it. */
  CHECK_MPI(MPI_Comm_set_errhandler(comm, MPI_ERRORS_RETURN));
  CHECK(comm_errhandler(dup) == e);
  num_calls = 0;
  CHECK_MPI(MPI_Comm_call_errhandler(dup, MPI_ERR_COMM));
  CHECK(num_calls == 1 && last_comm == dup && last_code == MPI_ERR_COMM);
  CHECK_MPI(MPI_Comm_call_errhandler(comm, MPI_ERR_COMM));
  CHECK(num_calls == 1);

  MPI_Comm *comms[] = {&created, &cart, &split, &dup, &comm};
  for (size_t i = 0; i < sizeof(comms) / sizeof(comms[0]); i++) {
    CHECK_MPI(MPI_Comm_free(comms[i]));
    CHECK(*comms[i] == MPI_COMM_NULL);
  }

  /* A communicator that reuses a freed one's handle has the handler of its own parent. */
  CHECK_MPI(MPI_Comm_dup(MPI_COMM_WORLD, &comm));
  CHECK(comm_errhandler(comm) == MPI_ERRORS_RETURN);
  CHECK_MPI(MPI_Comm_free(&comm));
}

/* Error handlers on windows (Section 9.3.2): a new window has MPI_ERRORS_ARE_FATAL. */
static void test_win_errhandlers(void)
{
  int base[4];
  MPI_Win win;
  CHECK_MPI(MPI_Win_create(base, sizeof(base), sizeof(int), MPI_INFO_NULL, MPI_COMM_WORLD, &win));
  MPI_Errhandler e = MPI_ERRHANDLER_NULL;
  CHECK_MPI(MPI_Win_get_errhandler(win, &e));
  CHECK(e == MPI_ERRORS_ARE_FATAL);
  CHECK_MPI(MPI_Errhandler_free(&e));

  CHECK_MPI(MPI_Win_create_errhandler(win_handler, &e));
  CHECK_MPI(MPI_Win_set_errhandler(win, e));
  CHECK_MPI(MPI_Errhandler_free(&e));
  num_calls = 0;
  CHECK_MPI(MPI_Win_call_errhandler(win, MPI_ERR_WIN));
  CHECK(num_calls == 1 && last_win == win && last_code == MPI_ERR_WIN);

  CHECK_MPI(MPI_Win_set_errhandler(win, MPI_ERRORS_RETURN));
  CHECK_MPI(MPI_Win_call_errhandler(win, MPI_ERR_WIN));
  CHECK(num_calls == 1);
  CHECK_MPI(MPI_Win_free(&win));
  CHECK(win == MPI_WIN_NULL);
}

/* Error handlers on files (Section 9.3.3). A new file gets the handler of MPI_FILE_NULL,
 * which is MPI_ERRORS_RETURN until the user changes it (Section 14.7). */
static void test_file_errhandlers(const char *path)
{
  MPI_Errhandler e = MPI_ERRHANDLER_NULL;
  CHECK_MPI(MPI_File_get_errhandler(MPI_FILE_NULL, &e));
  CHECK(e == MPI_ERRORS_RETURN);
  CHECK_MPI(MPI_Errhandler_free(&e));

  CHECK_MPI(MPI_File_create_errhandler(file_handler, &e));
  CHECK_MPI(MPI_File_set_errhandler(MPI_FILE_NULL, e));
  MPI_File fh;
  CHECK_MPI(MPI_File_open(MPI_COMM_WORLD, path, MPI_MODE_CREATE | MPI_MODE_RDWR, MPI_INFO_NULL, &fh));
  MPI_Errhandler got = MPI_ERRHANDLER_NULL;
  CHECK_MPI(MPI_File_get_errhandler(fh, &got));
  CHECK(got == e);
  CHECK_MPI(MPI_Errhandler_free(&got));
  num_calls = 0;
  CHECK_MPI(MPI_File_call_errhandler(fh, MPI_ERR_IO));
  CHECK(num_calls == 1 && last_file == fh && last_code == MPI_ERR_IO);

  /* The default applies when a file is opened, not later. */
  /* The group of a file is the group of its communicator. */
  MPI_Group fgroup, cgroup;
  int cmp = MPI_UNEQUAL;
  CHECK_MPI(MPI_File_get_group(fh, &fgroup));
  CHECK_MPI(MPI_Comm_group(MPI_COMM_WORLD, &cgroup));
  CHECK_MPI(MPI_Group_compare(fgroup, cgroup, &cmp));
  CHECK(cmp == MPI_IDENT);
  CHECK_MPI(MPI_Group_free(&fgroup));
  CHECK_MPI(MPI_Group_free(&cgroup));

  CHECK_MPI(MPI_File_set_errhandler(MPI_FILE_NULL, MPI_ERRORS_RETURN));
  CHECK_MPI(MPI_File_call_errhandler(fh, MPI_ERR_IO));
  CHECK(num_calls == 2);
  CHECK_MPI(MPI_Errhandler_free(&e));
  CHECK_MPI(MPI_File_close(&fh));
  CHECK(fh == MPI_FILE_NULL);

  CHECK_MPI(MPI_File_open(MPI_COMM_WORLD, path, MPI_MODE_RDWR, MPI_INFO_NULL, &fh));
  CHECK_MPI(MPI_File_get_errhandler(fh, &got));
  CHECK(got == MPI_ERRORS_RETURN);
  CHECK_MPI(MPI_Errhandler_free(&got));
  CHECK_MPI(MPI_File_close(&fh));
  MPI_File_delete(path, MPI_INFO_NULL);
}

/* Sessions (Chapter 11): the handler given to MPI_Session_init, and the process sets
 * "mpi://WORLD" and "mpi://SELF", which every implementation provides. */
static void test_sessions(void)
{
  MPI_Errhandler e;
  CHECK_MPI(MPI_Session_create_errhandler(session_handler, &e));
  MPI_Session session = MPI_SESSION_NULL;
  CHECK_MPI(MPI_Session_init(MPI_INFO_NULL, e, &session));
  CHECK(session != MPI_SESSION_NULL);
  MPI_Errhandler given = e;
  CHECK_MPI(MPI_Errhandler_free(&e));
  MPI_Errhandler got = MPI_ERRHANDLER_NULL;
  CHECK_MPI(MPI_Session_get_errhandler(session, &got));
  CHECK(got == given);
  CHECK_MPI(MPI_Errhandler_free(&got));
  num_calls = 0;
  CHECK_MPI(MPI_Session_call_errhandler(session, MPI_ERR_SESSION));
  CHECK(num_calls == 1 && last_session == session && last_code == MPI_ERR_SESSION);

  int npsets = 0, found_world = 0, found_self = 0;
  CHECK_MPI(MPI_Session_get_num_psets(session, MPI_INFO_NULL, &npsets));
  CHECK(npsets >= 2);
  for (int n = 0; n < npsets; n++) {
    /* With a length of 0, MPI_Session_get_nth_pset gives the length, null included. */
    int len = 0;
    char name[MPI_MAX_PSET_NAME_LEN];
    CHECK_MPI(MPI_Session_get_nth_pset(session, MPI_INFO_NULL, n, &len, NULL));
    CHECK(len > 1 && len <= MPI_MAX_PSET_NAME_LEN);
    CHECK_MPI(MPI_Session_get_nth_pset(session, MPI_INFO_NULL, n, &len, name));
    CHECK((int)strlen(name) + 1 == len);
    found_world |= strcmp(name, "mpi://WORLD") == 0;
    found_self |= strcmp(name, "mpi://SELF") == 0;
    /* A short buffer gets the start of the name. */
    char start[5] = "xxxx";
    len = 4;
    CHECK_MPI(MPI_Session_get_nth_pset(session, MPI_INFO_NULL, n, &len, start));
    CHECK(strcmp(start, "mpi") == 0);
  }
  CHECK(found_world && found_self);

  MPI_Group group;
  CHECK_MPI(MPI_Group_from_session_pset(session, "mpi://WORLD", &group));
  int size = 0;
  CHECK_MPI(MPI_Group_size(group, &size));
  CHECK(size == 1);
  MPI_Comm comm;
  CHECK_MPI(MPI_Comm_create_from_group(group, "test_errors", MPI_INFO_NULL, MPI_ERRORS_RETURN, &comm));
  CHECK(comm_errhandler(comm) == MPI_ERRORS_RETURN);
  CHECK_MPI(MPI_Comm_free(&comm));
  CHECK_MPI(MPI_Comm_create_errhandler(comm_handler, &e));
  CHECK_MPI(MPI_Comm_create_from_group(group, "test_errors", MPI_INFO_NULL, e, &comm));
  CHECK(comm_errhandler(comm) == e);
  CHECK_MPI(MPI_Errhandler_free(&e));
  CHECK_MPI(MPI_Comm_free(&comm));
  CHECK_MPI(MPI_Comm_create_from_group(MPI_GROUP_EMPTY, "test_errors", MPI_INFO_NULL, MPI_ERRORS_RETURN, &comm));
  CHECK(comm == MPI_COMM_NULL);
  CHECK_MPI(MPI_Intercomm_create_from_groups(group, 0, MPI_GROUP_EMPTY, 0, "test_errors", MPI_INFO_NULL, MPI_ERRORS_RETURN, &comm));
  CHECK(comm == MPI_COMM_NULL);
  CHECK_MPI(MPI_Group_free(&group));

  CHECK_MPI(MPI_Session_finalize(&session));
  CHECK(session == MPI_SESSION_NULL);
}

/* Behaviour that the standard leaves open: the stub's answers to erroneous calls, and the
 * values of user error codes. */
static void test_stub(void)
{
  /* MPI_LASTUSEDCODE is the largest user class, and MPI_ERR_LASTCODE when there is none. */
  CHECK(last_used_code() == MPI_ERR_LASTCODE);
  int cls1, cls2, code;
  CHECK_MPI(MPI_Add_error_class(&cls1));
  CHECK(cls1 == MPI_ERR_LASTCODE + 1);
  CHECK_MPI(MPI_Add_error_code(cls1, &code));
  CHECK_MPI(MPI_Add_error_class(&cls2));
  CHECK(last_used_code() == cls2);
  CHECK(code > cls1 && cls2 > code);

  /* Removing what is still in use, or what was never added, is erroneous. */
  CHECK(error_class(MPI_Remove_error_class(cls1)) == MPI_ERR_ARG);
  CHECK_MPI(MPI_Add_error_string(code, "in use"));
  CHECK(error_class(MPI_Remove_error_code(code)) == MPI_ERR_ARG);
  CHECK_MPI(MPI_Remove_error_string(code));
  CHECK(error_class(MPI_Remove_error_string(code)) == MPI_ERR_ARG);
  CHECK_MPI(MPI_Remove_error_code(code));
  CHECK(error_class(MPI_Remove_error_code(code)) == MPI_ERR_ARG);
  CHECK(error_class(MPI_Remove_error_code(MPI_ERR_ARG)) == MPI_ERR_ARG);
  CHECK(error_class(MPI_Remove_error_class(MPI_ERR_ARG)) == MPI_ERR_ARG);
  CHECK(error_class(MPI_Remove_error_code(cls2)) == MPI_ERR_ARG);
  CHECK_MPI(MPI_Add_error_string(cls2, "in use"));
  CHECK(error_class(MPI_Remove_error_class(cls2)) == MPI_ERR_ARG);
  CHECK_MPI(MPI_Remove_error_string(cls2));
  CHECK_MPI(MPI_Remove_error_class(cls2));
  CHECK(last_used_code() == cls1);
  CHECK_MPI(MPI_Remove_error_class(cls1));
  CHECK(last_used_code() == MPI_ERR_LASTCODE);
  /* A removed value is not given out again. */
  int cls3;
  CHECK_MPI(MPI_Add_error_class(&cls3));
  CHECK(cls3 > cls2);
  CHECK_MPI(MPI_Remove_error_class(cls3));

  /* Strings only go on user codes; unknown codes have no class or string. */
  CHECK(error_class(MPI_Add_error_string(MPI_ERR_ARG, "no")) == MPI_ERR_ARG);
  CHECK(error_class(MPI_Add_error_code(cls3, &code)) == MPI_ERR_ARG);
  CHECK(error_class(MPI_Add_error_code(MPI_SUCCESS, &code)) == MPI_ERR_ARG);
  int cls = -1, len;
  char s[MPI_MAX_ERROR_STRING];
  CHECK(MPI_Error_class(cls3, &cls) == MPI_ERR_ARG);
  CHECK(MPI_Error_string(cls3, s, &len) == MPI_ERR_ARG);
  CHECK(MPI_Error_class(-1, &cls) == MPI_ERR_ARG);
  /* An MPI_T_ERR_* code has a string but no class of its own, and is not a class. */
  CHECK_MPI(MPI_Error_class(MPI_T_ERR_INVALID, &cls));
  CHECK(cls == MPI_ERR_OTHER);
  CHECK(strlen(error_string(MPI_T_ERR_INVALID)) > 0);
  CHECK(error_class(MPI_Add_error_code(MPI_T_ERR_INVALID, &code)) == MPI_ERR_ARG);

  /* Null and freed handles. */
  int size;
  MPI_Comm comm = MPI_COMM_NULL;
  CHECK(error_class(MPI_Comm_size(MPI_COMM_NULL, &size)) == MPI_ERR_COMM);
  CHECK(error_class(MPI_Comm_free(&comm)) == MPI_ERR_COMM);
  comm = MPI_COMM_WORLD;
  CHECK(error_class(MPI_Comm_free(&comm)) == MPI_ERR_COMM);
  comm = MPI_COMM_SELF;
  CHECK(error_class(MPI_Comm_free(&comm)) == MPI_ERR_COMM);
  CHECK_MPI(MPI_Comm_dup(MPI_COMM_WORLD, &comm));
  MPI_Comm freed = comm;
  CHECK_MPI(MPI_Comm_free(&comm));
  CHECK(error_class(MPI_Comm_rank(freed, &size)) == MPI_ERR_COMM);
  CHECK(error_class(MPI_Comm_dup(freed, &comm)) == MPI_ERR_COMM);
  CHECK(error_class(MPI_Comm_free(&freed)) == MPI_ERR_COMM);
  CHECK(error_class(MPI_Comm_set_name(freed, "freed")) == MPI_ERR_COMM);
  CHECK(error_class(MPI_Comm_set_attr(freed, MPI_TAG_UB, NULL)) == MPI_ERR_COMM);
  CHECK(error_class(MPI_Send(NULL, 0, MPI_INT, 0, 0, freed)) == MPI_ERR_COMM);
  int dims[1] = {1}, periods[1] = {0};
  MPI_Comm cart;
  CHECK(error_class(MPI_Cart_create(MPI_COMM_NULL, 1, dims, periods, 0, &cart)) == MPI_ERR_COMM);
  CHECK(error_class(MPI_Cart_create(freed, 1, dims, periods, 0, &cart)) == MPI_ERR_COMM);
  CHECK(error_class(MPI_Comm_connect("port", MPI_INFO_NULL, 0, MPI_COMM_NULL, &comm)) == MPI_ERR_COMM);
  /* One process can be both groups of an inter-communicator in the stub; the new
   * inter-communicator and its merge inherit the handler of the local communicator. */
  MPI_Errhandler e;
  CHECK_MPI(MPI_Comm_create_errhandler(comm_handler, &e));
  CHECK_MPI(MPI_Comm_dup(MPI_COMM_WORLD, &comm));
  CHECK_MPI(MPI_Comm_set_errhandler(comm, e));
  MPI_Comm inter, merged;
  CHECK_MPI(MPI_Intercomm_create(comm, 0, MPI_COMM_SELF, 0, 0, &inter));
  CHECK(comm_errhandler(inter) == e);
  CHECK_MPI(MPI_Intercomm_merge(inter, 0, &merged));
  CHECK(comm_errhandler(merged) == e);
  /* The stub's MPI_Comm_connect and MPI_Comm_accept return a communicator at once. */
  MPI_Comm connected, accepted, joined;
  CHECK_MPI(MPI_Comm_connect("port", MPI_INFO_NULL, 0, comm, &connected));
  CHECK(comm_errhandler(connected) == e);
  CHECK_MPI(MPI_Comm_accept("port", MPI_INFO_NULL, 0, comm, &accepted));
  CHECK(comm_errhandler(accepted) == e);
  CHECK_MPI(MPI_Comm_join(0, &joined));
  CHECK(comm_errhandler(joined) == MPI_ERRORS_ARE_FATAL);
  CHECK_MPI(MPI_Comm_disconnect(&joined));
  CHECK_MPI(MPI_Comm_disconnect(&accepted));
  CHECK_MPI(MPI_Comm_disconnect(&connected));
  CHECK(connected == MPI_COMM_NULL);
  CHECK_MPI(MPI_Errhandler_free(&e));
  CHECK_MPI(MPI_Comm_free(&merged));
  CHECK_MPI(MPI_Comm_free(&inter));
  CHECK_MPI(MPI_Comm_free(&comm));

  int result;
  CHECK(error_class(MPI_Comm_compare(MPI_COMM_WORLD, MPI_COMM_NULL, &result)) == MPI_ERR_COMM);
  MPI_Win win = MPI_WIN_NULL;
  CHECK(error_class(MPI_Win_free(&win)) == MPI_ERR_WIN);
  /* A freed window or a closed file takes no error handler. */
  int base;
  CHECK_MPI(MPI_Win_create(&base, sizeof(base), 1, MPI_INFO_NULL, MPI_COMM_WORLD, &win));
  MPI_Win freed_win = win;
  CHECK_MPI(MPI_Win_free(&win));
  CHECK(error_class(MPI_Win_set_errhandler(freed_win, MPI_ERRORS_RETURN)) == MPI_ERR_WIN);
  CHECK(error_class(MPI_Win_set_name(freed_win, "freed")) == MPI_ERR_WIN);
  CHECK(error_class(MPI_Win_free(&freed_win)) == MPI_ERR_WIN);
  MPI_File closed;
  CHECK_MPI(MPI_File_open(MPI_COMM_WORLD, "test_errors_closed.tmp", MPI_MODE_CREATE | MPI_MODE_RDWR, MPI_INFO_NULL, &closed));
  MPI_File closed_copy = closed;
  CHECK_MPI(MPI_File_close(&closed));
  MPI_File_delete("test_errors_closed.tmp", MPI_INFO_NULL);
  CHECK(error_class(MPI_File_set_errhandler(closed_copy, MPI_ERRORS_RETURN)) == MPI_ERR_FILE);
  CHECK(error_class(MPI_File_call_errhandler(closed_copy, MPI_ERR_IO)) == MPI_ERR_FILE);
  CHECK(error_class(MPI_File_close(&closed_copy)) == MPI_ERR_FILE);
  MPI_File fh = MPI_FILE_NULL;
  CHECK(error_class(MPI_File_close(&fh)) == MPI_ERR_FILE);
  MPI_Group fgroup;
  CHECK(error_class(MPI_File_get_group(MPI_FILE_NULL, &fgroup)) == MPI_ERR_FILE);
  MPI_Op op = MPI_SUM;
  CHECK(error_class(MPI_Op_free(&op)) == MPI_ERR_OP);
  op = MPI_OP_NULL;
  CHECK(error_class(MPI_Op_free(&op)) == MPI_ERR_OP);
  CHECK(error_class(MPI_Group_size(MPI_GROUP_NULL, &size)) == MPI_ERR_GROUP);
  CHECK(error_class(MPI_Group_compare(MPI_GROUP_NULL, MPI_GROUP_EMPTY, &result)) == MPI_ERR_GROUP);

  /* Error handlers: MPI_ERRHANDLER_NULL, and a handler made for another kind of object. */
  e = MPI_ERRHANDLER_NULL;
  CHECK(error_class(MPI_Errhandler_free(&e)) == MPI_ERR_ERRHANDLER);
  CHECK(error_class(MPI_Comm_set_errhandler(MPI_COMM_WORLD, MPI_ERRHANDLER_NULL)) == MPI_ERR_ERRHANDLER);
  CHECK_MPI(MPI_Win_create_errhandler(win_handler, &e));
  CHECK(error_class(MPI_Comm_set_errhandler(MPI_COMM_WORLD, e)) == MPI_ERR_ARG);
  MPI_Errhandler stale = e;
  CHECK_MPI(MPI_Errhandler_free(&e));
  CHECK(error_class(MPI_Errhandler_free(&stale)) == MPI_ERR_ERRHANDLER);
  e = MPI_ERRORS_RETURN;
  CHECK_MPI(MPI_Errhandler_free(&e));
  CHECK(e == MPI_ERRHANDLER_NULL);
  MPI_Session session;
  CHECK(error_class(MPI_Session_init(MPI_INFO_NULL, MPI_ERRHANDLER_NULL, &session)) == MPI_ERR_ERRHANDLER);
  MPI_Group group = MPI_GROUP_EMPTY;
  CHECK(error_class(MPI_Comm_create_from_group(group, "t", MPI_INFO_NULL, MPI_ERRHANDLER_NULL, &comm)) == MPI_ERR_ERRHANDLER);

  /* Sessions: an index past the last process set, an unknown name, a finalized session. */
  CHECK_MPI(MPI_Session_init(MPI_INFO_NULL, MPI_ERRORS_RETURN, &session));
  int n = 0;
  CHECK_MPI(MPI_Session_get_num_psets(session, MPI_INFO_NULL, &n));
  CHECK(n == 2);
  len = 0;
  CHECK(error_class(MPI_Session_get_nth_pset(session, MPI_INFO_NULL, n, &len, NULL)) == MPI_ERR_ARG);
  CHECK(error_class(MPI_Session_get_nth_pset(session, MPI_INFO_NULL, -1, &len, NULL)) == MPI_ERR_ARG);
  CHECK(error_class(MPI_Group_from_session_pset(session, "mpi://NONE", &group)) == MPI_ERR_ARG);
  MPI_Session finalized = session;
  CHECK_MPI(MPI_Session_finalize(&session));
  CHECK(error_class(MPI_Session_get_num_psets(finalized, MPI_INFO_NULL, &n)) == MPI_ERR_SESSION);
  CHECK(error_class(MPI_Session_finalize(&finalized)) == MPI_ERR_SESSION);
  CHECK(error_class(MPI_Session_get_num_psets(MPI_SESSION_NULL, MPI_INFO_NULL, &n)) == MPI_ERR_SESSION);
  CHECK(error_class(MPI_Session_call_errhandler(MPI_SESSION_NULL, MPI_ERR_OTHER)) == MPI_ERR_SESSION);
}

int main(int argc, char **argv)
{
  int stub = argc > 1 && strcmp(argv[1], "stub") == 0;
  int fatal = argc > 1 && strcmp(argv[1], "fatal") == 0;
  int fatal_user = argc > 1 && strcmp(argv[1], "fatal_user") == 0;
  CHECK_MPI(MPI_Init(&argc, &argv));
  if (fatal_user) {
    int cls;
    CHECK_MPI(MPI_Add_error_class(&cls));
    MPI_Comm_call_errhandler(MPI_COMM_WORLD, cls);
    printf("test_errors: MPI_ERRORS_ARE_FATAL returned\n");
    return 0;
  }
  if (fatal) {
    /* MPI_COMM_WORLD starts with MPI_ERRORS_ARE_FATAL, which ends the process. */
    MPI_Comm_call_errhandler(MPI_COMM_WORLD, MPI_ERR_OTHER);
    printf("test_errors: MPI_ERRORS_ARE_FATAL returned\n");
    return 0;
  }
  /* MPI_COMM_SELF keeps MPI_ERRORS_ARE_FATAL, which test_comm_errhandlers checks. */
  CHECK_MPI(MPI_Comm_set_errhandler(MPI_COMM_WORLD, MPI_ERRORS_RETURN));
  if (stub) test_stub();
  test_predefined_classes();
  test_user_errors();
  test_comm_errhandlers();
  test_win_errhandlers();
  test_file_errhandlers(stub ? "test_errors_stub.tmp" : "test_errors.tmp");
  test_sessions();
  CHECK_MPI(MPI_Finalize());
  printf("test_errors: all checks passed\n");
  return 0;
}
