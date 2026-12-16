#!/bin/sh
# Tests of the stub's mpiexec, cmake/mpiexec.in. Usage: test_mpiexec.sh MPIEXEC
# The program under mpiexec is "sh -c", which prints its arguments, an environment variable or
# its working directory, so each case can check what mpiexec passed on.
mpiexec=$1
failed=0
args='printf "%s|" "$@"'

# ok NAME EXPECTED_OUTPUT COMMAND...: the command succeeds and prints EXPECTED_OUTPUT.
ok() {
  name=$1 expected=$2
  shift 2
  got=$("$@" 2> /dev/null)
  status=$?
  if [ "$status" -ne 0 ]; then
    echo "FAIL $name: exit status $status"; failed=1
  elif [ "$got" != "$expected" ]; then
    echo "FAIL $name: printed '$got', expected '$expected'"; failed=1
  else
    echo "ok   $name"
  fi
}
# fails NAME MESSAGE COMMAND...: the command fails, runs nothing and says MESSAGE on stderr.
fails() {
  name=$1 message=$2
  shift 2
  if out=$("$@" 2>&1 > /dev/null); then
    echo "FAIL $name: succeeded"; failed=1
  else
    case "$out" in
      *"$message"*) echo "ok   $name" ;;
      *) echo "FAIL $name: said '$out', expected '$message'"; failed=1 ;;
    esac
  fi
}

# One process, and the program's own arguments, options included, pass unchanged.
ok "-n 1" "a|-n|4|" "$mpiexec" -n 1 sh -c "$args" x a -n 4
ok "-np 1" "a|" "$mpiexec" -np 1 sh -c "$args" x a
ok "--np=1" "a|" "$mpiexec" --np=1 sh -c "$args" x a
ok "-c 1 (Open MPI)" "a|" "$mpiexec" -c 1 sh -c "$args" x a
ok "no -n" "a|" "$mpiexec" sh -c "$args" x a
ok "-- ends the options" "-n|" "$mpiexec" -n 1 -- sh -c "$args" x -n

# More than one process, or an MPMD launch, is an error unless MPI_STUBS_IGNORE_NP is set.
fails "-n 4" "4 were asked for" "$mpiexec" -n 4 sh -c "echo ran"
fails "--n=2" "2 were asked for" "$mpiexec" --n=2 sh -c "echo ran"
fails "-n 0" "0 were asked for" "$mpiexec" -n 0 sh -c "echo ran"
fails "-n x" "is not a number" "$mpiexec" -n x sh -c "echo ran"
fails "MPMD before the program" "MPMD" "$mpiexec" : sh -c "echo ran"
fails "MPMD after the program" "MPMD" "$mpiexec" -n 1 sh -c "echo ran" : -n 1 sh -c "echo ran"
fails "no program" "no program" "$mpiexec" -n 1
ok "-n 4 with MPI_STUBS_IGNORE_NP=1" "ran" env MPI_STUBS_IGNORE_NP=1 "$mpiexec" -n 4 sh -c "echo ran"

# The environment and the working directory.
ok "-genv" "1" "$mpiexec" -genv STUB_TEST 1 sh -c 'echo "$STUB_TEST"'
ok "-env" "two words" "$mpiexec" -env STUB_TEST "two words" sh -c 'echo "$STUB_TEST"'
ok "-x NAME=VALUE" "3" "$mpiexec" -x STUB_TEST=3 sh -c 'echo "$STUB_TEST"'
ok "-x NAME" "4" env STUB_TEST=4 "$mpiexec" -x STUB_TEST sh -c 'echo "$STUB_TEST"'
fails "-genv with a bad name" "not a variable name" "$mpiexec" -genv "A-B" 1 sh -c "echo ran"
ok "-wdir" "/" "$mpiexec" -wdir / sh -c pwd

# Options with a value skip it, so the program is still found; other options are ignored.
ok "-host h -ppn 1" "a|" "$mpiexec" -host h -ppn 1 -n 1 sh -c "$args" x a
ok "--map-by, --bind-to, --mca" "a|" "$mpiexec" --map-by core --bind-to none --mca btl self -n 1 sh -c "$args" x a
ok "--oversubscribe" "a|" "$mpiexec" --oversubscribe -n 1 sh -c "$args" x a

exit $failed
