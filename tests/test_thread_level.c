/* Thread support level reported by MPI_Init / MPI_Init_thread / MPI_Query_thread.
 *
 * MPI can be initialized only once per process, so each initialization path runs in its own
 * process: the mode is chosen by argv[1], and CMake registers one test per mode.
 *
 *   init      MPI_Init                         -> level MPI_THREAD_SINGLE
 *   single    MPI_Init_thread(SINGLE)          -> provided MPI_THREAD_SINGLE
 *   funneled  MPI_Init_thread(FUNNELED)        -> provided MPI_THREAD_SINGLE
 *   multiple  MPI_Init_thread(MULTIPLE)        -> provided MPI_THREAD_SINGLE
 *   invalid   MPI_Init_thread(not a level)     -> provided MPI_THREAD_SINGLE
 *
 * The stub is not thread compliant (MPI-5.0 Sec. 11.6.1), so MPI-5.0 Sec. 11.2.1 requires it to
 * "always return provided = MPI_THREAD_SINGLE". In every mode, MPI_Query_thread must report the
 * same level, and MPI_Is_thread_main must be true on the initializing thread.
 */
#include <stdio.h>
#include <string.h>
#include "mpi.h"
#include "check.h"

int main(int argc, char **argv) {
    CHECK(argc == 2);
    const char *mode = argv[1];

    int provided = -1;
    if (strcmp(mode, "init") == 0) {
        CHECK_MPI(MPI_Init(NULL, NULL));
        provided = MPI_THREAD_SINGLE; /* MPI_Init acts as MPI_Init_thread(MPI_THREAD_SINGLE) */
    } else {
        int required;
        if (strcmp(mode, "single") == 0) required = MPI_THREAD_SINGLE;
        else if (strcmp(mode, "funneled") == 0) required = MPI_THREAD_FUNNELED;
        else if (strcmp(mode, "multiple") == 0) required = MPI_THREAD_MULTIPLE;
        else if (strcmp(mode, "invalid") == 0) required = MPI_THREAD_FUNNELED + 1; /* not one of the four levels */
        else { fprintf(stderr, "unknown mode '%s'\n", mode); return 1; }
        CHECK_MPI(MPI_Init_thread(NULL, NULL, required, &provided));
    }
    CHECK(provided == MPI_THREAD_SINGLE);

    int queried = -1;
    CHECK_MPI(MPI_Query_thread(&queried));
    CHECK(queried == provided);

    int is_main = 0;
    CHECK_MPI(MPI_Is_thread_main(&is_main));
    CHECK(is_main == 1);

    CHECK_MPI(MPI_Finalize());
    printf("[OK] thread level (%s)\n", mode);
    return 0;
}
