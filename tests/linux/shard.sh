# Shards of check L: LINUX_TEST_SHARD=I/N runs only the I-th of N shards of its tests, so that N
# machines run them at once (ci.yml's hosted jobs; runtime/refactor/53-merge-queue.md, section 6).
# Sourced by tests/linux/run.sh and by runtime/tools/check_build.sh (check L's steps beside the
# guests: the migration by hand, the coding agent, the installer, the debugger's server).
#
# Each shard builds everything and runs the tests whose key falls to it: the CRC of the key
# (POSIX cksum, the same on every system), modulo N, plus 1. The caller chooses the keys: run.sh
# keys a test by its family or group, so that tests that share files are in one shard. Every test
# is in exactly one shard, and which one does not change when other tests are added. Unset (or
# 1/1), a run has every test.
#
#   . tests/linux/shard.sh
#   linux_shard_init || exit 2         # checks LINUX_TEST_SHARD; says what is wrong with it
#   linux_shard_has KEY                # whether this shard runs the test (or step) KEY
#
# Every variable here starts with linux_shard_.

linux_shard_init() {
    linux_shard_index=1 linux_shard_count=1
    [ -n "${LINUX_TEST_SHARD:-}" ] || return 0
    case $LINUX_TEST_SHARD in
    [1-9]*/[1-9]*)
        linux_shard_index=${LINUX_TEST_SHARD%/*} linux_shard_count=${LINUX_TEST_SHARD#*/}
        case $linux_shard_index$linux_shard_count in *[!0-9]*) linux_shard_count=0 ;; esac
        ;;
    *) linux_shard_count=0 ;;
    esac
    if [ "$linux_shard_count" -lt 1 ] || [ "$linux_shard_index" -gt "$linux_shard_count" ]; then
        printf 'LINUX_TEST_SHARD=%s: expected I/N with 1 <= I <= N\n' "$LINUX_TEST_SHARD" >&2
        return 1
    fi
}

linux_shard_has() { # key
    [ "$linux_shard_count" -gt 1 ] || return 0
    linux_shard_sum=$(printf '%s' "$1" | cksum)
    [ $(( ${linux_shard_sum%% *} % linux_shard_count + 1 )) -eq "$linux_shard_index" ]
}
