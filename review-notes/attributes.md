# Cache attributes on communicators, datatypes and windows

Communicators, datatypes and windows now cache attributes with the keyval semantics of MPI-5.0 Section 7.7. Before this change, only communicators stored attributes. Datatype and window attributes were dropped: `MPI_Type_set_attr` and `MPI_Win_set_attr` did nothing, and the matching get functions always returned `flag = 0`. With the change, 43 more mpi4py tests pass (611 → 568 failing locally; CI counts one fewer), and `test_attributes` passes in full. No test that passed before fails now.

This branch builds on `dokken/info-names`, because both change `MPI_Comm_free`, `MPI_Type_free` and `MPI_Win_free`. Merge that PR first.

## Changes

- **One keyval and attribute store (`src/mpi.c`)** replaces the fixed tables for communicator attributes (2048 attributes, keyvals up to 65 536). Both arrays grow as needed. Each keyval belongs to one kind of object: communicator, datatype or window. A keyval that the user frees stays valid while an attribute still uses it, because the delete callback of that attribute must still run (Section 7.7.2). Its entry is reused once no attribute uses it.
- **Callbacks.**
  - `MPI_Comm_dup` and `MPI_Type_dup` run the copy callbacks. `MPI_*_NULL_COPY_FN` copies nothing, and `MPI_*_DUP_FN` copies the value.
  - The delete callback runs when an attribute is replaced, when it is deleted, and when its object is freed.
  - An error from a callback is returned by the call that ran it. If a delete callback fails, the attribute stays. If `MPI_Comm_free`, `MPI_Type_free` or `MPI_Win_free` fails this way, the object stays valid.
  - If a copy callback fails, the duplicate is freed: its copied attributes are deleted with their delete callbacks, and the error is returned.
  - The callbacks may create keyvals and set or delete attributes; PETSc's delete callbacks do this.
- **`MPI_Finalize`** first deletes the attributes of `MPI_COMM_SELF`, the most recently set first, while `MPI_Finalized` still returns false (Section 11.2.4).
- **The deprecated `MPI_Keyval_create`, `MPI_Keyval_free` and `MPI_Attr_*`** now use the communicator functions. Before, `MPI_Keyval_create` dropped its callbacks.
- **Predefined attributes.**
  - `MPI_TAG_UB`, `MPI_IO`, `MPI_WTIME_IS_GLOBAL` and `MPI_HOST` keep their values.
  - `MPI_APPNUM` and `MPI_UNIVERSE_SIZE` are optional and stay unset.
  - `MPI_LASTUSEDCODE` stays unset until the error-handler work.
  - The window attributes (`MPI_WIN_BASE` to `MPI_WIN_MODEL`) stay unset, because the stub does not store window state yet.
- **`enum name_kind`** from the Info PR is renamed `enum object_kind` (`OBJ_COMM`, `OBJ_TYPE`, `OBJ_WIN`), because the names and the attributes now share it.
- **`tests/test_attributes.c`** (new, portable, registered as `Attributes`) covers the points above. `tests/test_mpi_stub.c` now creates the keyval it uses (behaviour change 1).
- **`README.md`** gets an "Attribute Caching" entry under Implementation Details.

## Behaviour changes to review

These calls succeeded before and now return an error:

1. An attribute call with a keyval that `MPI_*_create_keyval` did not return, or that belongs to another kind of object (`MPI_ERR_KEYVAL`, Section 7.7.5). This includes setting, deleting or freeing a predefined keyval. Because `tests/test_mpi_stub.c` used the made-up keyval 1001, it now creates its keyval.
2. An attribute call on `MPI_COMM_NULL`, `MPI_DATATYPE_NULL` or `MPI_WIN_NULL` (`MPI_ERR_COMM`, `MPI_ERR_TYPE` or `MPI_ERR_WIN`).
3. A call whose callback returns an error. Before, the error was ignored.

Two calls now run callbacks that they did not run before:

- replacing an attribute runs the delete callback on the old value;
- `MPI_Finalize` runs the delete callbacks of the attributes left on `MPI_COMM_SELF`.

Code that runs on MPICH or Open MPI already expects this, because both behave this way.

DOLFINx (`main`, 10 Dec 2026) uses no attributes. Change 1 does not affect PETSc (`main`, 11 Dec 2026), which creates every keyval with `MPI_Comm_create_keyval`. Its delete callbacks read and delete attributes, which the new store allows. PETSc frees its keyvals in `PetscFinalize` while attributes may still use them, which is allowed. The Docker build of DOLFINx with PETSc has not been run on this branch.

## Testing

- The 12 C tests pass in Debug and Release. `test_attributes`, `test_mpi_stub` and `test_info_names` are clean under ASan and UBSan.
- The new test fails against the stub on `dokken/info-names` (datatype attributes are dropped). It also fails against five altered stubs:
  - deletion in the order set at finalization;
  - no deletion at `MPI_Finalize`;
  - a freed keyval released at once;
  - an ignored delete-callback error;
  - no delete callback when an attribute is replaced.
- clang and GCC 16 with `-Wall -Wextra` give no new warnings.
- mpi4py 4.1.2 with `MPI4PY_TEST_SPAWN=0`: 568 failing tests (was 611), 29 of 64 modules passing (was 28), no crashes or timeouts. Besides `test_attributes`, 4 tests in `test_exceptions` now pass: `testGetAttr` on a null communicator and `testKeyvalInvalid` for each kind of object.

## Next

`test_win` still fails `testGetAttr` and `testAttributes`, which read the predefined window attributes. These need stored window state and belong with the RMA work. The next step is the message queue and probe (`test_p2p_obj`, `test_p2p_buf`, `test_util_pkl5` and related modules, about 190 failing tests).
