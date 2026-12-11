#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mpi.h"
#include "check.h"

void test_init_and_comm() {
    printf("Running Initialization & Communicator Tests...\n");
    int argc = 0;
    char **argv = NULL;
    int provided;

    // MPI_Initialized and MPI_Finalized may be called before MPI_Init.
    int init_flag = -1, final_flag = -1;
    CHECK_MPI(MPI_Initialized(&init_flag));
    CHECK(init_flag == 0);
    CHECK_MPI(MPI_Finalized(&final_flag));
    CHECK(final_flag == 0);

    // The stub is not thread compliant, so it grants MPI_THREAD_SINGLE whatever is required
    // (MPI-5.0 Sec. 11.2.1).
    CHECK_MPI(MPI_Init_thread(&argc, &argv, MPI_THREAD_MULTIPLE, &provided));
    CHECK(provided == MPI_THREAD_SINGLE);

    // MPI_Query_thread reports the level granted by MPI_Init_thread.
    int queried = -1;
    CHECK_MPI(MPI_Query_thread(&queried));
    CHECK(queried == provided);

    CHECK_MPI(MPI_Initialized(&init_flag));
    CHECK(init_flag == 1);
    CHECK_MPI(MPI_Finalized(&final_flag));
    CHECK(final_flag == 0);

    int rank, size;
    CHECK_MPI(MPI_Comm_rank(MPI_COMM_WORLD, &rank));
    CHECK_MPI(MPI_Comm_size(MPI_COMM_WORLD, &size));
    
    CHECK(rank == 0);
    CHECK(size == 1);
    printf("  [OK] Initialization & Communicators\n");
}

void test_point_to_point() {
    printf("Running Point-to-Point Tests...\n");
    int send_val = 42;
    int recv_val = 0;
    MPI_Request send_req, recv_req;
    MPI_Status status;

    // Non-blocking self send/recv: both return real requests that must be completed.
    CHECK_MPI(MPI_Isend(&send_val, 1, MPI_INT, 0, 0, MPI_COMM_WORLD, &send_req));
    CHECK_MPI(MPI_Irecv(&recv_val, 1, MPI_INT, 0, 0, MPI_COMM_WORLD, &recv_req));

    CHECK_MPI(MPI_Wait(&send_req, MPI_STATUS_IGNORE));
    CHECK(send_req == MPI_REQUEST_NULL); // Completed requests are set to MPI_REQUEST_NULL

    CHECK_MPI(MPI_Wait(&recv_req, &status));
    CHECK(recv_req == MPI_REQUEST_NULL);
    CHECK(recv_val == 42);
    CHECK(status.MPI_SOURCE == 0);
    CHECK(status.MPI_TAG == 0);

    // Sending to self and replacing leaves the value unchanged.
    CHECK_MPI(MPI_Sendrecv_replace(&send_val, 1, MPI_INT, 0, 0, 0, 0, MPI_COMM_WORLD, &status));
    CHECK(status.MPI_SOURCE == 0);
    CHECK(send_val == 42);

    printf("  [OK] Point-to-Point\n");
}

void test_collectives() {
    printf("Running Collectives Tests...\n");
    const int data[5] = {1, 2, 3, 4, 5};
    int buf[5] = {1, 2, 3, 4, 5};
    int recv[5] = {0};
    MPI_Request req;

    CHECK_MPI(MPI_Bcast(buf, 5, MPI_INT, 0, MPI_COMM_WORLD));
    CHECK(memcmp(buf, data, sizeof(data)) == 0);

    // Blocking reduce: with one rank, MPI_SUM is the identity.
    CHECK_MPI(MPI_Allreduce(data, recv, 5, MPI_INT, MPI_SUM, MPI_COMM_WORLD));
    CHECK(memcmp(recv, data, sizeof(data)) == 0);

    // MPI-3 non-blocking collectives (crucial for DOLFINx) return a request to complete.
    memset(recv, 0, sizeof(recv));
    CHECK_MPI(MPI_Iallreduce(data, recv, 5, MPI_INT, MPI_SUM, MPI_COMM_WORLD, &req));
    CHECK_MPI(MPI_Wait(&req, MPI_STATUS_IGNORE));
    CHECK(req == MPI_REQUEST_NULL);
    CHECK(memcmp(recv, data, sizeof(data)) == 0);

    // Scatter/Gather
    memset(recv, 0, sizeof(recv));
    CHECK_MPI(MPI_Igather(data, 5, MPI_INT, recv, 5, MPI_INT, 0, MPI_COMM_WORLD, &req));
    CHECK_MPI(MPI_Wait(&req, MPI_STATUS_IGNORE));
    CHECK(req == MPI_REQUEST_NULL);
    CHECK(memcmp(recv, data, sizeof(data)) == 0);

    memset(recv, 0, sizeof(recv));
    CHECK_MPI(MPI_Iscatter(data, 5, MPI_INT, recv, 5, MPI_INT, 0, MPI_COMM_WORLD, &req));
    CHECK_MPI(MPI_Wait(&req, MPI_STATUS_IGNORE));
    CHECK(req == MPI_REQUEST_NULL);
    CHECK(memcmp(recv, data, sizeof(data)) == 0);

    printf("  [OK] Collectives\n");
}

void test_attribute_caching() {
    printf("Running Attribute Caching Tests (PETSc requirements)...\n");
    int flag;
    void *val_ptr;

    // Test Built-in Attributes
    CHECK_MPI(MPI_Comm_get_attr(MPI_COMM_WORLD, MPI_TAG_UB, &val_ptr, &flag));
    CHECK(flag == 1);
    CHECK(*(int*)val_ptr > 0);

    CHECK_MPI(MPI_Comm_get_attr(MPI_COMM_WORLD, MPI_WTIME_IS_GLOBAL, &val_ptr, &flag));
    CHECK(flag == 1);
    CHECK(*(int*)val_ptr == 1);

    // Test Custom Attribute Storage. Only a keyval from MPI_Comm_create_keyval is valid.
    int custom_key = MPI_KEYVAL_INVALID;
    long custom_data = 9999;
    CHECK_MPI(MPI_Comm_create_keyval(MPI_COMM_NULL_COPY_FN, MPI_COMM_NULL_DELETE_FN, &custom_key, NULL));

    CHECK_MPI(MPI_Comm_set_attr(MPI_COMM_WORLD, custom_key, (void*)&custom_data));
    CHECK_MPI(MPI_Comm_get_attr(MPI_COMM_WORLD, custom_key, &val_ptr, &flag));
    CHECK(flag == 1);
    CHECK(*(long*)val_ptr == 9999);

    // Delete Attribute
    CHECK_MPI(MPI_Comm_delete_attr(MPI_COMM_WORLD, custom_key));
    CHECK_MPI(MPI_Comm_get_attr(MPI_COMM_WORLD, custom_key, &val_ptr, &flag));
    CHECK(flag == 0); // Should be gone
    CHECK_MPI(MPI_Comm_free_keyval(&custom_key));
    CHECK(custom_key == MPI_KEYVAL_INVALID);

    printf("  [OK] Attribute Caching\n");
}

void test_file_io() {
    printf("Running File I/O Tests (HDF5 requirements)...\n");
    MPI_File fh;
    const char* filename = "test_mpi_io.tmp";
    char write_data[] = "MPI_STUB_IO_TEST";
    char read_data[32] = {0};
    MPI_Status status;

    // Open (Create)
    CHECK_MPI(MPI_File_open(MPI_COMM_WORLD, filename, MPI_MODE_CREATE | MPI_MODE_RDWR, MPI_INFO_NULL, &fh));
    
    // Write at offset
    CHECK_MPI(MPI_File_write_at(fh, 0, write_data, strlen(write_data), MPI_CHAR, &status));
    
    // Read at offset
    CHECK_MPI(MPI_File_read_at(fh, 0, read_data, strlen(write_data), MPI_CHAR, &status));
    CHECK(strcmp(write_data, read_data) == 0);
    
    // Close & Delete
    CHECK_MPI(MPI_File_close(&fh));
    CHECK_MPI(MPI_File_delete(filename, MPI_INFO_NULL));

    printf("  [OK] File I/O\n");
}

void test_finalize() {
    printf("Running Finalize Tests...\n");
    CHECK_MPI(MPI_Finalize());

    int final_flag = 0;
    CHECK_MPI(MPI_Finalized(&final_flag));
    CHECK(final_flag == 1);

    // MPI_Initialized stays true after MPI_Finalize.
    int init_flag = 0;
    CHECK_MPI(MPI_Initialized(&init_flag));
    CHECK(init_flag == 1);

    printf("  [OK] Finalize\n");
}

int main(int argc, char** argv) {
    printf("=== Starting MPI Stub Test Suite ===\n");
    
    test_init_and_comm();
    test_point_to_point();
    test_collectives();
    test_attribute_caching();
    test_file_io();
    test_finalize();

    printf("=== All Tests Passed Successfully! ===\n");
    return 0;
}