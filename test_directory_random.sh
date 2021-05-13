#!/bin/sh
#
# Property test for --directory-writeback random: with many seeds, check
# that each directory keeps a prefix of its unsynchronized changes, and that
# a rename between two directories is atomic.

set -e

seeds=${1:-500}
log=output/directory_random.log
target=output/directory_random

mkdir -p output
cat > $log <<'LOG'
(mkdir "/a" 448)
(mkdir "/b" 448)
(create "/a/x" 33345 33152 5)
(release 5)
(fsyncdir "/" 0)
(fsyncdir "/a" 0)
(create "/a/p1" 33345 33152 5)
(release 5)
(create "/b/q1" 33345 33152 5)
(release 5)
(rename "/a/x" "/b/x")
(create "/a/p2" 33345 33152 5)
(release 5)
(create "/b/q2" 33345 33152 5)
(release 5)
LOG

echo directory_random
fail() {
	echo "seed $seed: $1" >&2
	ls -R $target >&2
	exit 1
}
outcomes=""
seed=0
while [ $seed -lt $seeds ] ; do
	rm -fr $target && mkdir $target
	./dsfs_replay $target --directory-writeback random --seed $seed < $log > /dev/null
	e() { [ -e $target/$1 ] && echo 1 || echo 0 ; }
	ax=`e a/x`; bx=`e b/x`; p1=`e a/p1`; p2=`e a/p2`; q1=`e b/q1`; q2=`e b/q2`

	# a and b, and a/x, were made durable before anything else happened
	[ -d $target/a ] && [ -d $target/b ] || fail "lost durable directories"
	# the rename is atomic: x is in exactly one place
	[ $ax != $bx ] || fail "rename not atomic (a/x=$ax b/x=$bx)"
	# each directory keeps a prefix of its changes
	[ $p2 = 0 ] || [ $p1 = 1 ] || fail "a kept p2 but not p1"
	[ $q2 = 0 ] || [ $q1 = 1 ] || fail "b kept q2 but not q1"
	if [ $bx = 1 ] ; then
		# kept the rename, so kept everything before it in both
		[ $p1 = 1 ] && [ $q1 = 1 ] || fail "kept rename but not earlier changes"
	else
		# lost the rename, so lost everything after it in both
		[ $p2 = 0 ] && [ $q2 = 0 ] || fail "lost rename but kept later changes"
	fi
	outcome="$ax$bx$p1$p2$q1$q2"
	case " $outcomes " in
		*" $outcome "*) ;;
		*) outcomes="$outcomes $outcome" ;;
	esac
	seed=$((seed + 1))
done

# There are 8 consistent outcomes; make sure random mode can reach them all.
count=`echo $outcomes | wc -w`
if [ $count -ne 8 ] ; then
	echo "only saw $count distinct outcomes:$outcomes" >&2
	exit 1
fi
