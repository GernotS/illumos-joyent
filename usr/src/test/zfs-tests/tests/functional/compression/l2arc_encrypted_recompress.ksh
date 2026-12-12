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
# Copyright (c) 2026 Tigerblue77
#

. $STF_SUITE/include/libtest.shlib

#
# DESCRIPTION:
# With compressed ARC disabled, the L2ARC compresses an encrypted block
# again and encrypts the result with the block's salt and IV.  A block
# whose stored bytes differ from what this host's compressor gives would
# get another MAC: the feed must skip it, which l2_writes_transform_error
# counts, and write no copy of it to the L2ARC.
#
# testpool_zstd holds blocks written in 2021 by zstd 1.4.5, whose version
# is in each block's header.  The six 128K blocks of testpool_zstd/x86_64/zstd
# compress here to other bytes that still fit their size on disk, once
# zstd's early abort, which would make them not fit, is disabled.  A
# compressed send stream keeps the stored bytes, and receiving it under an
# encrypted dataset encrypts them as they are.
#
# STRATEGY:
# 1. Rebuild the testpool_zstd image and receive testpool_zstd/x86_64 with
#    "zfs send -c" into an encrypted dataset.
# 2. Export the pool, which drops its blocks from the ARC, disable
#    compressed ARC, import the pool and add an empty cache device.
# 3. Keep no data dbuf cached and no prefetch, so that the blocks read go
#    back to the ARC lists that the L2ARC feed walks, and let the feed walk
#    the whole lists.
# 4. Read the file and wait for the feed: l2_writes_transform_error grows
#    by at least 6, and l2_bufc_data_asize does not grow.
#
# Ported from OpenZFS 179bd2520.  illumos has no dbufstats kstat, so the
# test does not wait for the data dbufs to be evicted: with
# dbuf_cache_max_bytes at 0 they are evicted as they are released, and the
# two feeds waited for give that time.
#

verify_runnable "global"

typeset DIR=$STF_SUITE/tests/functional/compression
typeset VDIR=$TEST_BASE_DIR/l2arc_encrypted_recompress
typeset IMG=$VDIR/testpool_zstd
typeset CHUNKS=$VDIR/testpool_zstd.chunks
typeset VDEV=$VDIR/vdev
typeset VDEV_CACHE=$VDIR/cache
typeset KEYFILE=$VDIR/key
typeset POOL=$TESTPOOL-l2arc
typeset FS=$POOL/encrypted/zstd

typeset carc=$(get_tunable zfs_compressed_arc_enabled)
typeset noprefetch=$(get_tunable l2arc_noprefetch)
typeset headroom=$(get_tunable l2arc_headroom)
typeset prefetch_disable=$(get_tunable zfs_prefetch_disable)
typeset dbuf_max=$(get_tunable dbuf_cache_max_bytes)
typeset earlyabort=$(get_tunable zstd_earlyabort_pass)

function cleanup
{
	poolexists testpool_zstd && destroy_pool testpool_zstd
	poolexists $POOL && destroy_pool $POOL
	rm -rf $VDIR
	log_must set_tunable32 zfs_compressed_arc_enabled $carc
	log_must set_tunable32 l2arc_noprefetch $noprefetch
	log_must set_tunable64 l2arc_headroom $headroom
	log_must set_tunable32 zfs_prefetch_disable $prefetch_disable
	log_must set_tunable64 dbuf_cache_max_bytes $dbuf_max
	log_must set_tunable32 zstd_earlyabort_pass $earlyabort
}

#
# The testpool_zstd image is stored as its non-empty 64 KiB chunks and their
# offsets; see compress_zstd_bswap.
#
function rebuild_image
{
	typeset -i i=0
	typeset off

	log_must truncate -s 1073741824 $IMG
	log_must eval "bzcat $DIR/testpool_zstd.bz2 > $CHUNKS"
	while read off; do
		dd if=$CHUNKS of=$IMG bs=65536 iseek=$i oseek=$off count=1 \
		    conv=notrunc 2>/dev/null || log_fail "dd of chunk $i failed"
		(( i += 1 ))
	done < $DIR/testpool_zstd_map.txt
	rm -f $CHUNKS
}

#
# Wait, a minute at most, until $1 is true after two L2ARC feeds have started,
# and every L2ARC write sent is done.
#
function wait_for_feed # condition
{
	typeset -i i=0
	typeset -i feeds=$(( $(kstat arcstats.l2_feeds) + 2 ))

	while (( $(kstat arcstats.l2_feeds) < feeds )) || \
	    (( $(kstat arcstats.l2_writes_sent) != \
	    $(kstat arcstats.l2_writes_done) )) || ! eval "$1"; do
		(( i++ < 60 )) || log_fail "L2ARC feed: $1 not reached"
		sleep 1
	done
}

log_onexit cleanup

log_assert "The L2ARC feed skips an encrypted block that compresses" \
	"again to other bytes"

log_must rm -rf $VDIR
log_must mkdir -p $VDIR
rebuild_image
log_must zpool import -d $VDIR testpool_zstd
typeset EXPECTED=$(cksum < "$(get_prop mountpoint testpool_zstd/x86_64)/zstd")
log_must zfs snapshot testpool_zstd/x86_64@snap

log_must truncate -s $MINVDEVSIZE $VDEV $VDEV_CACHE
log_must zpool create -f $POOL $VDEV
log_must eval "echo 'l2arc-recompress' > $KEYFILE"
log_must zfs create -o encryption=on -o keyformat=passphrase \
	-o keylocation=file://$KEYFILE $POOL/encrypted
log_must eval "zfs send -c testpool_zstd/x86_64@snap | zfs recv $FS"
log_must test "$(get_prop encryptionroot $FS)" = "$POOL/encrypted"
log_must destroy_pool testpool_zstd
log_must rm $IMG

log_must zpool export $POOL
log_must set_tunable32 zfs_compressed_arc_enabled 0
log_must zpool import -l -d $VDIR $POOL
log_must zpool add $POOL cache $VDEV_CACHE

log_must set_tunable32 l2arc_noprefetch 0
log_must set_tunable64 l2arc_headroom 0
log_must set_tunable32 zfs_prefetch_disable 1
log_must set_tunable64 dbuf_cache_max_bytes 0
log_must set_tunable32 zstd_earlyabort_pass 0

log_must test -f "$(get_prop mountpoint "$FS")/zstd"
wait_for_feed true

typeset -i skipped=$(kstat arcstats.l2_writes_transform_error)
typeset -i asize=$(kstat arcstats.l2_bufc_data_asize)

log_must test "$(cksum < "$(get_prop mountpoint $FS)/zstd")" = "$EXPECTED"
wait_for_feed \
    "(( \$(kstat arcstats.l2_writes_transform_error) >= $skipped + 6 ))"

log_note "skipped $(( $(kstat arcstats.l2_writes_transform_error) - skipped ))"
log_note "l2_bufc_data_asize $asize -> $(kstat arcstats.l2_bufc_data_asize)"
log_must test $(kstat arcstats.l2_bufc_data_asize) -le $asize

log_pass "The L2ARC feed skips an encrypted block that compresses" \
	"again to other bytes"
