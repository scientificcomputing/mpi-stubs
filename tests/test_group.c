/* Tests groups (MPI-5.0 Section 7.3) with one process: the size and rank of a group, the set
 * operations, inclusion and exclusion by ranks and by ranges, the translation of ranks, and
 * communicators made from an empty group.
 *
 * Every check holds for any MPI run with one process, except those run with the argument
 * "stub", which check the stub's answers to erroneous calls. */
#include <mpi.h>
#include <string.h>

#include "check.h"

static int error_class(int err)
{
  int cls = MPI_SUCCESS;
  MPI_Error_class(err, &cls);
  return cls;
}

static int size_of(MPI_Group g)
{
  int size = -1;
  CHECK_MPI(MPI_Group_size(g, &size));
  return size;
}

static int rank_in(MPI_Group g)
{
  int rank = -2;
  CHECK_MPI(MPI_Group_rank(g, &rank));
  return rank;
}

/* Check that g has the given size, and free it. */
static void check_and_free(MPI_Group g, int size)
{
  CHECK(size_of(g) == size);
  CHECK(rank_in(g) == (size ? 0 : MPI_UNDEFINED));
  int cmp = -1;
  CHECK_MPI(MPI_Group_compare(g, MPI_GROUP_EMPTY, &cmp));
  CHECK(cmp == (size ? MPI_UNEQUAL : MPI_IDENT));
  CHECK_MPI(MPI_Group_free(&g));
}

static void test_groups(MPI_Group world)
{
  CHECK(size_of(world) == 1 && rank_in(world) == 0);
  CHECK(size_of(MPI_GROUP_EMPTY) == 0 && rank_in(MPI_GROUP_EMPTY) == MPI_UNDEFINED);

  MPI_Group g;
  CHECK_MPI(MPI_Group_union(world, MPI_GROUP_EMPTY, &g));
  check_and_free(g, 1);
  CHECK_MPI(MPI_Group_union(MPI_GROUP_EMPTY, world, &g));
  check_and_free(g, 1);
  CHECK_MPI(MPI_Group_union(MPI_GROUP_EMPTY, MPI_GROUP_EMPTY, &g));
  check_and_free(g, 0);
  CHECK_MPI(MPI_Group_intersection(world, world, &g));
  check_and_free(g, 1);
  CHECK_MPI(MPI_Group_intersection(world, MPI_GROUP_EMPTY, &g));
  check_and_free(g, 0);
  CHECK_MPI(MPI_Group_difference(world, MPI_GROUP_EMPTY, &g));
  check_and_free(g, 1);
  CHECK_MPI(MPI_Group_difference(world, world, &g));
  check_and_free(g, 0);

  int zero[1] = {0};
  CHECK_MPI(MPI_Group_incl(world, 0, zero, &g));
  check_and_free(g, 0);
  CHECK_MPI(MPI_Group_incl(world, 1, zero, &g));
  check_and_free(g, 1);
  CHECK_MPI(MPI_Group_excl(world, 0, zero, &g));
  check_and_free(g, 1);
  CHECK_MPI(MPI_Group_excl(world, 1, zero, &g));
  check_and_free(g, 0);

  int range[1][3] = {{0, 0, 1}};
  CHECK_MPI(MPI_Group_range_incl(world, 1, range, &g));
  check_and_free(g, 1);
  CHECK_MPI(MPI_Group_range_incl(world, 0, range, &g));
  check_and_free(g, 0);
  CHECK_MPI(MPI_Group_range_excl(world, 1, range, &g));
  check_and_free(g, 0);
  CHECK_MPI(MPI_Group_range_excl(world, 0, range, &g));
  check_and_free(g, 1);
  /* A negative stride counts down from first to last. */
  int backwards[1][3] = {{0, 0, -1}};
  CHECK_MPI(MPI_Group_range_incl(world, 1, backwards, &g));
  check_and_free(g, 1);

  int ranks1[3] = {0, MPI_PROC_NULL, 0}, ranks2[3] = {-5, -5, -5};
  CHECK_MPI(MPI_Group_translate_ranks(world, 3, ranks1, world, ranks2));
  CHECK(ranks2[0] == 0 && ranks2[1] == MPI_PROC_NULL && ranks2[2] == 0);
  CHECK_MPI(MPI_Group_translate_ranks(world, 3, ranks1, MPI_GROUP_EMPTY, ranks2));
  CHECK(ranks2[0] == MPI_UNDEFINED && ranks2[1] == MPI_PROC_NULL && ranks2[2] == MPI_UNDEFINED);
}

/* A process outside the group gets MPI_COMM_NULL (Section 7.4.2), whichever handle the
 * empty group has. */
static void test_comm_from_empty_group(MPI_Group world)
{
  MPI_Group empty;
  int zero[1] = {0};
  CHECK_MPI(MPI_Group_excl(world, 1, zero, &empty));
  MPI_Comm comm;
  CHECK_MPI(MPI_Comm_create(MPI_COMM_WORLD, empty, &comm));
  CHECK(comm == MPI_COMM_NULL);
  CHECK_MPI(MPI_Comm_create_group(MPI_COMM_WORLD, empty, 0, &comm));
  CHECK(comm == MPI_COMM_NULL);
  CHECK_MPI(MPI_Group_free(&empty));
  CHECK_MPI(MPI_Comm_create(MPI_COMM_WORLD, world, &comm));
  CHECK(comm != MPI_COMM_NULL);
  CHECK_MPI(MPI_Comm_free(&comm));
}

/* Behaviour that the standard leaves open: the stub's answers to erroneous calls. */
static void test_stub(MPI_Group world)
{
  MPI_Group g;
  int one[1] = {1}, two[2] = {0, 0}, size;
  CHECK(error_class(MPI_Group_incl(world, 1, one, &g)) == MPI_ERR_RANK);
  CHECK(error_class(MPI_Group_excl(world, 2, two, &g)) == MPI_ERR_RANK);
  CHECK(error_class(MPI_Group_incl(MPI_GROUP_EMPTY, 1, two, &g)) == MPI_ERR_RANK);
  int zero_stride[1][3] = {{0, 0, 0}}, out_of_range[1][3] = {{0, 1, 1}}, twice[2][3] = {{0, 0, 1}, {0, 0, 1}};
  CHECK(error_class(MPI_Group_range_incl(world, 1, zero_stride, &g)) == MPI_ERR_ARG);
  CHECK(error_class(MPI_Group_range_incl(world, 1, out_of_range, &g)) == MPI_ERR_RANK);
  CHECK(error_class(MPI_Group_range_excl(world, 2, twice, &g)) == MPI_ERR_RANK);
  int ranks1[1] = {1}, ranks2[1];
  CHECK(error_class(MPI_Group_translate_ranks(world, 1, ranks1, world, ranks2)) == MPI_ERR_RANK);
  CHECK(error_class(MPI_Group_union(MPI_GROUP_NULL, world, &g)) == MPI_ERR_GROUP);
  CHECK(error_class(MPI_Group_size(MPI_GROUP_NULL, &size)) == MPI_ERR_GROUP);
}

int main(int argc, char **argv)
{
  int stub = argc > 1 && strcmp(argv[1], "stub") == 0;
  CHECK_MPI(MPI_Init(&argc, &argv));
  CHECK_MPI(MPI_Comm_set_errhandler(MPI_COMM_WORLD, MPI_ERRORS_RETURN));
  MPI_Group world;
  CHECK_MPI(MPI_Comm_group(MPI_COMM_WORLD, &world));
  test_groups(world);
  test_comm_from_empty_group(world);
  if (stub) test_stub(world);
  CHECK_MPI(MPI_Group_free(&world));
  CHECK_MPI(MPI_Finalize());
  printf("test_group: all checks passed\n");
  return 0;
}
