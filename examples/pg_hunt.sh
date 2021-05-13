#!/bin/sh
#
# Record a random PostgreSQL workload through dsfs_record, then check crash
# recovery at many crash points with dsfs_explore.
#
# usage: pg_hunt.sh WORKDIR SEED STEPS POINTS SEEDS [-- replay options...]
#
# Environment:
#   PGBIN        directory containing initdb, pg_ctl, psql (default: PATH)
#   PGOPTIONS_EXTRA  extra server options for the recording, for example
#                "-c full_page_writes=off" (a positive control: the hunt
#                should find problems)
#   AROUND_SYNCS set to "" to use evenly spaced crash points instead of points
#                around fsyncs
#
# For example, with strict POSIX directory semantics and torn writes:
#
#   pg_hunt.sh /tmp/hunt 1 150 200 2 -- --writeback random \
#       --sector-size 512 --directory-writeback random
#
# Must be run as a user that can run PostgreSQL and mount FUSE file systems.

set -e

here=`cd \`dirname "$0"\`/.. && pwd`
work="$1"; seed="$2"; steps="$3"; points="$4"; seeds="$5"
shift 5
[ "$1" = "--" ] && shift
replay_args="${*:---writeback random --directory-writeback random}"
bin="${PGBIN:+$PGBIN/}"
port=$(( 30000 + seed % 1000 ))
work=`mkdir -p "$work" && cd "$work" && pwd`

# 1. Record.
mkdir -p "$work/mnt" "$work/under"
"$here/dsfs_record" "$work/mnt" "$work/under" "$work/dsfs.log"
trap 'fusermount -u "$work/mnt" 2> /dev/null || umount "$work/mnt" 2> /dev/null || true' EXIT
while [ ! -d "$work/mnt/.dsfs-mark" ] ; do sleep 0.1 ; done

${bin}initdb -k -D "$work/mnt/pgdata" -A trust > "$work/initdb.out" 2>&1
# initdb doesn't fsync the directory that it created pgdata in
python3 -c "import os; os.fsync(os.open('$work/mnt', os.O_RDONLY))"
${bin}pg_ctl -D "$work/mnt/pgdata" -l "$work/server.log" -w \
	-o "-k $work -p $port -c listen_addresses='' $PGOPTIONS_EXTRA" start > /dev/null
PGHOST="$work" PGPORT=$port PGBIN="$PGBIN" \
	"$here/examples/pg_fuzz_workload.sh" "$work/mnt" "$seed" "$steps"
${bin}pg_ctl -D "$work/mnt/pgdata" -m immediate stop > /dev/null
fusermount -u "$work/mnt" 2> /dev/null || umount "$work/mnt"
trap - EXIT
echo "recorded `wc -l < "$work/dsfs.log"` operations"

# 2. Explore, starting from the first acknowledged transaction.
from=`grep -n '^(mark "1")' "$work/dsfs.log" | cut -d: -f1`
cd "$work"
AMCHECK=1 \
IGNORE_PATTERN='could not open directory .base/[0-9]+.: No such file|some useless files may be left behind|page verification failed|invalid page in block [0-9]+ of relation base/[0-9]+/[0-9]+_fsm; zeroing out page' \
CHECK_QUERY="`cat "$here/examples/pg_fuzz_check.sql"`" \
MARKS_QUERY="select not exists (select m::int from marks except select seq from ledger)" \
	"$here/dsfs_explore" ${AROUND_SYNCS---around-syncs} --from "$from" \
	--points "$points" --seeds "$seeds" --workdir explore dsfs.log \
	"$here/examples/check_postgres.sh" -- $replay_args
