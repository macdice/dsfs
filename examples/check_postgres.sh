#!/bin/sh
#
# Example check command for dsfs_explore: start PostgreSQL on a replayed
# data directory, let crash recovery run, and then run a query that should
# return "t".
#
# usage: check_postgres.sh DIR
#
# Environment:
#   PGBIN          directory containing pg_ctl and psql (default: from PATH)
#   PGDATA_NAME    data directory within DIR (default: pgdata)
#   CHECK_QUERY    query that must return t (default: select true)
#   MARKS_QUERY    query that must return t, run after loading the marks
#                  logged before the crash ($DSFS_MARKS, see dsfs_record)
#                  into a temporary table marks(m text)
#   AMCHECK        if set, also run pg_amcheck on all databases, to look
#                  for corrupted tables and indexes
#   IGNORE_PATTERN server log lines matching this extended regular expression
#                  are not treated as problems
#
# Example, for a log that recorded pgbench (the balances must add up):
#
#   CHECK_QUERY="select (select sum(abalance) from pgbench_accounts) =
#                       (select coalesce(sum(delta), 0) from pgbench_history)" \
#   ./dsfs_explore --around-syncs --points 50 dsfs.log \
#       examples/check_postgres.sh
#
# Crashes before the workload created its tables will make a query like that
# fail.  Either use --from to start after that, or guard the query, e.g.:
#
#   select case when to_regclass('pgbench_history') is null then true
#          else (xpath('/row/ok/text()', query_to_xml('select ... as ok',
#                false, true, '')))[1]::text::boolean end

dir="$1"
pgdata="$dir/${PGDATA_NAME:-pgdata}"
query="${CHECK_QUERY:-select true}"
bin="${PGBIN:+$PGBIN/}"
port=$((20000 + ${DSFS_JOB:-0}))

if [ ! -d "$pgdata" ] ; then
	# Crashed before the data directory was durable; nothing to check.
	echo "no data directory"
	exit 0
fi
if [ ! -f "$pgdata/global/pg_control" ] ; then
	echo "no pg_control (crashed during initdb?)"
	exit 0
fi

rm -f "$pgdata/postmaster.pid"
# The socket goes in the replayed directory, so concurrent checks don't
# collide.
if ! ${bin}pg_ctl -D "$pgdata" -l "$dir.server.log" -w -t 300 \
		-o "-k $dir -p $port -c listen_addresses=''" start ; then
	echo "server did not start:"
	grep -E 'FATAL|PANIC' "$dir.server.log"
	exit 1
fi

result=`${bin}psql -h "$dir" -p $port -XAtqc "$query" postgres 2>&1`

marks_result=t
if [ -n "$MARKS_QUERY" ] ; then
	marks_result=`${bin}psql -h "$dir" -p $port -XAtq -v ON_ERROR_STOP=1 postgres 2>&1 <<EOF
create temp table marks (m text);
\\copy marks from '${DSFS_MARKS:-/dev/null}'
$MARKS_QUERY;
EOF`
fi

amcheck_ok=1
if [ -n "$AMCHECK" ] ; then
	if ! ${bin}pg_amcheck -h "$dir" -p $port --all --install-missing \
			--heapallindexed > "$dir.amcheck.out" 2>&1 ; then
		amcheck_ok=
	fi
fi

${bin}pg_ctl -D "$pgdata" -m fast stop > /dev/null

problems=`grep -E 'WARNING|ERROR|PANIC' "$dir.server.log" |
	{ if [ -n "$IGNORE_PATTERN" ] ; then grep -vE "$IGNORE_PATTERN" ; else cat ; fi ; }`
if [ -n "$problems" ] ; then
	echo "server log has problems:"
	echo "$problems"
	exit 1
fi
if [ "$result" != "t" ] ; then
	echo "check query returned: $result"
	exit 1
fi
if [ "$marks_result" != "t" ] ; then
	echo "marks query returned: $marks_result"
	exit 1
fi
if [ -z "$amcheck_ok" ] ; then
	echo "pg_amcheck found problems:"
	head -20 "$dir.amcheck.out"
	exit 1
fi
echo "ok"
