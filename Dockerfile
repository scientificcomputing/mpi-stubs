FROM ubuntu:26.04 AS dev-env

ARG HDF5_VERSION=2.0.0
ARG NUMPY_VERSION=2.3.5
ARG PETSC_VERSION=3.26.2
ARG SCOTCH_VERSION=7.0.15
ARG SLEPC_VERSION=3.26.1
# PETSc 3.26 downloads SuperLU_DIST 9.2.1, but DOLFINx needs at least 9.3.2.
# PETSc main downloads 9.3.2; drop this override once a PETSc release does.
ARG SUPERLU_DIST_VERSION=9.3.2
ARG SPDLOG_VERSION=1.16.0
# The FEniCS components are pinned to commits that build and pass the DOLFINx
# tests together against mpi-stubs. UFL and FFCx are pinned to the commits just
# before the dP (vertex) -> dp (peak) rename (UFL #538, FFCx #907), which DOLFINx
# main has not caught up with yet. Update all four refs together.
ARG BASIX_REF=1b6759c3516df4cab86bc4b7a2f0166dc7e7ae3e
ARG UFL_REF=88be4cca6bb2026d66f383cc585213464ce2007e
ARG FFCX_REF=1fa0a4ed8dab314ec6cca64494b36db4c249591e
ARG DOLFINX_REF=ec813fe02b727264d9a9cebb7a0865a4bd3e4567

# Compiler optimisation flags for SLEPc and PETSc.
ARG PETSC_SLEPC_OPTFLAGS="-O2"
ARG PETSC_SLEPC_DEBUGGING="yes"
ARG BUILD_NP=4

WORKDIR /tmp

ENV OPENBLAS_NUM_THREADS=1 \
    OPENBLAS_VERBOSE=0 \
    DEBIAN_FRONTEND=noninteractive

# --- 1. Base APT Dependencies ---
RUN apt-get -qq update && \
    apt-get -yq --with-new-pkgs -o Dpkg::Options::="--force-confold" upgrade && \
    apt-get -y install \
    cmake g++ gfortran \
    libboost-dev liblapack-dev libopenblas-dev libpugixml-dev \
    ninja-build pkg-config python3-dev python3-pip python3-venv \
    catch2 git graphviz libeigen3-dev valgrind wget \
    libmetis-dev bison flex && \
    apt-get clean && \
    rm -rf /var/lib/apt/lists/* /tmp/* /var/tmp/*

# --- 2. Build and Install the MPI Stub ---
ENV STUBS_DIR=/opt/mpistubs
# Inject stub wrappers directly into PATH so all downstream builds find mpicc naturally
ENV PATH="${STUBS_DIR}/bin:${PATH}"

COPY . /tmp/mpi-stubs
RUN cd /tmp/mpi-stubs && \
    cmake -B build -S . -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=${STUBS_DIR} && \
    cmake --build build -j ${BUILD_NP} && \
    cmake --install build && \
    ldconfig ${STUBS_DIR}/lib && \
    rm -rf /tmp/*

# --- 3. Python Virtual Environment ---
ENV VIRTUAL_ENV=/dolfinx-env
ENV PATH=/dolfinx-env/bin:$PATH
RUN python3 -m venv ${VIRTUAL_ENV} && \
    pip install --no-cache-dir --upgrade pip "setuptools<74" wheel && \
    pip install --no-cache-dir cython numpy==${NUMPY_VERSION}

# Install mpi4py against our stub
RUN env MPICC="${STUBS_DIR}/bin/mpicc" \
    pip install --no-cache-dir --no-build-isolation --no-binary mpi4py mpi4py

RUN python3 -c "from mpi4py import MPI; print(MPI.Get_version())" && \
    python3 -c "import numpy; print(numpy.__version__)"

# --- 4. System Libraries (spdlog, HDF5, PT-Scotch) ---
RUN wget -nc --quiet https://github.com/gabime/spdlog/archive/refs/tags/v${SPDLOG_VERSION}.tar.gz && \
    tar xfz v${SPDLOG_VERSION}.tar.gz && \
    cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -DSPDLOG_BUILD_SHARED=ON -DSPDLOG_BUILD_PIC=ON -B build-dir -S spdlog-${SPDLOG_VERSION} && \
    cmake --build build-dir && cmake --install build-dir && rm -rf /tmp/*

# HDF5 uses our mpicc natively because it is in the PATH
RUN wget -nc --quiet https://github.com/HDFGroup/hdf5/archive/refs/tags/hdf5_${HDF5_VERSION}.tar.gz && \
    tar xfz hdf5_${HDF5_VERSION}.tar.gz && \
    cmake -G Ninja -DCMAKE_INSTALL_PREFIX=/usr/local -DCMAKE_BUILD_TYPE=Release \
          -DHDF5_ENABLE_PARALLEL=on -DHDF5_ENABLE_Z_LIB_SUPPORT=on \
          -DCMAKE_C_COMPILER=mpicc -DCMAKE_CXX_COMPILER=mpicxx \
          -B build-dir -S hdf5-hdf5_${HDF5_VERSION} && \
    cmake --build build-dir && cmake --install build-dir && rm -rf /tmp/*

# PT-Scotch is built here, not by PETSc, so that SuperLU_DIST can use its ParMETIS
# compatibility library for ParMETIS ordering, which DOLFINx requires. PETSc's own
# PT-Scotch build prefixes the compatibility symbols (SCOTCH_ParMETIS_V3_NodeND), which
# SuperLU_DIST cannot link against. parmetis.h goes into its own directory, so that
# Scotch's metis.h does not shadow the METIS header from libmetis-dev.
RUN wget -nc --quiet https://gitlab.inria.fr/scotch/scotch/-/archive/v${SCOTCH_VERSION}/scotch-v${SCOTCH_VERSION}.tar.gz && \
    tar xfz scotch-v${SCOTCH_VERSION}.tar.gz && \
    cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr/local -DBUILD_SHARED_LIBS=ON \
          -DCMAKE_C_COMPILER=mpicc -DINTSIZE=32 -DTHREADS=OFF -DMPI_THREAD_MULTIPLE=OFF \
          -DBUILD_PTSCOTCH=ON -DBUILD_LIBSCOTCHMETIS=ON -DBUILD_LIBESMUMPS=ON \
          -DINSTALL_METIS_HEADERS=OFF -DSCOTCH_METIS_PREFIX=OFF -DBUILD_FORTRAN=OFF -DENABLE_TESTS=OFF \
          -B build-dir -S scotch-v${SCOTCH_VERSION} && \
    cmake --build build-dir && cmake --install build-dir && \
    install -D -m 644 build-dir/src/include/parmetis.h /usr/local/include/scotch-parmetis/parmetis.h && \
    ldconfig && rm -rf /tmp/*

# --- 5. Install PETSc (Single Arch: real64-32) ---
ENV PETSC_DIR=/usr/local/petsc 
ENV SLEPC_DIR=/usr/local/slepc

RUN git clone --depth=1 -b v${PETSC_VERSION} https://gitlab.com/petsc/petsc.git ${PETSC_DIR} && \
    cd ${PETSC_DIR} && \
    ./configure \
    PETSC_ARCH=linux-gnu-real64-32 \
    --COPTFLAGS="${PETSC_SLEPC_OPTFLAGS}" \
    --CXXOPTFLAGS="${PETSC_SLEPC_OPTFLAGS}" \
    --FOPTFLAGS="${PETSC_SLEPC_OPTFLAGS}" \
    --with-64-bit-indices=no \
    --with-debugging="${PETSC_SLEPC_DEBUGGING}" \
    --with-fortran-bindings=no \
    --with-shared-libraries \
    --with-mpi-dir="${STUBS_DIR}" \
    --with-scalar-type=real \
    --with-precision=double \
    --with-metis \
    --with-parmetis=0 \
    --with-ptscotch-include=/usr/local/include \
    --with-ptscotch-lib="-L/usr/local/lib -lptesmumps -lptscotchparmetisv3 -lptscotch -lptscotcherr -lesmumps -lscotch -lscotcherr" \
    --download-mumps-avoid-mpi-in-place \
    --download-mumps \
    --download-scalapack \
    --download-superlu_dist \
    --download-superlu_dist-commit=v${SUPERLU_DIST_VERSION} \
    --download-superlu_dist-cmake-arguments="-DTPL_ENABLE_PARMETISLIB=ON -DTPL_PARMETIS_INCLUDE_DIRS=/usr/local/include/scotch-parmetis -DTPL_PARMETIS_LIBRARIES='-L/usr/local/lib;-lptscotchparmetisv3;-lptscotch;-lptscotcherr;-lscotch;-lscotcherr;-lmetis'" && \
    make PETSC_ARCH=linux-gnu-real64-32 all && \
    cd src/binding/petsc4py && \
    PETSC_ARCH=linux-gnu-real64-32 pip -v install --no-cache-dir --no-build-isolation . && \
    cd ${PETSC_DIR} && \
    rm -rf **/tests/ **/obj/ **/externalpackages/ CTAGS RDict.log TAGS docs/ share/ src/ systems/ /tmp/*

# --- 6. Install SLEPc (Single Arch: real64-32) ---
RUN git clone --depth=1 -b v${SLEPC_VERSION} https://gitlab.com/slepc/slepc.git ${SLEPC_DIR} && \
    cd ${SLEPC_DIR} && \
    export PETSC_ARCH=linux-gnu-real64-32 && \
    ./configure && \
    make && \
    cd src/binding/slepc4py && \
    PETSC_ARCH=linux-gnu-real64-32 pip -v install --no-cache-dir --no-build-isolation . && \
    cd ${SLEPC_DIR} && \
    rm -rf CTAGS TAGS docs/ src/ **/obj/ **/test/ /tmp/*


# --- 7. FEniCSx Toolchain (Basix, UFL, FFCx) ---
# ARG DOLFINX_CMAKE_BUILD_TYPE="Release"
ARG DOLFINX_CMAKE_BUILD_TYPE="Developer"
ENV PETSC_ARCH=linux-gnu-real64-32

RUN git clone https://github.com/FEniCS/basix.git /tmp/basix && \
    cd /tmp/basix && git checkout -q ${BASIX_REF} && cd cpp && \
    cmake -G Ninja -DCMAKE_BUILD_TYPE=${DOLFINX_CMAKE_BUILD_TYPE} \
    -DCMAKE_C_COMPILER=mpicc -DCMAKE_CXX_COMPILER=mpicxx \
    -B build-dir -S . && \
    cmake --build build-dir && cmake --install build-dir && \
    cd ../python && pip install --no-cache-dir . && \
    rm -rf /tmp/*

RUN git clone https://github.com/FEniCS/ufl.git /tmp/ufl && \
    cd /tmp/ufl && git checkout -q ${UFL_REF} && pip install --no-cache-dir . && \
    git clone https://github.com/FEniCS/ffcx.git /tmp/ffcx && \
    cd /tmp/ffcx && git checkout -q ${FFCX_REF} && pip install --no-cache-dir . && \
    rm -rf /tmp/*

    
# --- 8. Build DOLFINx (from local repository context) ---
RUN git clone https://github.com/FEniCS/dolfinx.git /dolfinx && \
    git -C /dolfinx checkout -q ${DOLFINX_REF}
# We explicitly override FindMPI variables so CMake doesn't try to invoke `mpicc --showme`
RUN cd /dolfinx/cpp && \
    PETSC_ARCH=linux-gnu-real64-32 cmake -G Ninja -DCMAKE_INSTALL_PREFIX=/usr/local/dolfinx-real \
          -DCMAKE_BUILD_TYPE=${DOLFINX_CMAKE_BUILD_TYPE} \
          -DCMAKE_C_COMPILER=mpicc -DCMAKE_CXX_COMPILER=mpicxx \
          -DPETSC_DIR=/usr/local/petsc \
          -DDOLFINX_ENABLE_PETSC=ON -DDOLFINX_ENABLE_SLEPC=ON -DDOLFINX_ENABLE_SCOTCH=ON -DDOLFINX_ENABLE_SUPERLU_DIST=ON \
          -DDOLFINX_ENABLE_KAHIP=OFF -DDOLFINX_ENABLE_ADIOS2=OFF \
          -B build-dir -S . && \
    cmake --build build-dir -j ${BUILD_NP} && \
    cmake --install build-dir && \
    cd ../python && \
    pip install --no-cache-dir scikit-build-core && \
    python -m scikit_build_core.build requires | python -c "import sys, json; print(' '.join(json.load(sys.stdin)))" | xargs pip install --no-cache-dir && \
    PETSC_ARCH=linux-gnu-real64-32 CC=mpicc CXX=mpicxx pip install \
        --config-settings=cmake.define.CMAKE_C_COMPILER=mpicc \
        --config-settings=cmake.define.CMAKE_CXX_COMPILER=mpicxx \
        --config-settings=cmake.build-type="${DOLFINX_CMAKE_BUILD_TYPE}" --config-settings=install.strip=false --no-build-isolation --check-build-dependencies \
        --target /usr/local/dolfinx-real/lib/python${PYTHON_VERSION}/dist-packages --no-dependencies --no-cache-dir '.' && \
    rm -rf /dolfinx/cpp/build-dir

ENV PKG_CONFIG_PATH=/usr/local/dolfinx-real/lib/pkgconfig:$PKG_CONFIG_PATH \
    CMAKE_PREFIX_PATH=/usr/local/dolfinx-real/lib/cmake:$CMAKE_PREFIX_PATH \
    PETSC_ARCH=linux-gnu-real64-32 \
    PYTHONPATH=/usr/local/dolfinx-real/lib/python${PYTHON_VERSION}/dist-packages:$PYTHONPATH \
    LD_LIBRARY_PATH=/usr/local/dolfinx-real/lib:$LD_LIBRARY_PATH

WORKDIR /root