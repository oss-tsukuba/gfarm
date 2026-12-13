#!/bin/sh

# Keep the mount point itself out of the gfsd unconfig removal.
spool_mount=/var/gfarm-spool
if mountpoint -q "$spool_mount"; then
	echo "$spool_mount/data"
else
	echo "$spool_mount"
fi
