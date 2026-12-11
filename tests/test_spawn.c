/* Tests that MPI_Comm_spawn and MPI_Comm_spawn_multiple fail with MPI_ERR_SPAWN.
 *
 * The stub has one process and no process manager, so it cannot start processes. The
 * calls must say so: return an error of class MPI_ERR_SPAWN, set the new communicator
 * to MPI_COMM_NULL, and report the failure in every entry of array_of_errcodes. Another
 * MPI may start the processes, so the test is specific to the stub. */
#include <mpi.h>
#include <stdio.h>

#include "check.h"

static int error_class(int err)
{
  int cls = MPI_SUCCESS;
  MPI_Error_class(err, &cls);
  return cls;
}

static void test_spawn(void)
{
  char command[] = "true";
  MPI_Comm inter = MPI_COMM_WORLD;
  int errcodes[3] = {MPI_SUCCESS, MPI_SUCCESS, MPI_SUCCESS};
  int err = MPI_Comm_spawn(command, MPI_ARGV_NULL, 3, MPI_INFO_NULL, 0, MPI_COMM_SELF, &inter,
                           errcodes);
  CHECK(error_class(err) == MPI_ERR_SPAWN);
  CHECK(inter == MPI_COMM_NULL);
  for (int i = 0; i < 3; i++)
    CHECK(errcodes[i] == MPI_ERR_SPAWN);

  /* MPI_ERRCODES_IGNORE is accepted. */
  inter = MPI_COMM_WORLD;
  err = MPI_Comm_spawn(command, MPI_ARGV_NULL, 2, MPI_INFO_NULL, 0, MPI_COMM_SELF, &inter,
                       MPI_ERRCODES_IGNORE);
  CHECK(error_class(err) == MPI_ERR_SPAWN);
  CHECK(inter == MPI_COMM_NULL);

  /* Invalid arguments give their own error class, not MPI_ERR_SPAWN. */
  CHECK(error_class(MPI_Comm_spawn(command, MPI_ARGV_NULL, 1, MPI_INFO_NULL, 1, MPI_COMM_SELF,
                                   &inter, MPI_ERRCODES_IGNORE))
        == MPI_ERR_ROOT);
  CHECK(error_class(MPI_Comm_spawn(command, MPI_ARGV_NULL, -1, MPI_INFO_NULL, 0, MPI_COMM_SELF,
                                   &inter, MPI_ERRCODES_IGNORE))
        == MPI_ERR_ARG);
}

static void test_spawn_multiple(void)
{
  char cmd_a[] = "true", cmd_b[] = "false";
  char* commands[2] = {cmd_a, cmd_b};
  const int maxprocs[2] = {1, 2};
  const MPI_Info infos[2] = {MPI_INFO_NULL, MPI_INFO_NULL};
  MPI_Comm inter = MPI_COMM_WORLD;
  int errcodes[3] = {MPI_SUCCESS, MPI_SUCCESS, MPI_SUCCESS};
  int err = MPI_Comm_spawn_multiple(2, commands, MPI_ARGVS_NULL, maxprocs, infos, 0,
                                    MPI_COMM_SELF, &inter, errcodes);
  CHECK(error_class(err) == MPI_ERR_SPAWN);
  CHECK(inter == MPI_COMM_NULL);
  for (int i = 0; i < 3; i++)
    CHECK(errcodes[i] == MPI_ERR_SPAWN);

  /* Invalid arguments: a negative count, a missing maxprocs array, a negative maxprocs. */
  CHECK(error_class(MPI_Comm_spawn_multiple(-1, commands, MPI_ARGVS_NULL, maxprocs, infos, 0,
                                            MPI_COMM_SELF, &inter, MPI_ERRCODES_IGNORE))
        == MPI_ERR_ARG);
  CHECK(error_class(MPI_Comm_spawn_multiple(2, commands, MPI_ARGVS_NULL, NULL, infos, 0,
                                            MPI_COMM_SELF, &inter, MPI_ERRCODES_IGNORE))
        == MPI_ERR_ARG);
  const int negative[2] = {1, -1};
  CHECK(error_class(MPI_Comm_spawn_multiple(2, commands, MPI_ARGVS_NULL, negative, infos, 0,
                                            MPI_COMM_SELF, &inter, MPI_ERRCODES_IGNORE))
        == MPI_ERR_ARG);
}

int main(int argc, char** argv)
{
  MPI_Init(&argc, &argv);
  MPI_Comm_set_errhandler(MPI_COMM_SELF, MPI_ERRORS_RETURN);

  /* A process started by MPI_Init has no parent. */
  MPI_Comm parent = MPI_COMM_WORLD;
  CHECK(MPI_Comm_get_parent(&parent) == MPI_SUCCESS);
  CHECK(parent == MPI_COMM_NULL);

  test_spawn();
  test_spawn_multiple();

  MPI_Finalize();
  printf("spawn tests passed\n");
  return 0;
}
