#!/bin/sh

# gfmd must not abort by a double free if a request is cut off in the
# middle of a string.  see also the comment in truncated_request.c

. ./regress.conf

if $testbin/truncated_request; then
	exit_code=$exit_pass
else
	exit_code=$?
	if [ $exit_code -eq 1 ]; then
		echo "gfmd did not survive a truncated request"
	fi
	exit_code=$exit_fail
fi

exit $exit_code
