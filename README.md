
# MPI Stubs

A lightweight, ABI-compliant mock implementation of the Message Passing Interface (MPI) for compiling and running MPI applications in a serial (single-process) environment.

This package provides the essential C, C++, and Fortran headers (`mpi.h`, `mpif.h`), a shared library (`libmpi_abi`, the library name that MPI-5.0 sets for its ABI), and standard compiler wrappers (`mpicc`, `mpicxx`, `mpif90`, `mpiexec`)—all conveniently installable via `pip`.

## 🚀 Why use `mpi-stubs`?
Many scientific computing libraries (e.g., PETSc, SLEPc, HDF5, FEniCSx, KaHIP) have hard dependencies on MPI. When you only need to run these libraries serially or want to build a minimal Docker image/CI pipeline, installing a full MPI implementation (like OpenMPI or MPICH) adds unnecessary bloat, compilation time, and complexity.

`mpi-stubs` solves this by providing:

* **Drop-in Compiler Wrappers**: `mpicc`, `mpicxx`, and `mpif90` are provided and automatically link against the dummy MPI library.

* **Single-process `mpiexec`**: `mpiexec -n 1` runs the program as one process. It honours the options one process can (`-genv`, `-x`, `-wdir`) and stops with an error when asked for more processes.

* **Broad Compatibility**: Implements Point-to-Point, Collectives, Attribute Caching (required by PETSc), and File I/O (required by HDF5).

* **Python Integration**: Easily installable via `pip` using the `scikit-build-core` backend, making it perfect for building `mpi4py` or other Python bindings in a serial context.

## 📦 Installation

You can install `mpi-stubs` directly via pip. This will compile the stubs and place the compiler wrappers directly in your Python environment's `PATH`.

```bash
# Clone the repository
git clone [https://github.com/yourusername/mpi-stubs.git](https://github.com/yourusername/mpi-stubs.git)
cd mpi-stubs

# Install via pip
pip install .
```

*Note: You will need CMake and a C and C++ compiler to build the package. A Fortran compiler is optional; see the build options below.*

### Build options

| CMake option | Default | Effect |
|---|---|---|
| `MPI_STUBS_ENABLE_FORTRAN` | `ON` if CMake finds a Fortran compiler, `OFF` under emscripten | Builds the Fortran layer: `mpif.h`, the `mpi` module and `mpif90`. `MPI_ADDRESS_KIND`, `MPI_OFFSET_KIND` and `MPI_COUNT_KIND` are as wide as the target's `MPI_Aint`, `MPI_Offset` and `MPI_Count`. The MPI-5 ABI covers C only, so the C library is the same either way. `ON` without a Fortran compiler is an error. |
| `BUILD_SHARED_LIBS` | `ON`, `OFF` under emscripten | Builds `libmpi_abi` as a shared library, or as the static `libmpi_abi.a`. Both are position independent, so the static library can go into a Python extension module. |
| `BUILD_TESTING` | `OFF` | Builds the C tests (see Testing). |

`tools/check_install.sh` installs a build and checks the installed files against these options.

## 🛠️ Usage

Once installed, the MPI wrapper scripts behave exactly like their real counterparts.

### Compiling Code

You can use `mpicc`, `mpicxx`, and `mpif90` directly from your terminal:

```bash
mpicc my_mpi_code.c -o my_program
```

Behind the scenes, these wrappers intercept the call, attach the correct include paths to `mpi.h`, link `libmpi_abi`, and pass the rest of the arguments to your system's underlying compiler (e.g., `gcc` or `clang`). `mpicc_abi` and `mpicxx_abi` are the same wrappers under the names that MPI-5.0 implementations give their ABI wrappers.

The wrappers use the compiler that mpi-stubs was configured with. To use another, pass `-cc=<compiler>` (`-cxx=`, `-fc=`), or set `MPI_STUBS_CC` or `MPI_CC` (`MPI_STUBS_CXX`, `MPI_CXX`, `MPI_STUBS_FC`, `MPI_FC`). The wrappers do not read `CC`, `CXX` or `FC`, because a build that sets `CC=mpicc` would make `mpicc` call itself.

The wrappers also answer the queries of MPICH and Open MPI, which build systems such as CMake's `FindMPI` use:

| Query | Prints |
|---|---|
| `-show`, `-showme` | the command the wrapper would run |
| `-compile_info`, `-link_info` | the command for compiling only, or for linking |
| `-showme:compile`, `-showme:link` | the compile flags, or the link flags |
| `-showme:incdirs`, `-showme:libdirs`, `-showme:libs` | the include directory, the library directory, or `mpi_abi` |

Link flags are added only when the wrapper links, not with `-c`, `-S`, `-E`, `-M` or `-MM`. With a shared library outside Windows, the link flags record the library's directory as an rpath.

### Running Code

You can run your compiled program normally or use the packaged `mpiexec`:

```bash
mpiexec -n 1 ./my_program
```

The stub runs one process: `MPI_Comm_size` always returns `1`, and `MPI_Comm_rank` always returns `0`. A program started with `-n 4` would therefore see one process where it expects four, so `mpiexec` stops with an error for any number other than 1, and for an MPMD launch (`A : B`). Set `MPI_STUBS_IGNORE_NP=1` to run one process anyway, with a warning.

`mpiexec` honours the options that make sense for one process: `-env` and `-genv NAME VALUE` (MPICH) and `-x NAME[=VALUE]` (Open MPI) set the program's environment, and `-wdir DIR` sets its working directory. It skips the value of common options such as `-host`, `--map-by`, `--bind-to` and `--mca`, and ignores other options.

### Using with CMake

If you are building a CMake project that calls `find_package(MPI)`, ensure your Python environment is active. CMake will automatically discover the `mpicc` and `mpicxx` compilers in your `PATH` and configure your project to build against the stubs.

A project can also find the stub itself, without the compiler wrappers. This works with native CMake on Windows too, which cannot run the wrappers:

```cmake
find_package(MPIStubs CONFIG REQUIRED)   # add the installation prefix to CMAKE_PREFIX_PATH
target_link_libraries(my_program PRIVATE MPIStubs::mpi_abi)
```

For an installation with `pip`, the prefix is the package's data directory:

```bash
python -c "import mpi_stubs; print(mpi_stubs.DATA_DIR)"
```

The package also sets `MPIStubs_FORTRAN` and `MPIStubs_SHARED`, which say whether the installation has the Fortran layer and a shared library.

### Using with pkg-config

The installation has `mpi_abi.pc` and `mpi.pc` in `<libdir>/pkgconfig`, with the same flags. `<libdir>` is `<prefix>/lib`, or `<prefix>/lib64` on some Linux distributions, such as the manylinux images that build wheels:

```bash
PKG_CONFIG_PATH=<prefix>/lib/pkgconfig pkg-config --cflags --libs mpi
```

Both files give their directories relative to their own location, so they stay correct when the installation moves, as inside a Python wheel. Unlike `mpicc`, the flags record no rpath: a program linked against the shared library finds it only when `<libdir>` is on the loader's search path (`LD_LIBRARY_PATH` on Linux, `DYLD_LIBRARY_PATH` on macOS, `PATH` for the DLL in `<prefix>/bin` on Windows).

## 🧪 Testing

### C tests

The C tests build only when `BUILD_TESTING` is on:

```bash
cmake -B build -DBUILD_TESTING=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

### mpi4py test suite

[mpi4py](https://github.com/mpi4py/mpi4py)'s test suite checks a large part of the MPI standard from Python. The script [`tools/run_mpi4py.py`](tools/run_mpi4py.py) runs it against the stub. It runs each test module in its own process, so a crash or a hang in one module does not stop the others. It needs an mpi4py source tree, for its tests, and mpi4py built against the stub:

```bash
rm -rf sdist mpi4py-src   # start clean, so that only the newest release is unpacked
python -m pip download --no-deps --no-binary mpi4py --dest sdist mpi4py
mkdir mpi4py-src && tar xf sdist/mpi4py-*.tar.gz -C mpi4py-src --strip-components=1
MPICC=<prefix>/bin/mpicc python -m pip install --no-cache-dir ./mpi4py-src
MPI4PY_TEST_SPAWN=0 python tools/run_mpi4py.py mpi4py-src --out mpi4py-results \
  --allowed-skips tools/mpi4py-allowed-skips.txt
```

With `MPI4PY_BUILD_MPIABI=1` set during the `pip install`, mpi4py is built for the MPI-5 standard ABI and finds the stub at run time; the suite passes in this mode too.

`MPI4PY_TEST_SPAWN=0` is mpi4py's own switch for an MPI that cannot start processes. With it, mpi4py skips the tests that call `MPI_Comm_spawn`, which fails with `MPI_ERR_SPAWN` in the stub. Without it, the process-pool tests in `test_util_pool` wait forever for workers that never start, until the script stops them after `--timeout` seconds.

The script prints one line per module and writes a log for each module and `summary.json` to the `--out` directory. With `--markdown FILE`, it also writes the results as a Markdown table. Use `--select` to run only some modules, for example `--select 'cco|p2p'`, and `--mpiexec EXE` to run each module through `EXE -n 1`.

mpi4py skips a whole test class when a feature probe fails, so a regression in the stub can turn tests into skips instead of failures. With `--allowed-skips FILE`, a test skipped for a reason that [`tools/mpi4py-allowed-skips.txt`](tools/mpi4py-allowed-skips.txt) does not list counts as a failure; the file explains each reason it lists. The script also checks that the skips it finds add up to unittest's own count, so that no skip escapes the check. With `--allowed-failures FILE`, the failing tests that the file lists by full id do not count; this is for mpi4py's own tests that cannot pass on a platform. Both options can be given several times. The script exits with status 0 only when every module runs to the end with no failing test and no skip outside the allowed reasons.

The workflow [`mpi4py.yml`](.github/workflows/mpi4py.yml) runs the suite for every pull request, every push to `main`, and weekly, always with the latest mpi4py release, so that a release that breaks against the stub shows up at once. A failure on Linux or macOS, in classic or ABI mode, on Linux through `mpiexec -n 1`, or on Windows (MSYS2) fails the workflow. On Windows, [`tools/mpi4py-allowed-skips-windows.txt`](tools/mpi4py-allowed-skips-windows.txt) and [`tools/mpi4py-allowed-failures-windows.txt`](tools/mpi4py-allowed-failures-windows.txt) list the skips and failures of mpi4py's own tests that cannot pass there. The job on mpi4py's `master` branch reports without failing the workflow, because `master` may test features that no release has yet. Each job writes its results to the job summary and uploads its logs.

## ⚙️ Implementation Details

* **Communicators & Ranks**: All valid communicators map to a size of 1 and a rank of 0.

* **Point-to-Point (P2P)**: A send copies its data into a message at once, and the send buffer can be reused when the call returns. Because a receive takes the oldest matching message, messages arrive in the order they were sent. `MPI_Probe`, `MPI_Mprobe` and their nonblocking forms, `MPI_Cancel`, synchronous sends, persistent sends and receives, and every wait and test function follow MPI-5.0 Chapter 3. A blocking call that could never complete, such as `MPI_Recv` without a matching message, returns `MPI_ERR_OTHER` where a real MPI would block forever. Because a send packs its data by the type map of its datatype and a receive unpacks them by its own, derived datatypes with gaps work.

* **Buffered Mode**: One buffer, or `MPI_BUFFER_AUTOMATIC`, can be attached to the process, to each communicator and to each session, as MPI-5.0 Section 3.6 allows, and each detach returns the address and size of its attach. A second attach at the same level gives `MPI_ERR_BUFFER`, and a detach without an attached buffer returns a null address and size 0. Because a send copies its message into the stub's queue at once, no message stays in an attached buffer, and the flush functions return at once. Buffered sends work like standard sends and do not use the buffer; they also succeed when no buffer is attached.

* **Datatypes**: Because the sizes of the predefined datatypes come from the C compiler, they are right on 64-bit Linux, Windows and wasm32 alike. The Fortran datatypes have gfortran's default sizes. Every constructor of MPI-5.0 Chapter 5 builds the full type map, and `MPI_Type_get_envelope` and `MPI_Type_get_contents` return the arguments it was called with. `MPI_Pack`, `MPI_Unpack` and `MPI_Get_elements` follow the type map, and `MPI_Pack_external` writes the big-endian `"external32"` representation.

* **Collectives**: Operations like `MPI_Bcast`, `MPI_Allreduce`, and `MPI_Gather` execute locally, applying reductions or copies in-place. Non-blocking collectives (MPI-3) are supported and instantly resolve. Because collectives, like messages, copy their data through the type maps, datatypes with gaps, such as `MPI_DOUBLE_INT`, work.

* **Reduction Operations**: `MPI_Reduce_local` applies every predefined operation to the datatypes MPI-5.0 Section 6.9.2 allows for it, including `MPI_MINLOC` and `MPI_MAXLOC` on the pair types, and calls the function of a user-defined operation. Integer sums and products wrap around, as in C on unsigned types. An operation on a type it does not apply to gives `MPI_ERR_OP`. Because the stub has no arithmetic for 16-byte integers, `MPI_REAL2`, `MPI_REAL16`, `MPI_COMPLEX4` and `MPI_COMPLEX32`, reductions on them give `MPI_ERR_TYPE`. `MPI_Op_commutative` returns the value given to `MPI_Op_create`.

* **One-Sided Communication (RMA)**: Windows of all four flavors store their memory, and the window attributes of MPI-5.0 Section 12.2.6 report it. Put, get, accumulate, fetch-and-op and compare-and-swap act on that memory at once, with the operations of `MPI_Reduce_local` plus `MPI_REPLACE` and `MPI_NO_OP`. A dynamic window takes absolute addresses inside its attached memory; any other window adds the displacement times the displacement unit to its base. An access outside the window gives `MPI_ERR_RMA_RANGE`, and a target rank other than 0 gives `MPI_ERR_RANK`. Because every operation completes when it is called, the synchronization calls only check the window, and the request-based operations return a completed request.

* **Persistent Requests**: Persistent sends, receives and collectives of every kind, neighbourhood collectives included, run their operation at each `MPI_Start`, as MPI-5.0 Sections 3.9 and 6.13 describe. A persistent request is inactive until it is started and again after each completion, so the completion functions skip it. Starting an active request, or one that is not persistent, gives `MPI_ERR_REQUEST`.

* **Partitioned Communication**: `MPI_Psend_init` and `MPI_Precv_init` match at initialization, in the order of the calls, as MPI-5.0 Section 4.2.1 requires; the two sides may use different numbers of partitions and different datatypes. `MPI_Pready`, `MPI_Pready_range` and `MPI_Pready_list` copy their partitions at once, and a receive partition arrives as soon as the send partitions it overlaps are ready and both requests are started. A send completes when its receive has taken every partition. Waiting for a partitioned request that cannot complete, such as a receive whose send partitions are not all ready, returns `MPI_ERR_OTHER`, as for point-to-point calls.

* **Generalized Requests**: `MPI_Grequest_start` stores the three callbacks, and the request stays pending until `MPI_Grequest_complete`. As MPI-5.0 Section 13.2 specifies, a completion function runs the query callback and then the free callback, `MPI_Request_get_status` runs only the query callback, `MPI_Cancel` passes whether the request is complete, and `MPI_Request_free` of a pending request defers the free callback to `MPI_Grequest_complete`. The calls return the errors of the callbacks they run, and every completion and status function rejects a copy of a request that has been completed or freed with `MPI_ERR_REQUEST`. The stub provides only `MPI_THREAD_SINGLE`, and no other thread can complete a request during a wait. Waiting for a pending generalized request therefore returns `MPI_ERR_OTHER`.

* **Virtual Topologies**: Cartesian, graph, and distributed-graph communicators store their topology, and neighbourhood collectives fill the receive blocks in the order MPI-5.0 §9.6.2 defines. `MPI_Dims_create` searches the divisors of the node count for the most balanced dimensions, as the standard asks. The simpler rule of giving each prime factor to the smallest dimension misses that split for some counts: for 180 nodes it gives 18 × 10 instead of 15 × 12. Träff and Lübbe found such violations in common MPI libraries and describe a divisor search of this kind: J. L. Träff and F. D. Lübbe, ["Specification guideline violations by MPI_Dims_create"](https://doi.org/10.1145/2802658.2802677), Proc. 22nd European MPI Users' Group Meeting (EuroMPI '15), ACM, 2015.

* **File I/O**: Files are read and written with POSIX `pread` and `pwrite`, through the view of MPI-5.0 Section 14.3: the displacement, the etype, and a filetype whose copies tile the file, so that filetypes with gaps place the data where a real MPI would. The individual and the shared file pointer, `MPI_File_seek` and `MPI_File_get_byte_offset` count etypes of the view. The collective, ordered and split collective accesses work like the individual ones, and the nonblocking ones finish at once and return a completed request with the status. The access mode, atomicity, `MPI_MODE_APPEND`, `MPI_MODE_DELETE_ON_CLOSE` and `MPI_MODE_SEQUENTIAL` follow Section 14.2, and errors of the file system map to the error classes of Section 14.7. The stub stores data natively only: `"native"`, `"internal"` and representations registered without conversion functions; `"external32"` gives `MPI_ERR_UNSUPPORTED_DATAREP`.

* **Info Objects and Names**: Info objects store every (key, value) pair they are given, as MPI-5.0 Chapter 10 requires. Because the stub acts on no hint, each `*_get_info` function returns a new, empty info object. `MPI_INFO_ENV` holds `command`, `argv` and `maxprocs`, and `MPI_Abi_get_info` reports the sizes of `MPI_Aint`, `MPI_Count` and `MPI_Offset`. Communicators, datatypes and windows keep the names set on them; predefined objects are named after their handles.

* **Attribute Caching**: Communicators, datatypes and windows cache attributes, as MPI-5.0 Section 7.7 specifies. `MPI_Comm_dup` and `MPI_Type_dup` copy an attribute only when its copy callback asks for it. The delete callback runs when an attribute is replaced or deleted, or when its object is freed. `MPI_Finalize` first deletes the attributes of `MPI_COMM_SELF`, the most recently set first. An error from a callback is returned by the call that ran it.

* **Error Handling**: Every error is returned to the caller; no MPI function calls an error handler when it fails. The `MPI_*_call_errhandler` functions call the handler attached to the object: a user function, `MPI_ERRORS_RETURN`, or `MPI_ERRORS_ARE_FATAL` and `MPI_ERRORS_ABORT`, which print the error string and end the process. Each object reports the handler MPI-5.0 Chapter 9 prescribes: the predefined communicators and new windows start with `MPI_ERRORS_ARE_FATAL`, a new communicator inherits the handler of the one it is made from, and a new file gets the handler of `MPI_FILE_NULL`. Error classes, codes and strings can be added and removed, and `MPI_LASTUSEDCODE` gives the largest error class. Communicator functions, point-to-point calls, attribute and name functions, and packing return `MPI_ERR_COMM` for a null or freed communicator; collectives do not check their communicator yet. Null and freed sessions, windows, files and error handlers give the matching error class, and so does `MPI_GROUP_NULL`.

* **Groups**: A group either is `MPI_GROUP_EMPTY` or holds the one process. Every group function whose result is empty returns `MPI_GROUP_EMPTY`, and a communicator made from it is `MPI_COMM_NULL`.

* **Sessions**: `MPI_Session_init` makes a session with the given error handler. Its process sets are `"mpi://WORLD"` and `"mpi://SELF"`, which both hold the one process.

## 📜 License

This project is licensed under the MIT License - see the [LICENSE](https://www.google.com/search?q=LICENSE) file for details.
