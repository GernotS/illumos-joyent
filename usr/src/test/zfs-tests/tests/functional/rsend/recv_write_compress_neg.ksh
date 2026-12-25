#!/bin/ksh -p
#
# This file and its contents are supplied under the terms of the
# Common Development and Distribution License ("CDDL"), version 1.0.
# You may only use this file in accordance with the terms of version
# 1.0 of the CDDL.
#
# A full copy of the text of the CDDL should have accompanied this
# source.  A copy of the CDDL is also available via the Internet at
# http://www.illumos.org/license/CDDL.
#

#
# Copyright 2026 Gernot Strasser
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/rsend/rsend.kshlib

#
# Description:
# Verify that zfs recv rejects compressed DRR_WRITE records and raw DRR_WRITE
# and DRR_SPILL records whose compression type could not be read back.
#
# The streams are genuine zfs send -c and zfs send -w streams in which only
# the compression type of one record was changed and the stream checksums were
# recomputed. INHERIT, ON and EMPTY are never the compression of a block. An
# OFF record is only valid in a raw stream, and only if its payload has the
# logical size, which is not the case here.
#
# Strategy:
# 1. For each stream, verify that zfs recv fails and leaves no dataset behind.
#
# Ported from OpenZFS 07bb0a8a0. The checks of zstream and of the error
# messages are left out, as illumos has neither. Genuine streams of both
# kinds are covered by the send-c and send_encrypted tests.
#

verify_runnable "both"

typeset dir=$STF_SUITE/tests/functional/rsend
typeset stream=$BACKDIR/write-compress
typeset recvfs=$POOL2/badrecv

function cleanup
{
	datasetexists $recvfs && log_must zfs destroy -r $recvfs
	rm -f $stream
}

log_assert "Records whose compression type cannot be read back are rejected"
log_onexit cleanup

for name in write-compress-{on,off,empty} \
    write-raw-compress-{inherit,on,off,empty} \
    spill-raw-compress-{inherit,on,off,empty}; do
	log_must eval "bzcat $dir/$name.zsend.bz2 >$stream"
	log_mustnot eval "zfs recv $recvfs <$stream"
	log_must datasetnonexists $recvfs
done

log_pass "Records whose compression type cannot be read back are rejected"
