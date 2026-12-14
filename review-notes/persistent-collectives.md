# Run persistent collectives at MPI_Start

Persistent collectives now move their data at each `MPI_Start`, as MPI-5.0 Section 6.13 describes. Before this change, only five of the 33 initialization functions stored their arguments: `MPI_Allgather_init`, `MPI_Allgatherv_init`, `MPI_Allreduce_init`, `MPI_Bcast_init` and `MPI_Reduce_init`. The other 28, among them every large-count form, returned a placeholder request, and `MPI_Start` on it did nothing, so the receive buffers kept their old contents. With the change, [TODO: N] more mpi4py tests pass ([TODO: 123 → N] failing locally). `test_cco_pr_buf` and `test_cco_pr_vec` pass in full, and no test that passed before fails now.

This branch builds on `dokken/rma`.

## Changes

- **One path for every persistent collective.** The 33 initialization functions, from `MPI_Barrier_init` to `MPI_Exscan_init_c`, call `coll_persist`, which stores the arguments in the request. `MPI_Start` passes them to `coll_run`, which calls the blocking large-count form of the collective. The five special cases in `MPI_Start`, and the pointer fields they used, are gone.
- **Arguments are copied at initialization.** Section 6.13 binds the arguments at the initialization call and forbids changing the count, displacement and datatype arrays until the request is freed. Every communicator of the stub, and the remote group of every intercommunicator, has one process, so each of these arrays has exactly one entry. The request copies that entry and passes it to the blocking function as a one-element array.
- **Datatypes are held.** As for persistent point-to-point requests, the request keeps a reference to its send and receive datatypes, so the user may free them before the request (Section 5.1.9).
- **Inactive requests.** A persistent collective, neighbourhood collectives included, is inactive after its initialization and again after each completion. Before, the stub reported a request that was never started as complete. `MPI_Testany`, `MPI_Waitany`, `MPI_Testsome` and `MPI_Waitsome` must skip inactive requests and return `MPI_UNDEFINED` when all are inactive (Section 3.7.5), so they returned the index of a request that had done nothing.
- **Starting an active request** gives `MPI_ERR_REQUEST`, as it already did for persistent sends and receives.

## Behaviour changes to review

- `MPI_Start` on a persistent collective that is already active returns `MPI_ERR_REQUEST`. The standard calls this erroneous (Section 3.9) but prescribes no error class.
- A persistent collective initialized with a null request pointer returns `MPI_ERR_REQUEST`. Before, it returned `MPI_SUCCESS`.
- The reductions still copy the send buffer to the receive buffer without checking the operation, like their blocking forms.

## Testing

- The new `tests/test_persistent_collective.c` runs as `PersistentCollective` and `PersistentCollective.stub`.
  - It runs every persistent collective on `MPI_COMM_WORLD` and `MPI_COMM_SELF`. Each request is started and completed twice, with new send data before the second start, and the receive buffer is checked after each start.
  - The v and w variants use nonzero displacements, which `MPI_Alltoallw` takes in bytes. `MPI_Gather_init` and `MPI_Allreduce_init` also run with `MPI_IN_PLACE`.
  - Three large-count forms run: `MPI_Allgatherv_init_c`, `MPI_Scatterv_init_c` and `MPI_Reduce_init_c`.
  - The request states are checked with `MPI_Testany`, `MPI_Waitsome` and `MPI_Test`: before a start, between a start and its completion, after the completion, and for a request made in the slot of an active request that was freed. The same checks run on a persistent neighbourhood collective.
  - `MPI_Startall` and `MPI_Waitall` run two collectives, and one request runs after its datatype is freed.
  - The stub part checks the error classes listed above.
- The 26 C tests pass. `test_persistent_collective`, `test_topology`, `test_p2p`, `test_neighbor_cancel` and `test_datatype` are clean under ASan and UBSan.
- [TODO: mutants]
- clang and GCC 16 with `-Wall -Wextra` give no new warnings.
- [TODO: mpi4py]

## Next

[TODO]

🤖 Generated with [Claude Code](https://claude.com/claude-code)
