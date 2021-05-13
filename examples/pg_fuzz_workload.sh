#!/bin/bash
#
# A random PostgreSQL workload for crash testing with dsfs.
#
# usage: pg_fuzz_workload.sh MOUNT_POINT SEED STEPS
#
# Runs STEPS random operations (creating, filling, rewriting, truncating
# and dropping tables and databases, vacuuming, checkpointing...) against a
# server whose data directory is in a dsfs_record file system mounted at
# MOUNT_POINT, and which listens on $PGHOST/$PGPORT.
#
# Every operation also records, in the same transaction, the resulting
# number of rows in the table it touched in a table called ledger.  After
# the server acknowledges it, the workload logs a mark (see dsfs_record), so
# after any crash, these checks must pass (see pg_fuzz_check.sql):
#
#  1. every mark logged before the crash is in the ledger (nothing
#     acknowledged was lost)
#  2. every table's (or database's) state agrees with the latest ledger
#     entry for it (the database is consistent with itself); databases
#     with ledger value 0 may or may not exist

set -e

mount_point="$1"
RANDOM="$2"
steps="$3"
tables=4
psql="${PGBIN:+$PGBIN/}psql -X -q -v ON_ERROR_STOP=1 -d postgres"

declare -a table_exists
declare -a db_exists

run() {
	$psql -c "$1" > /dev/null
}

mark() {
	# Fails with ENOENT, as intended; dsfs_record logs it.
	test -e "$mount_point/.dsfs-mark/$1" || true
}

# Record the state of table t$k in the ledger, in the same transaction as
# $2, then mark it as acknowledged.
ledger() {
	local seq=$1 k=$2 sql=$3 count
	if [ "${table_exists[$k]}" = 1 ] ; then
		count="(select count(*) from t$k)"
	else
		count="-1"
	fi
	run "begin; $sql; insert into ledger values ($seq, 't$k', $count); commit;"
	mark $seq
}

run "create table ledger (seq int primary key, name text, n bigint)"
run "checkpoint"

for seq in `seq 1 $steps` ; do
	k=$(( RANDOM % tables ))
	rows=$(( (RANDOM % 4) * (RANDOM % 3000) ))
	if [ "${table_exists[$k]}" != 1 ] ; then
		# Create it, empty or with some rows.
		table_exists[$k]=1
		if [ $(( RANDOM % 2 )) = 0 ] ; then
			ledger $seq $k "create table t$k (id int, pad text)"
		else
			ledger $seq $k "create table t$k as select g as id, repeat('x', 200) as pad from generate_series(1, $rows) g"
		fi
		continue
	fi
	case $(( RANDOM % 14 )) in
		0|1|2)
			ledger $seq $k "insert into t$k select g, repeat('y', 200) from generate_series(1, $rows) g" ;;
		3)
			ledger $seq $k "update t$k set pad = repeat('z', 300) where id % 3 = 0" ;;
		4)
			ledger $seq $k "delete from t$k where id % 2 = 0" ;;
		5)
			ledger $seq $k "truncate t$k" ;;
		6)
			table_exists[$k]=0
			ledger $seq $k "drop table t$k" ;;
		7)
			ledger $seq $k "create index on t$k (id)" ;;
		8)
			run "vacuum full t$k"
			ledger $seq $k "select 1" ;;
		9)
			# vacuum can truncate the end of the relation
			ledger $seq $k "delete from t$k where id > 10"
			run "vacuum t$k" ;;
		10|11)
			run "checkpoint"
			ledger $seq $k "select 1" ;;
		12)
			# CREATE/DROP DATABASE can't be in a transaction with the
			# ledger update, so record that it might or might not exist
			# (0) until it's done.
			run "insert into ledger values ($seq, 'd$k', 0)"
			if [ "${db_exists[$k]}" = 1 ] ; then
				db_exists[$k]=0
				run "drop database d$k"
				n=-1
			else
				db_exists[$k]=1
				strategy=`[ $(( RANDOM % 2 )) = 0 ] && echo wal_log || echo file_copy`
				run "create database d$k strategy $strategy"
				n=1
			fi
			run "update ledger set n = $n where seq = $seq"
			mark $seq ;;
		13)
			ledger $seq $k "alter table t$k set (fillfactor = $(( 50 + RANDOM % 50 )))" ;;
	esac
done
