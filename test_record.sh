#!/bin/sh

set -e

test_name="$1"
here=`pwd`
log=output/$test_name.log
mount_point=output/${test_name}_mount_point
underlying=output/${test_name}_underlying
replayed=output/r${test_name}_replayed

echo $test_name

unmount() {
	if command -v fusermount > /dev/null 2>&1 ; then
		fusermount -u $mount_point
	else
		umount $mount_point
	fi
}

case $test_name in
	record2) record_args="--fail-fsync 1" ;;
	*) record_args= ;;
esac

rm -fr $mount_point $underlying $log $replayed
mkdir -p $mount_point $underlying $replayed

# record the I/O of a trivial program that exercises all operations
./dsfs_record $record_args $mount_point $here/$underlying $log

# wait for the mount to appear (the mount point's device number changes)
tries=0
while [ "` cd $mount_point && pwd -P > /dev/null && df -P . | tail -1 | cut -d' ' -f1 `" = "` df -P output | tail -1 | cut -d' ' -f1 `" ] ; do
	tries=$((tries + 1))
	if [ $tries -gt 100 ] ; then
		echo "timed out waiting for $mount_point to be mounted" >&2
		exit 1
	fi
	sleep 0.1
done

if ! ( cd $mount_point && $here/test_program $test_name ) ; then
	unmount
	exit 1
fi
unmount

# replay it for good measure
./dsfs_replay $replayed < $log

# directories should have identical contents
diff -a -u -r $underlying $replayed
