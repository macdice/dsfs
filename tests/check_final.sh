#!/bin/sh
# Check command for the dsfs_explore test: after any crash during
# tests/dir_durable_rename.log, /final may be missing (if its creation
# wasn't durable yet), be empty (if its data was lost), or contain "old" or
# "new", but nothing else, and the temporary file must never survive on its
# own.
dir="$1"
if [ -e "$dir/final" ] ; then
	content=`cat "$dir/final"`
	[ -z "$content" ] || [ "$content" = old ] || [ "$content" = new ] || exit 1
fi
[ ! -e "$dir/tmp" ] || [ -e "$dir/final" ]
