# Sourced by the test scripts. Every program they start gets a time limit of its
# own, so that one that hangs is one failed test and the rest still run. There is
# no limit on a whole suite: it would stop a slow run as it does a hung one.
#
# limited COMMAND...: run it, and stop it after TEST_TIMEOUT seconds (default 120,
# many times what the slowest test needs; 0 lifts the limit).
# timed_out STATUS: whether that exit status of `limited` says it was stopped.
export TEST_TIMEOUT="${TEST_TIMEOUT:-120}"
if [ "$TEST_TIMEOUT" = 0 ]; then LIMITER=none
elif command -v timeout >/dev/null; then LIMITER=timeout
elif command -v gtimeout >/dev/null; then LIMITER=gtimeout
else LIMITER=perl           # macOS has no timeout; an alarm outlives the exec
fi
export LIMITER

limited() {
    case "$LIMITER" in
        none) "$@" ;;
        perl) perl -e 'alarm shift; exec @ARGV or exit 127' "$TEST_TIMEOUT" "$@" ;;
        *) "$LIMITER" -k 5 "$TEST_TIMEOUT" "$@" ;;
    esac
}
timed_out() { [ "$LIMITER" != none ] && { [ "$1" = 124 ] || [ "$1" = 142 ]; }; }
export -f limited timed_out
