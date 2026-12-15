! MPI_ADDRESS_KIND, MPI_OFFSET_KIND and MPI_COUNT_KIND must give integers as wide as the C types
! MPI_Aint, MPI_Offset and MPI_Count, whose sizes depend on the target (MPI_Aint has 4 bytes on
! wasm32). The test checks the kinds of mpif.h and of the mpi module against the sizes that
! test_fortran_kinds_c.c reads from mpi.h.
module c_sizes
  use, intrinsic :: iso_c_binding, only: c_int
  implicit none
  interface
    integer(c_int) function c_sizeof_aint() bind(C, name="c_sizeof_aint")
      import :: c_int
    end function c_sizeof_aint
    integer(c_int) function c_sizeof_offset() bind(C, name="c_sizeof_offset")
      import :: c_int
    end function c_sizeof_offset
    integer(c_int) function c_sizeof_count() bind(C, name="c_sizeof_count")
      import :: c_int
    end function c_sizeof_count
  end interface
contains
  subroutine check(what, fortran_bytes, c_bytes, failed)
    character(len=*), intent(in) :: what
    integer, intent(in) :: fortran_bytes, c_bytes
    logical, intent(inout) :: failed
    if (fortran_bytes /= c_bytes) then
      print '(a, a, i0, a, i0, a)', what, ": ", fortran_bytes, " bytes, but the C type has ", &
        c_bytes, " bytes"
      failed = .true.
    end if
  end subroutine check
end module c_sizes

subroutine check_mpif_h(failed)
  use c_sizes
  implicit none
  include 'mpif.h'
  logical, intent(inout) :: failed
  integer(MPI_ADDRESS_KIND) :: a
  integer(MPI_OFFSET_KIND) :: o
  integer(MPI_COUNT_KIND) :: c
  call check("mpif.h MPI_ADDRESS_KIND", storage_size(a) / 8, c_sizeof_aint(), failed)
  call check("mpif.h MPI_OFFSET_KIND", storage_size(o) / 8, c_sizeof_offset(), failed)
  call check("mpif.h MPI_COUNT_KIND", storage_size(c) / 8, c_sizeof_count(), failed)
end subroutine check_mpif_h

subroutine check_mpi_module(failed)
  use c_sizes
  use mpi
  implicit none
  logical, intent(inout) :: failed
  integer(MPI_ADDRESS_KIND) :: a
  integer(MPI_OFFSET_KIND) :: o
  integer(MPI_COUNT_KIND) :: c
  call check("mpi module MPI_ADDRESS_KIND", storage_size(a) / 8, c_sizeof_aint(), failed)
  call check("mpi module MPI_OFFSET_KIND", storage_size(o) / 8, c_sizeof_offset(), failed)
  call check("mpi module MPI_COUNT_KIND", storage_size(c) / 8, c_sizeof_count(), failed)
end subroutine check_mpi_module

program test_fortran_kinds
  implicit none
  logical :: failed
  failed = .false.
  call check_mpif_h(failed)
  call check_mpi_module(failed)
  if (failed) error stop 1
  print '(a)', "MPI_ADDRESS_KIND, MPI_OFFSET_KIND and MPI_COUNT_KIND match the C types"
end program test_fortran_kinds
